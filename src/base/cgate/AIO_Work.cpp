// 网关接收路径先检查协议边界和认证状态，再交给业务队列；延迟应答携带请求所属连接的身份。

// AIO_Work.cpp: implementation of the CAIO_Work class.
//
//////////////////////////////////////////////////////////////////////

#include "AIO_Work.h"
#include "SubScribeInfo.h"
#include "dreberrcode.h"

#ifdef LINUX
#include <setjmp.h>
#endif
//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////



CAIO_Work::CAIO_Work()
{
	m_pMsgProc = NULL;
	m_pRes = NULL;
	bzero(&m_pRcvData, sizeof(CGATE_COMMSTRU));
	
	m_pLog = NULL;
	m_pMemPool = NULL;
}

CAIO_Work::~CAIO_Work()
{
}

void CAIO_Work::SetGlobalVar(CGateResource *res, CIMsgProc* imsg, CBF_BufferPool *mempool, CSendData *senddata)
{
	m_pMsgProc = imsg;
	m_pRes = res;
	m_pMemPool = mempool;
	m_pLog = m_pRes->g_pLog;
	m_pSendData = senddata;

	
}

// 函数名: Connect
// 编程  : 王明松 2012-5-21 11:55:51
// 返回  : void
// 参数  : PSOCKET_POOL_DATA *info
// 描述  : AIO通知，连接断开，要求连接
void CAIO_Work::OnConnect(PSOCKET_POOL_DATA info)
{
	//没有主动连接的
}

// 函数名: OnSendBack
// 编程  : 王明松 2012-5-17 16:38:08
// 返回  : virtual void
// 参数  : PSOCKET_SEND_DATA data
// 描述  : AIO通知，写入数据返回，对返回结果进行处理
void CAIO_Work::OnSendBack(PSOCKET_SEND_DATA data, bool issuccess)
{
	if (issuccess)
	{
		m_pRes->g_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "发送完成 %d", data->s_nIndex);
		//		m_pRes->g_pLog.LogBin(LOG_DEBUG,__FILE__,__LINE__,"发送完成",data->s_sSendBuffer,data->s_nTotalLen);
	}
	else
	{
		m_pRes->g_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送失败 %d", data->s_nIndex);
		//		m_pRes->g_pLog.LogBin(LOG_DEBUG,__FILE__,__LINE__,"发送完成",data->s_sSendBuffer,data->s_nTotalLen);
	}
}
void CAIO_Work::OnSendBack(SOCKSENDQUEUE::iterator data, bool issuccess)
{
	if (issuccess)
	{
		m_pRes->g_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "发送完成 %d", data->s_nIndex);
		//		m_pRes->g_pLog.LogBin(LOG_DEBUG,__FILE__,__LINE__,"发送完成",data->s_sSendBuffer,data->s_nTotalLen);
	}
	else
	{
		m_pRes->g_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送失败 %d", data->s_nIndex);
		//		m_pRes->g_pLog.LogBin(LOG_DEBUG,__FILE__,__LINE__,"发送完成",data->s_sSendBuffer,data->s_nTotalLen);
	}
}

// 函数名: OnPing
// 编程  : 王明松 2012-5-21 11:54:23
// 返回  : virtual void
// 描述  : AIO通知，要发送PING包
void CAIO_Work::OnPing(PSOCKET_POOL_DATA info)
{
	if (time(NULL) - info->s_nPingTime < m_pRes->g_nHeartRun)
	{
		return;
	}
	CGATE_COMMSTRU data;
	bzero(&data, sizeof(CGATE_COMMSTRU));
	data.head.nLen = 0;
	data.head.nRetCode = 0;
	data.head.stComm.cMsgType = MSG_GATEPING;
	data.head.stComm.cCmd = 0;
	data.head.stComm.cNextFlag = 0;
	data.head.stComm.cRaflag = 0;
	data.head.stComm.cZip = 0;
	data.head.stComm.nCrc = 0;
	info->s_nPingTime = time(NULL);

	if (info->s_cCheckFlag != CHECKFLAG_NORMAL) //未验证通过，暂不发送
	{
		//确定不加密
		SendData(&data, info->s_nIndex);
	}
	else
	{
		SendData(&data, info->s_nIndex, false, 0);
	}
}

// 函数名: OnRecvBack
// 编程  : 王明松 2012-5-17 16:36:58
// 返回  : virtual void
// 参数  : PSOCKET_POOL_DATA info
// 描述  : AIO通知，连接收到数据，对数据进行处理
void CAIO_Work::OnRecvBack(PSOCKET_POOL_DATA info)
{
	CBF_PMutex guard(&info->s_mutex);
	if (info->s_cLifeState != AIO_SLOT_ACTIVE)
	{
		return;
	}
	//收到数据了，取数据，放入处理队列
	//收到的数据大于包头
	info->s_nRealBufferLen += info->s_nIoBufferLen;
	info->s_nIoBufferLen = 0;
	info->s_pIoBuffer = info->s_sRealBuffer + info->s_nRealBufferLen;
	CGATE_COMMSTRU msg;
	// 以偏移连续解析完整帧，本次回调结束时再统一搬移未完整的尾部。
	unsigned int readOffset = 0;
	while (info->s_nRealBufferLen - readOffset >= CGATEHEADLEN)
	{
		//进行字节序处理并校验CRC
		memcpy(&(msg.head), info->s_sRealBuffer + readOffset, CGATEHEADLEN);
		if (!Endian2HostCrc(msg.head))
		{
			m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "CRC错误");
			OnClose(info, "错误");
			return;
		}
		// 修复 C08：只要完整包头已到，就能拒绝超长声明；不能先等待永远装不下的包体。
		if (msg.head.nLen > sizeof(msg.buffer))
		{
			OnClose(info, "报文长度超过网关 payload 容量");
			return;
		}
		if (info->s_nRealBufferLen - readOffset < msg.head.nLen + CGATEHEADLEN)
		{
			//保留未完整帧，先收拢前面已消费的数据。
			break;
		}
		if (msg.head.nLen > 0)
		{
			if (msg.head.nLen > CLIENTDATASIZE)
			{
				OnClose(info, "报文长度不符");
				return;
			}
			memcpy(msg.buffer, info->s_sRealBuffer + readOffset + CGATEHEADLEN, msg.head.nLen);
		}

		//记入接收日志
		if (msg.head.stComm.cMsgType != MSG_GATEPING)
		{
			m_pLog->LogMp(
			    LOG_DEBUG,
			    __FILE__,
			    __LINE__,
			    "接收到的数据 客户端[%s] index[%d] 标识[%d] cMsgType[%s] cCmd[%s] cRaFlag[%d] cNextFlag[%d] Node[%d %d] svr[%d %d] 交易码[%d] next[%d %d] cZip[%d] nLen[%d]",
			    inet_ntoa(info->s_pSocketAddr.sin_addr),
			    info->s_nIndex,
			    msg.head.stDest.nSerial,
			    GetMsgType(msg.head.stComm.cMsgType).c_str(),
			    GetDrebCmdType(msg.head.stComm.cCmd).c_str(),
			    msg.head.stComm.cRaflag,
			    msg.head.stComm.cNextFlag,
			    msg.head.stDest.nNodeId,
			    msg.head.stDest.cNodePrivateId,
			    msg.head.stDest.nSvrMainId,
			    msg.head.stDest.cSvrPrivateId,
			    msg.head.stDest.nServiceNo,
			    msg.head.stNext.n_nNextNo,
			    msg.head.stNext.n_nNextOffset,
			    msg.head.stComm.cZip,
			    msg.head.nLen);
		}
		else
		{
			m_pLog->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "接收到的MSG_GATEPING消息");
		}

		readOffset += CGATEHEADLEN + msg.head.nLen;

		if (msg.head.stComm.cRaflag == 1) //客户端的应答
		{
			if (msg.head.stComm.cMsgType != MSG_GATEPING)
			{
				m_pLog->LogMp(LOG_PROMPT,
				              __FILE__,
				              __LINE__,
				              "客户端index[%d] cMsgType[%s]应答 丢弃",
				              info->s_nIndex,
				              GetMsgType(msg.head.stComm.cMsgType).c_str());
			}
			continue;
		}
		//放到消息处理队列
        S_BPC_RSMSG drebdata;
        drebdata.sMsgBuf = NULL;
        drebdata.sMsgBuf = (PBPCCOMMSTRU)m_pMemPool->PoolMalloc();
        if (drebdata.sMsgBuf == NULL)
        {
			const unsigned int requestTimestamp = info->s_nTimestamp;
            msg.head.nRetCode = ERR_CGATE_POOLMALLOC;
            // 修复 C03：本地错误是应答；不回送原请求体，也不以 timestamp=0 冒充广播。
			msg.head.stComm.cRaflag = 1;
			msg.head.stComm.cZip = 0;
			msg.head.nLen = 0;
            m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "分配缓冲区失败");
            if (info->s_cCheckFlag != CHECKFLAG_NORMAL) //未验证通过，暂不发送
            {
				msg.head.nLen = 0;
				msg.head.stComm.cZip = 0;
                //确定不加密
                SendData(&msg, info->s_nIndex);
            }
            else
            {
                //通过发送线程加密发送
                SendData(&msg, info->s_nIndex, false, requestTimestamp);
            }
            return;
        }
	    //把cgate的头放在drebdata前面，不占bpchead及drebhead
		memcpy(drebdata.sBpuGroupName,&msg.head,CGATEHEADLEN);
        if (msg.head.nLen > 0)
        {
			memcpy(drebdata.sMsgBuf->sBuffer,msg.buffer, msg.head.nLen);
		}
		drebdata.index = info->s_nIndex;   //用index保aio的连接index
	    drebdata.s_nDrebSerial = info->s_nTimestamp;	//用s_nDrebSerial保存aio的连接时间戳
		drebdata.sMsgBuf->sBpcHead.cMsgType = MSG_GATEMSG;
		drebdata.sMsgBuf->sBpcHead.nIndex = info->s_nIndex;   //用index保aio的连接index 
		drebdata.sMsgBuf->sBpcHead.nConnectTime = info->s_nTimestamp;
		if (!m_pMsgProc->PushMsgData(drebdata.index, drebdata))
		{
			m_pLog->LogMp(LOG_WARNNING, __FILE__, __LINE__, "PushMsgData return false");
		}

		if (info->s_cLifeState != AIO_SLOT_ACTIVE)
		{
			return;
		}
	}
	if (readOffset > 0)
	{
		info->s_nRealBufferLen -= readOffset;
		if (info->s_nRealBufferLen > 0)
		{
			memmove(info->s_sRealBuffer, info->s_sRealBuffer + readOffset, info->s_nRealBufferLen);
		}
	}
	info->s_pIoBuffer = info->s_sRealBuffer + info->s_nRealBufferLen;
	//框架在此函数返回后再去读数据,除非这里置状态通知框架读
}

// 函数名: OnConnectBack
// 编程  : 王明松 2012-5-17 16:35:34
// 返回  : virtual void
// 参数  : PSOCKET_POOL_DATA info
// 参数  : int status 连接状态  0成功 其他失败
// 描述  : AIO通知，发现主动连接成功，对此连接进行后续处理
void CAIO_Work::OnConnectBack(PSOCKET_POOL_DATA info, int status)
{
	//置连接状态，发送连接验证信息等等
	//这里什么都不用做，因为没有主动对外连接的
}

// 函数名: OnClose
// 编程  : 王明松 2012-5-17 16:34:32
// 返回  : virtual void
// 参数  : PSOCKET_POOL_DATA info 连接信息
// 参数  : std::string msg
// 描述  : AIO通知，发现一个连接关闭，AIO并没有对此连接进行关闭处理，要求在这里对此连接进行后续处理，然后调用Close方法通知AIO关闭等
void CAIO_Work::OnClose(PSOCKET_POOL_DATA info, std::string msg)
{
	//A01: 解析失败也只是请求关闭；不能在回调栈内删除其他在途代码仍使用的订阅对象。
	RequestClose(info, msg);
}

// 这是最终清理回调，关闭请求阶段不进入此处；订阅对象清理后由 AIO 统一完成槽位归还。
void CAIO_Work::OnClosed(PSOCKET_POOL_DATA info, std::string msg)
{
	if (m_pRes->g_nCloseBc == 1 && !m_pRes->g_bIsExit)
	{
		//发送关闭连接广播到总线
		m_pLog->LogMp(LOG_DEBUG,
		              __FILE__,
		              __LINE__,
		              "准备发送连接关闭广播 s_cCheckFlag[%d] s_nIndex[%d] s_nTimestamp[%d]",
		              info->s_cCheckFlag,
		              info->s_nIndex,
		              info->s_nTimestamp);
		if (info->s_cCheckFlag == CHECKFLAG_NORMAL)
		{
			S_BPC_RSMSG drebdata;
			drebdata.index = info->s_nIndex;
			drebdata.nRtime = time(NULL);
			drebdata.sMsgBuf = NULL;
			drebdata.sMsgBuf = (PBPCCOMMSTRU)m_pMemPool->PoolMalloc();
			if (drebdata.sMsgBuf != NULL)
			{
				bzero(&(drebdata.sMsgBuf->sBpcHead), sizeof(S_BPC_HEAD));
				drebdata.sMsgBuf->sBpcHead.cMsgType = MSG_GATECLOSE;
				bzero(&(drebdata.sMsgBuf->sDBHead), DREBHEADLEN);
				sprintf(drebdata.sMsgBuf->sBuffer, "%s", inet_ntoa(info->s_pSocketAddr.sin_addr));
				drebdata.sMsgBuf->sDBHead.nLen = strlen(drebdata.sMsgBuf->sBuffer);
				drebdata.nTotalLen = BPCHEADLEN + DREBHEADLEN + drebdata.sMsgBuf->sDBHead.nLen;
				//报文头
				drebdata.sMsgBuf->sDBHead.cCmd = CMD_DPABC;
				//目的信息、服务号交易码等
				drebdata.sMsgBuf->sDBHead.d_Dinfo.d_nServiceNo = m_pRes->g_nCloseBcFunc;
				//取后续包的信息
				//连接信息、客户端流水、连接时间戳
				drebdata.sMsgBuf->sDBHead.s_Sinfo.s_nGateIndex = info->s_nIndex; //连接index
				drebdata.sMsgBuf->sDBHead.s_Sinfo.s_nHook = info->s_nTimestamp; //时间戳
				//放入队列，由消息线程来处理
				m_pMsgProc->PushMsgData(info->s_nIndex,drebdata);
			}
		}
	}
	//清空发送队列是在AIO里面进行的
	info->s_mutex.Lock();
	//将订阅实例销毁
	CSubScribeInfo *pp = (CSubScribeInfo *)info->ptr;
	if (pp != NULL)
	{
		delete pp;
		pp = NULL;
	}
	info->ptr = NULL;
	info->s_mutex.UnLock();
	//A01: 最终关闭和归还由 AIO 在本回调返回后执行，业务层不再提前归还槽。
	m_pLog->LogMp(LOG_PROMPT, __FILE__, __LINE__, "关闭连接 %s", msg.c_str());
}

// 函数名: OnAccept
// 编程  : 王明松 2012-5-17 16:33:33
// 返回  : virtual void
// 参数  : PSOCKET_POOL_DATA info
// 描述  : AIO通知，收到一条连接，对此新连接进行处理,AIO框架不放入连接池，由应用检查通过后再显示调用AddAio
void CAIO_Work::OnAccept(PSOCKET_POOL_DATA info)
{

	//检查连接是否合法
	CGATE_COMMSTRU data;
	bzero(&data, sizeof(CGATE_COMMSTRU));
	data.head.nRetCode = 0;

	data.head.stComm.cCmd = 0;
	data.head.stComm.cNextFlag = 0;
	data.head.stComm.cRaflag = 0;
	data.head.stComm.cZip = 0;
	data.head.stComm.nCrc = 0;
	PPKI_GATESTEP23 pki = (PPKI_GATESTEP23)(data.buffer);

	if (m_pRes->g_nUseCert == 1)
	{
		info->s_cCheckFlag = CHECKFLAG_STEP1;
		data.head.stComm.cMsgType = MSG_GATEPKISTEP1;
		CBF_Tools::StringCopy(info->s_sSignString, 48, GenSignString().c_str());
		//通过签名字符串返回连接索引
		sprintf(data.buffer, "%.16s %d", info->s_sSignString, info->s_nIndex);
		data.head.nLen = strlen(data.buffer);
		m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "返回给客户端随机签名字符串");
		//确定不加密
		SendData(&data, info->s_nIndex);
	}
	else
	{
		
		//随机生成会话密钥
		data.head.stComm.cMsgType = MSG_GATEPKISTEP3;
		bzero(info->s_sSessionKey, sizeof(info->s_sSessionKey));
		CBF_Tools::StringCopy(info->s_sSessionKey, 48, GenSignString().c_str());
		//通过签名字符串返回连接索引
		sprintf(pki->sSignStr, "%.16s %d", info->s_sSessionKey, info->s_nIndex);
		pki->nSignStrLen = strlen(pki->sSignStr);

		pki->nSignBufferLen = 0;
		pki->nRsaPubKeyLen = 0;
		pki->nSignPubKeyLen = 0;
		pki->nKeySerialLen = 0;
		m_pEndian.Endian2Comm((unsigned char *)&(pki->nSignBufferLen), sizeof(pki->nSignBufferLen));
		m_pEndian.Endian2Comm((unsigned char *)&(pki->nSignStrLen), sizeof(pki->nSignStrLen));
		m_pEndian.Endian2Comm((unsigned char *)&(pki->nRsaPubKeyLen), sizeof(pki->nRsaPubKeyLen));
		m_pEndian.Endian2Comm((unsigned char *)&(pki->nSignPubKeyLen), sizeof(pki->nSignPubKeyLen));
		m_pEndian.Endian2Comm((unsigned char *)&(pki->nKeySerialLen), sizeof(pki->nKeySerialLen));
		data.head.nLen = sizeof(PKI_GATESTEP23);
		// 		m_pLog->LogMp(LOG_DEBUG,__FILE__,__LINE__,"返回给客户端会话密钥");
		// 		m_pLog->LogMp(LOG_DEBUG,__FILE__,__LINE__,"会话密钥[%s]",info->s_sSessionKey);
		m_pLog->LogMp(LOG_DEBUG,
		              __FILE__,
		              __LINE__,
		              "ip[%s] index[%d] 会话密钥[%s]",
		              inet_ntoa(info->s_pSocketAddr.sin_addr),
		              info->s_nIndex,
		              info->s_sSessionKey);
		//确定不加密
		SendData(&data, info->s_nIndex);
		if (m_pRes->g_nLoginFunc == 0)  //不验是否登录
		{
			info->s_cCheckFlag = CHECKFLAG_NORMAL;
		}
	}

	//置SOCKET状态等等，是只读还是只写还是读写,主要是SELECT模型用
	info->s_cSocketStatus = SOCKSTATUS_R;
	info->s_cSocketType = SOCK_CLIENT;

	//分配一个订阅实例
	info->ptr = new CSubScribeInfo();
	if (info->ptr == NULL)
	{
		m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "new CSubScribeInfo出错");
	}
	else
	{
		((CSubScribeInfo *)(info->ptr))->m_pLog = m_pLog;
	}
	AddAio(info);
}
void CAIO_Work::Endian2CommCrc(CGATE_HEAD &head)
{
	head.stComm.nCrc = 0;
	m_pEndian.Endian2Comm((unsigned char *)&(head.nLen), sizeof(head.nLen));
	m_pEndian.Endian2Comm((unsigned char *)&(head.nRetCode), sizeof(head.nRetCode));
	m_pEndian.Endian2Comm((unsigned char *)&(head.stDest.nNodeId), sizeof(head.stDest.nNodeId));
	m_pEndian.Endian2Comm((unsigned char *)&(head.stDest.nSerial), sizeof(head.stDest.nSerial));
	m_pEndian.Endian2Comm((unsigned char *)&(head.stDest.nServiceNo), sizeof(head.stDest.nServiceNo));
	m_pEndian.Endian2Comm((unsigned char *)&(head.stDest.nSvrMainId), sizeof(head.stDest.nSvrMainId));
	m_pEndian.Endian2Comm((unsigned char *)&(head.stNext.n_nNextNo), sizeof(head.stNext.n_nNextNo));
	m_pEndian.Endian2Comm((unsigned char *)&(head.stNext.n_nNextOffset), sizeof(head.stNext.n_nNextOffset));
	if (m_pRes->g_nCrcFlag == 1)
	{
		head.stComm.nCrc = m_pEndian.CRC(&head, sizeof(CGATE_HEAD));
		m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "CRC值[%d]", head.stComm.nCrc);
		m_pEndian.Endian2Comm((unsigned char *)&(head.stComm.nCrc), sizeof(head.stComm.nCrc));
	}
}
bool CAIO_Work::Endian2HostCrc(CGATE_HEAD &head)
{
	m_pEndian.Endian2LocalHost((unsigned char *)&(head.stComm.nCrc), sizeof(head.stComm.nCrc));
	if (m_pRes->g_nCrcFlag == 1)
	{
		unsigned short crc1 = head.stComm.nCrc;
		m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "CRC值[%d]", crc1);
		head.stComm.nCrc = 0;
		unsigned short crc2 = m_pEndian.CRC(&head, sizeof(CGATE_HEAD));
		if (crc1 != crc2)
		{
			return false;
		}
	}

	m_pEndian.Endian2LocalHost((unsigned char *)&(head.nLen), sizeof(head.nLen));
	m_pEndian.Endian2LocalHost((unsigned char *)&(head.nRetCode), sizeof(head.nRetCode));
	m_pEndian.Endian2LocalHost((unsigned char *)&(head.stDest.nNodeId), sizeof(head.stDest.nNodeId));
	m_pEndian.Endian2LocalHost((unsigned char *)&(head.stDest.nSerial), sizeof(head.stDest.nSerial));
	m_pEndian.Endian2LocalHost((unsigned char *)&(head.stDest.nServiceNo), sizeof(head.stDest.nServiceNo));
	m_pEndian.Endian2LocalHost((unsigned char *)&(head.stDest.nSvrMainId), sizeof(head.stDest.nSvrMainId));
	m_pEndian.Endian2LocalHost((unsigned char *)&(head.stNext.n_nNextNo), sizeof(head.stNext.n_nNextNo));
	m_pEndian.Endian2LocalHost((unsigned char *)&(head.stNext.n_nNextOffset), sizeof(head.stNext.n_nNextOffset));

	return true;
}

std::string CAIO_Work::GetMsgType(int type)
{
	// #define  MSG_GATEPING      1          //和网关的PING消息
	// #define  MSG_GATEREQ       2          //发给网关的请求数据
	// #define  MSG_GATELOGIN     3          //网关登录
	// #define  MSG_PUSH          5          //api收到的推送数据流，公共流(行情、公告)，私有流(回报等)
	// #define  MSG_GATEPKISTEP1  6          //网关PKI认证第一步 网关返回签名串
	// #define  MSG_GATEPKISTEP2  7          //网关PKI认证第二步 API发给网关签名及证书公钥、签名字符串
	// #define  MSG_GATEPKISTEP3  8          //网关PKI认证第三步 网关发给API签名及证书公钥、会话密钥
	switch (type)
	{
	case MSG_GATEPING:
		return "MSG_GATEPING";
	case MSG_GATEREQ:
		return "MSG_GATEREQ";
	case MSG_GATELOGIN:
		return "MSG_GATELOGIN";
	case MSG_PUSH:
		return "MSG_PUSH";
	case MSG_GATEPKISTEP1:
		return "MSG_GATEPKISTEP1";
	case MSG_GATEPKISTEP2:
		return "MSG_GATEPKISTEP2";
	case MSG_GATEPKISTEP3:
		return "MSG_GATEPKISTEP3";
	case MSG_GATESUBSCRIBE:
		return "MSG_GATESUBSCRIBE";
	default:
		return "";
	}
}
std::string CAIO_Work::GetDrebCmdType(int cmdtype)
{
	switch (cmdtype)
	{

	case CMD_ROUTER: //1  //数据总线节点发送路由通知的命令字
		return "CMD_ROUTER";
	case CMD_DEL_NODE: //2  //数据总线节点之间取消数据总线节点的命令字,只发送至主动连接的数据总线节点
		return "CMD_DEL_NODE";
	case CMD_DEL_SVR: //3  //服务端取消注册服务的命令字
		return "CMD_DEL_SVR";
	case CMD_PING: //4  //心跳请求的命令字
		return "CMD_PING";
	case CMD_CONNECT: //5  //连接注册
		return "CMD_CONNECT";
	case CMD_SERVICE: //6  //服务路由
		return "CMD_SERVICE";
	case CMD_REGSERVICE: //7  //注册服务
		return "CMD_REGSERVICE";
	case CMD_DPCALL: //8  //数据总线节点同步调用 要求最终处理完成后应答
		return "CMD_DPCALL";
	case CMD_DPACALL: //9  //数据总线节点异步调用 要求接收到的数据总线节点发送至服务后确认应答
		return "CMD_DPACALL";
	case CMD_DPBC: //10  //数据总线节点广播，即将信息发给指定数据总线节点上所有注册的服务,要求数据总线节点应答
		return "CMD_DPBC";
	case CMD_DPABC: //11  //数据总线节点广播，即将信息发给指定数据总线节点上所有注册的服务,不要求数据总线节点应答
		return "CMD_DPABC";
	case CMD_DPPUSH: //12 //数据总线节点推送，无须应答
		return "CMD_DPPUSH";
	case CMD_DPPOST: //13 //数据总线节点投递，要求接收到的数据总线节点应答
		return "CMD_DPPOST";
	case CMD_MONITOR_DREB: //15 //数据总线节点监控
		return "CMD_MONITOR_DREB";
	case CMD_MONITOR_BPC: //16 //数据总线节点监控
		return "CMD_MONITOR_BPC";
	default:
		return "";
	}
}
PSOCKET_POOL_DATA CAIO_Work::GetAioInfo(int index)
{
   return GetPoolData(index);
}
int CAIO_Work::SendData(PCGATE_COMMSTRU data, int index)
{
    PSOCKET_POOL_DATA info = GetPoolData(index);
    if (info == NULL)
    {
        m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "连接index[%d]非法", index);
        return -1;
    }
    m_pLog->LogMp(
        LOG_DEBUG,
        __FILE__,
        __LINE__,
        "认证 开始发送数据 index[%d] 标识[%d] cMsgType[%s] cCmd[%s] cRaFlag[%d] cNextFlag[%d] Node[%d %d] svr[%d %d] 交易码[%d] next[%d %d] czip[%d] nLen[%d]",
        index,
        data->head.stDest.nSerial,
        GetMsgType(data->head.stComm.cMsgType).c_str(),
        GetDrebCmdType(data->head.stComm.cCmd).c_str(),
        data->head.stComm.cRaflag,
        data->head.stComm.cNextFlag,
        data->head.stDest.nNodeId,
        data->head.stDest.cNodePrivateId,
        data->head.stDest.nSvrMainId,
        data->head.stDest.cSvrPrivateId,
        data->head.stDest.nServiceNo,
        data->head.stNext.n_nNextNo,
        data->head.stNext.n_nNextOffset,
        data->head.stComm.cZip,
        data->head.nLen);
    if (info->s_hSocket == INVALID_SOCKET)
    {
        m_pLog->LogMp(LOG_DEBUG + 2, __FILE__, __LINE__, "连接index[%d]已关闭", index);
        return 0;
    }
    
    SOCKET_SEND_DATA dd;
    dd.s_nIndex = info->s_nIndex;
    dd.s_nSendLen = 0;
    dd.s_nRet = 0;
    dd.s_nSendNum = 0;
    dd.s_nTimestamp = info->s_nTimestamp;
    dd.s_nTotalLen = CGATEHEADLEN + data->head.nLen;

    dd.s_nHook = data->head.stDest.nSerial;
    m_pLog->LogMp(LOG_DEBUG,
        __FILE__,
        __LINE__,
        "认证 发送长度[%d] 数据长度[%d] 报文头长度[%d] cZip[%d] index[%d] 标识[%d]",
        dd.s_nTotalLen,
        data->head.nLen,
        CGATEHEADLEN,
        data->head.stComm.cZip,
        info->s_nIndex,
        data->head.stDest.nSerial);
    //字节序转换
    CGATE_HEAD cgatehead;
    memcpy(&(cgatehead), &(data->head), CGATEHEADLEN);
    Endian2CommCrc(cgatehead);
    memcpy(dd.s_sSendBuffer, &(cgatehead), CGATEHEADLEN);

    if (dd.s_nTotalLen > DREBBUFSIZE)
    {
        m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "认证 发送数据长度[%d]不符 ", dd.s_nTotalLen);
    }
    else
    {
        memcpy(dd.s_sSendBuffer + CGATEHEADLEN, data->buffer, data->head.nLen);
    }

    if (info->s_hSocket == INVALID_SOCKET)
    {
        m_pLog->LogMp(LOG_DEBUG + 2,
            __FILE__,
            __LINE__,
            "认证 发送失败 连接index[%d]已关闭 标识[%d]",
            index,
            data->head.stDest.nSerial);
        return 0;
    }
    //发送数据
    if (!Send2ClientRef(dd, true))
    {
        m_pLog->LogMp(
            LOG_ERROR, __FILE__, __LINE__, "认证 发送失败 index[%d] 标识[%d]", index, data->head.stDest.nSerial);
        return 0;
    }
    m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "认证 发送成功 index[%d] 标识[%d]", index, data->head.stDest.nSerial);
    return 1;
}
int CAIO_Work::SendData(PCGATE_COMMSTRU data, int index, bool isimmediate, int timestamp)
{
	PSOCKET_POOL_DATA info = GetPoolData(index);
	if (data == NULL || info == NULL)
	{
		return -1;
	}
	// 修复 C03：本地心跳/订阅应答也绑定入队时的连接；0 只作为“请现在捕获”的入参。
	// 业务错误调用点传入请求原始标识，不能排队后再借用新连接的标识。
	CBF_PMutex guard(&info->s_mutex);
	if (info->s_hSocket == INVALID_SOCKET || info->s_cLifeState != AIO_SLOT_ACTIVE ||
	    (timestamp != 0 && info->s_nTimestamp != (unsigned int)(timestamp)))
	{
		return -1;
	}
	S_CGATE_SMSG msg = {};
	msg.index = index;
	msg.timestamp = timestamp != 0 ? timestamp : info->s_nTimestamp;
	msg.isBC = 0;
	msg.rtime = time(NULL);
	// 只复制有效正文；PushData 在锁外打包，避免此连接锁内的大块无效复制。
	if (data->head.nLen > sizeof(data->buffer)) return -1;
	memcpy(&msg.data, data, CGATEHEADLEN + data->head.nLen);
	// 此重载保持异步入队约定；真正发送及流控由发送线程/AIO 完成。
	return m_pSendData->PushData(msg, 0);
}

bool CAIO_Work::AioSendData(SOCKET_SEND_DATA& senddata, bool isimmediate, bool islock)
{
    //发送数据
    if (!Send2ClientRef(senddata, isimmediate, islock))
    {
        m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送失败 index[%d] 标识[%d]", senddata.s_nIndex);
        return false;
    }
	m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "发送成功 index[%d]", senddata.s_nIndex);
	return true;
}
std::string CAIO_Work::GenSignString()
{
	char tmpchar[17];
	const unsigned long ticks = CBF_Date_Time::GetTickCount();
	// Reduce before narrowing: a signed int remainder formatted as %u can add 3 digits.
	const unsigned int micros = (unsigned int)((UINT64_)CBF_Date_Time::GetTickUS() % 10000000);
	srand((unsigned int)ticks);
	sprintf(tmpchar, "%05u%04u%07u", (unsigned int)(rand() % 100000),
	        (unsigned int)(ticks % 10000), micros);
	return tmpchar;
}

void CAIO_Work::SendBCData(CGATE_COMMSTRU &data)
{
	m_pLog->LogMp(
	    LOG_DEBUG,
	    __FILE__,
	    __LINE__,
	    "开始发送广播数据 标识[%d] cMsgType[%s] cCmd[%s] cRaFlag[%d] cNextFlag[%d] Node[%d %d] svr[%d %d] 交易码[%d] next[%d %d]",
	    data.head.stDest.nSerial,
	    GetMsgType(data.head.stComm.cMsgType).c_str(),
	    GetDrebCmdType(data.head.stComm.cCmd).c_str(),
	    data.head.stComm.cRaflag,
	    data.head.stComm.cNextFlag,
	    data.head.stDest.nNodeId,
	    data.head.stDest.cNodePrivateId,
	    data.head.stDest.nSvrMainId,
	    data.head.stDest.cSvrPrivateId,
	    data.head.stDest.nServiceNo,
	    data.head.stNext.n_nNextNo,
	    data.head.stNext.n_nNextOffset);

	CGATE_COMMSTRU senddata;
	bzero(&senddata, sizeof(CGATE_COMMSTRU));
	int total;
	int poolsize = GetConnectPoolInfo(total);
	PSOCKET_POOL_DATA info = NULL;
	for (int i = 1; i < total; i++) //0是网关的侦听
	{

		memcpy(&senddata, &data, sizeof(CGATE_COMMSTRU));
		info = GetPoolData(i);
		if (info == NULL)
		{
			continue;
		}
		if (info->s_cCheckFlag != CHECKFLAG_NORMAL) //未验证通过，暂不发送
		{
			//			m_pLog->LogMp(LOG_DEBUG+1,__FILE__,__LINE__,"连接index[%d]为验证通过，暂不发送数据",i);
			continue;
		}
		//通过发送线程加密发送
		SendData(&senddata, i, false, 0);
	}
	return;
}

PSOCKET_POOL_DATA CAIO_Work::GetSocketByIndex(int index)
{
	return m_pAioPool->GetDataByIndex(index);
}
void CAIO_Work::CloseSocket(PSOCKET_POOL_DATA info, std::string msg)
{
	return OnClose(info,msg);
}
