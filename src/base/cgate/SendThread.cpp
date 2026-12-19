// 网关发送线程与 AIO 线程并发。检查连接身份、订阅对象和提交发送必须使用一致的连接锁保护。

// SendThread.cpp: implementation of the CSendThread class.
//
//////////////////////////////////////////////////////////////////////

#include "SendThread.h"
#include "SubScribeInfo.h"

// 延时优化：广播只复制元数据和有效正文；结构尾部未使用空间不参与复制或发送。
static void CopySendMessage(S_CGATE_SMSG &dest, const S_CGATE_SMSG &source)
{
	const size_t prefix = offsetof(S_CGATE_SMSG, data) + offsetof(CGATE_COMMSTRU, buffer);
	memcpy(&dest, &source, prefix + source.data.head.nLen);
}

class CSendConnectionGuard
{
public:
	CSendConnectionGuard(CBF_Mutex *mutex, bool lock) : m_mutex(lock ? mutex : NULL)
	{
		if (m_mutex != NULL)
		{
			m_mutex->Lock();
		}
	}
	~CSendConnectionGuard()
	{
		if (m_mutex != NULL)
		{
			m_mutex->UnLock();
		}
	}
private:
	CBF_Mutex *m_mutex;
};
//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
#define DESENCRYPTKEY3 "wms13711songfree"
#define DESENCRYPTKEY "rd402wms"

#define FUNC_QUOTATION 990001 //证券行情功能号 主题
#define FUNC_QUOTATION_LEVEL1 990003 //证券LEVEL行情功能号 主题
#define FUNC_QUOTATION_FUTURE 990011 //期货行情功能号 主题

CSendThread::CSendThread()
{
	m_pSendData = NULL;
	m_pRes = NULL;
	m_pAioWork = NULL;
	bzero(m_sDestBuffer, sizeof(m_sDestBuffer));
	bzero(m_sSrcBuffer, sizeof(m_sSrcBuffer));
	m_nSendQuoteNum = 0;
	m_nSendCustNum = 0;
	m_nIndex = 0;
}

CSendThread::~CSendThread()
{
}
void CSendThread::ExitThreadInstance()
{
	return;
}
bool CSendThread::InitThreadInstance()
{
	return true;
}
bool CSendThread::SetGlobalVar(CGateResource *res, CSendData *senddata, CAIO_Work *aiowork)
{
	m_pRes = res;
	m_pSendData = senddata;
	m_pAioWork = aiowork;
	m_pLog = m_pRes->g_pLog;
	m_pGateLog = &(m_pRes->g_pGateLog);
	return true;
}
int CSendThread::Run()
{

	m_pLog->LogMp(LOG_PROMPT, __FILE__, __LINE__, "启动客户发送线程");
	int rtime = time(NULL);
	int etime;
	while (!m_pRes->g_bIsExit)
	{
		if (m_pSendData->GetData(m_pSmsg))
		{
			//对数据进行解密(若总线过来的数据是加密的情况下)
			if (!UnzipDrebBuf(m_pSmsg))
			{
				m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "总线数据解密失败");
				continue;
			}
			if (m_pSmsg.isBC == 0) //表示应答和推送
			{
				SendMsg(&m_pSmsg);
			}
			else if (m_pSmsg.isBC == 1) //广播信息
			{
				//发送广播
				SendBCMsg(&m_pSmsg);
			}
			else //订阅的信息
			{
				SendSubscribeMsg(&m_pSmsg);
			}

			//etime = time(NULL);
			//if ((etime - rtime) > 20)
			//{
			//	rtime = etime;
			//	m_pLog->LogMp(LOG_PROMPT,__FILE__,__LINE__,"发送队列数[%d]",m_pSendData->GetSize());
			//}
		}
	}
	m_pLog->LogMp(LOG_WARNNING, __FILE__, __LINE__, "停止客户发送线程");
	return 0;
}

// 延时优化：只在读取会话和提交发送时持有连接锁，压缩与加密使用会话副本。
// 会话快照、CPU 计算、发送提交分三段；关闭/重用连接时，旧消息只能被丢弃。
bool CSendThread::CaptureSession(S_CGATE_SMSG *msg, S_SEND_SESSION &session)
{
	PSOCKET_POOL_DATA info = m_pAioWork->GetPoolData(msg->index);
	if (info == NULL)
	{
		return false;
	}
	
	CBF_PMutex guard(&info->s_mutex);
    if (info->s_cLifeState != AIO_SLOT_ACTIVE || info->s_hSocket == INVALID_SOCKET ||
        (msg->timestamp != 0 && info->s_nTimestamp != (unsigned int)msg->timestamp))
    {
        return false;
    }
	if (info->s_cCheckFlag != CHECKFLAG_NORMAL && !IsLoginReply(msg))
	{
		return false;
	}
	session.s_nIndex = info->s_nIndex;
	session.s_nTimestamp = info->s_nTimestamp;
	session.s_pSocketAddr = info->s_pSocketAddr;
	memcpy(session.s_sSessionKey, info->s_sSessionKey, sizeof(session.s_sSessionKey));
	session.s_nEncryptPubKeyLen = 0;
	if (msg->data.head.stComm.cMsgType == MSG_GATEPKISTEP3)
	{
		if (info->s_nEncryptPubKeyLen > sizeof(session.s_sEncryptPubKey))
		{
			return false;
		}
		session.s_nEncryptPubKeyLen = info->s_nEncryptPubKeyLen;
		memcpy(session.s_sEncryptPubKey, info->s_sEncryptPubKey, session.s_nEncryptPubKeyLen);
	}
	return true;
}
bool CSendThread::IsLoginReply(const S_CGATE_SMSG* msg)
{
    const CGATE_HEAD& head = msg->data.head;

    return m_pRes->g_nLoginFunc > 0 &&
        msg->timestamp != 0 &&
        head.stComm.cMsgType == MSG_GATEREQ &&
        head.stComm.cRaflag == 1 &&
        head.stComm.cCmd == CMD_DPCALL &&
        head.stDest.nServiceNo ==
        (unsigned int)m_pRes->g_nLoginFunc;
}
void CSendThread::SendMsg(S_CGATE_SMSG *msg)
{
	if (msg->data.head.nLen > sizeof(msg->data.buffer))
	{
		return;
	}
	if (msg->timestamp == 0 && msg->data.head.stComm.cMsgType != MSG_GATEPING &&
	    msg->data.head.stComm.cMsgType != MSG_GATESUBSCRIBE)
	{
		return;
	}
	S_SEND_SESSION session;
	if (!CaptureSession(msg, session))
	{
		return;
	}
	// 压缩、加密和协议头生成不占用连接锁；这些操作只访问本线程消息及会话副本。
	if (m_pRes->g_nEncryptFlag == 1 && !Encrypt(msg, session))
	{
		return;
	}
	SOCKET_SEND_DATA data;
	bzero(&data, offsetof(SOCKET_SEND_DATA, s_sSendBuffer));
	data.s_nIndex = session.s_nIndex;
	data.s_nTimestamp = session.s_nTimestamp;
	data.s_nTotalLen = CGATEHEADLEN + msg->data.head.nLen;
	data.s_nHook = msg->data.head.stDest.nSerial;
	data.s_nTxCode = msg->txcode;
	data.s_serial = msg->s_nDrebSerial;
	if (msg->data.head.nLen > sizeof(msg->data.buffer) || data.s_nTotalLen > sizeof(data.s_sSendBuffer))
	{
		return;
	}
	CGATE_HEAD head = msg->data.head;
	Endian2CommCrc(head);
	memcpy(data.s_sSendBuffer, &head, CGATEHEADLEN);
	memcpy(data.s_sSendBuffer + CGATEHEADLEN, msg->data.buffer, msg->data.head.nLen);
	PSOCKET_POOL_DATA info = m_pAioWork->GetPoolData(session.s_nIndex);
	if (info == NULL)
	{
		return;
	}
	CBF_PMutex guard(&info->s_mutex);
	// 复核连接代次及密钥：锁外计算期间即使同一槽位被复用，也不能投递到新会话。
	if (info->s_cLifeState != AIO_SLOT_ACTIVE || info->s_hSocket == INVALID_SOCKET ||
	     info->s_nTimestamp != session.s_nTimestamp ||
	    memcmp(info->s_sSessionKey, session.s_sSessionKey, sizeof(session.s_sSessionKey)) != 0)
	{
		return;
	}
	if (msg->data.head.stComm.cMsgType == MSG_GATEPKISTEP3 &&
	    (info->s_nEncryptPubKeyLen != session.s_nEncryptPubKeyLen ||
	     memcmp(info->s_sEncryptPubKey, session.s_sEncryptPubKey, session.s_nEncryptPubKeyLen) != 0))
	{
		return;
	}
	if (info->s_cCheckFlag != CHECKFLAG_NORMAL)
	{
		if (!IsLoginReply(msg))
		{
			return;
		}
		if (msg->data.head.nRetCode == 0)
		{
			info->s_cCheckFlag = CHECKFLAG_NORMAL;
		}
	}
	m_pAioWork->Send2ClientRef(data, false, false);
}

void CSendThread::SendSingleBcMsg(S_CGATE_SMSG *msg, bool islock, const CGATE_HEAD *wireHead)
{
	PSOCKET_POOL_DATA info = m_pAioWork->GetPoolData(msg->index);
	if (info == NULL)
	{
		return;
	}
	CSendConnectionGuard guard(&info->s_mutex, islock);
	if (info->s_cLifeState != AIO_SLOT_ACTIVE || info->s_hSocket == INVALID_SOCKET ||
	    info->s_cCheckFlag != CHECKFLAG_NORMAL || msg->data.head.nLen > sizeof(msg->data.buffer))
	{
		return;
	}
	SOCKET_SEND_DATA data;
	bzero(&data, offsetof(SOCKET_SEND_DATA, s_sSendBuffer));
	data.s_nIndex = info->s_nIndex;
	data.s_nTimestamp = 0; // 保持公共广播队列分类，外层连接锁保护本次提交。
	data.s_nTotalLen = CGATEHEADLEN + msg->data.head.nLen;
	data.s_nHook = msg->nkey;
	data.s_nTxCode = msg->txcode;
	data.s_serial = msg->s_nDrebSerial;
	if (data.s_nTotalLen > sizeof(data.s_sSendBuffer))
	{
		return;
	}
	CGATE_HEAD head;
	if (wireHead == NULL)
	{
		head = msg->data.head;
		Endian2CommCrc(head);
		wireHead = &head;
	}
	memcpy(data.s_sSendBuffer, wireHead, CGATEHEADLEN);
	memcpy(data.s_sSendBuffer + CGATEHEADLEN, msg->data.buffer, msg->data.head.nLen);
	if (m_pAioWork->Send2ClientRef(data, false, false))
	{
		++m_nSendCustNum;
	}
}
// 每个客户端使用独立的 RAII 连接锁，覆盖有效性、认证与订阅检查及发送；提前 continue 自动释放。
void CSendThread::SendBCMsg(S_CGATE_SMSG *msg)
{
	if (msg->data.head.nLen > sizeof(msg->data.buffer))
	{
		return;
	}
	CBF_AIO_Pool::ACTIVE_CONNECTION_SNAPSHOT connections = m_pAioWork->GetActiveConnections();
	if (connections->empty())
	{
		return;
	}
	S_CGATE_SMSG senddata;
	CopySendMessage(senddata, *msg);
	senddata.timestamp = 0;
	CGATE_HEAD wireHead = msg->data.head;
	Endian2CommCrc(wireHead); // 公共头与客户无关，每条广播只计算一次字节序及 CRC。
#ifdef NDSUBSCRIBE
	S_CGATE_SMSG level1Data;
	CGATE_HEAD level1Head;
	bool level1Prepared = false;
#endif
	for (size_t i = 0; i < connections->size(); ++i)
	{
		PSOCKET_POOL_DATA info = (*connections)[i];
		// 快照只保证槽位指针稳定；关闭、重连、认证及订阅必须在连接锁内重新检查。
		CBF_PMutex guard(&info->s_mutex);
		if (info->s_cLifeState != AIO_SLOT_ACTIVE || info->s_hSocket == INVALID_SOCKET ||
		    info->s_cCheckFlag != CHECKFLAG_NORMAL)
		{
			continue;
		}
		CSubScribeInfo *subscription = (CSubScribeInfo *)info->ptr;
		if (subscription == NULL)
		{
			continue;
		}
		const bool requireSubscription = msg->isBC != 1 || !(m_pRes->g_nQuoSubScribe == 0 && msg->prio == 2);
		if (requireSubscription && !subscription->IsSubscribe(msg->data.head.stDest.nServiceNo, msg->nkey, msg->ndate, msg->ntime))
		{
#ifdef NDSUBSCRIBE
			if (msg->isBC == 1 && msg->data.head.stDest.nServiceNo == FUNC_QUOTATION &&
			    subscription->IsSubscribe(FUNC_QUOTATION_LEVEL1, msg->nkey, msg->ndate, msg->ntime))
			{
				// Level1 内容同样与客户无关，一次转换后复用；不在每个客户上重复解压。
				if (!level1Prepared)
				{
					char buffer[1000];
					unsigned int length = sizeof(buffer);
					if (msg->data.head.stComm.cZip != 0)
					{
						if (!CBF_Tools::Uncompress((unsigned char *)buffer, length,
						    (unsigned char *)msg->data.buffer, msg->data.head.nLen))
						{
							continue;
						}
					}
					else
					{
						length = msg->data.head.nLen;
						if (length > sizeof(buffer))
						{
							continue;
						}
						memcpy(buffer, msg->data.buffer, length);
					}
					if (length < 76)
					{
						continue;
					}
					const short level = 1;
					memcpy(buffer + 54, &level, sizeof(level));
					CopySendMessage(level1Data, *msg);
					level1Data.data.head.stComm.cZip = 0;
					level1Data.data.head.nLen = 76;
					memcpy(level1Data.data.buffer, buffer, 76);
					level1Head = level1Data.data.head;
					Endian2CommCrc(level1Head);
					level1Prepared = true;
				}
				level1Data.index = info->s_nIndex;
				SendSingleBcMsg(&level1Data, false, &level1Head);
			}
#endif
			continue;
		}
		senddata.index = info->s_nIndex;
		SendSingleBcMsg(&senddata, false, &wireHead);
	}
	++m_nSendQuoteNum;
}

std::string CSendThread::GetMsgType(int type)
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
std::string CSendThread::GetDrebCmdType(int cmdtype)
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
void CSendThread::Endian2CommCrc(CGATE_HEAD &head)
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
	head.stComm.nCrc = m_pEndian.CRC(&head, sizeof(CGATE_HEAD));
	//	m_pLog->LogMp(LOG_DEBUG,__FILE__,__LINE__,"CRC值[%d]",head.stComm.nCrc);
	m_pEndian.Endian2Comm((unsigned char *)&(head.stComm.nCrc), sizeof(head.stComm.nCrc));
}

bool CSendThread::Encrypt(S_CGATE_SMSG *msg)
{
	S_SEND_SESSION session;
	return CaptureSession(msg, session) && Encrypt(msg, session);
}

bool CSendThread::Encrypt(S_CGATE_SMSG *msg, const S_SEND_SESSION &session)
{
	const S_SEND_SESSION *info = &session;
	switch (msg->data.head.stComm.cMsgType)
	{
	case MSG_GATEPING: //数据不用加密压缩
		break;
	case MSG_GATEPKISTEP1: //压缩+固定密钥
		if (!ZipBuf(info, &(msg->data), 14))
		{
			m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "压缩+固定密钥加密出错");
			return false;
		}
		break;
	case MSG_GATEPKISTEP2: //压缩+固定密钥
		if (!ZipBuf(info, &(msg->data), 14))
		{
			m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "压缩+固定密钥加密出错");
			return false;
		}
		break;
	case MSG_GATEPKISTEP3: //压缩+加密公钥
		if (!ZipBuf(info, &(msg->data), 15))
		{
			m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "压缩+加密公钥加密出错");
			return false;
		}
		break;
	case MSG_GATESMS:
	case MSG_GATELOGIN: //压缩+会话密钥DES
	case MSG_GATEREQ:
	case MSG_PUSH:
		if (!ZipBuf(info, &(msg->data), 4))
		{
			m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "压缩+会话密钥DES加密出错");
			return false;
		}
		break;
	default:
		m_pLog->LogMp(LOG_DEBUG,
		              __FILE__,
		              __LINE__,
		              "消息类型[%s]不用加密压缩处理",
		              GetMsgType(msg->data.head.stComm.cMsgType).c_str());
		break;
	}
	return true;
}
bool CSendThread::ZipBuf(const S_SEND_SESSION *info, PCGATE_COMMSTRU data, int nZipFlag)
{
	//0明文 1des加密密钥长度16 2压缩 3DES加密 4DES加密并压缩
	if (data->head.stComm.cZip != 0 && data->head.stComm.cZip != FLAG_ZIP)
	{
		return false;
	}
	if (data->head.nLen == 0)
	{
		return true;
	}
	char zipDataBuf[CLIENTDATASIZE + 1];
	bzero(zipDataBuf, sizeof(zipDataBuf));
	unsigned int ziplen = CLIENTDATASIZE;
	int deslen = 0;
	unsigned short shortlen;

	m_pGateLog->LogCgate(LOG_DEBUG, data, info->s_nIndex, info->s_sSessionKey);

	switch (nZipFlag)
	{
	case FLAG_ZIPSESSIONKEY:
		if (m_pRes->g_nZipFlag == 1)
		{
			if (data->head.stComm.cZip == 0)
			{
				ziplen = CLIENTDATASIZE;
				memcpy(zipDataBuf, data->buffer, data->head.nLen);
				if (!CBF_Tools::Compress(
				        (unsigned char *)data->buffer, ziplen, (unsigned char *)(zipDataBuf), data->head.nLen))
				{
					m_pLog->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__, "数据压缩失败");
					return false;
				}
				data->head.nLen = ziplen;
				data->head.stComm.cZip = FLAG_ZIP;
				m_pGateLog->LogCgate(LOG_DEBUG, data, info->s_nIndex, info->s_sSessionKey);
			}
			if (data->head.stComm.cZip != FLAG_ZIP)
			{
				m_pLog->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__, "数据不是压缩数据");
				return false;
			}
			deslen = data->head.nLen;

			if (m_pRes->g_nEncryptFlag == 1)
			{
				if (m_pDesSend.EncryptString(data->buffer, deslen, info->s_sSessionKey) <= 0)
				{
					m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "加密出错");
					return false;
				}
				if (atoi(info->s_sSessionKey) == 0)
				{
					m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "加密出错 密钥[%s]", info->s_sSessionKey);
				}
				data->head.nLen = deslen;
				data->head.stComm.cZip = FLAG_ZIPSESSIONKEY;
			}
		}
		else
		{
			deslen = data->head.nLen;
			if (m_pRes->g_nEncryptFlag == 1)
			{
				if (m_pDesSend.EncryptString(data->buffer, deslen, info->s_sSessionKey) <= 0)
				{
					m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "加密出错");
					return false;
				}
				if (atoi(info->s_sSessionKey) == 0)
				{
					m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "加密出错 密钥[%s]", info->s_sSessionKey);
				}
				data->head.nLen = deslen;
				if (data->head.stComm.cZip == 0)
				{
					data->head.stComm.cZip = FLAG_SESSIONKEY;
				}
				else
				{
					data->head.stComm.cZip = FLAG_ZIPSESSIONKEY;
				}
			}
		}

		break;
	case FLAG_ZIPFIXEDKEY:
		if (m_pRes->g_nZipFlag == 1)
		{
			if (data->head.stComm.cZip == 0)
			{
				ziplen = CLIENTDATASIZE;
				memcpy(zipDataBuf, data->buffer, data->head.nLen);
				if (!CBF_Tools::Compress(
				        (unsigned char *)data->buffer, ziplen, (unsigned char *)(zipDataBuf), data->head.nLen))
				{
					m_pLog->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__, "数据压缩失败");
					return false;
				}
				data->head.nLen = ziplen;
				data->head.stComm.cZip = FLAG_ZIP;
				m_pGateLog->LogCgate(LOG_DEBUG, data, info->s_nIndex, info->s_sSessionKey);
			}
			//不加密，多线程加密可能会导致数据解不开

			// 				if (data->head.stComm.cZip != FLAG_ZIP)
			// 				{
			// 					m_pLog->LogMp(LOG_ERROR_GENERAL,__FILE__,__LINE__,"数据不是压缩数据");
			// 					return false;
			// 				}
			// 				deslen = data->head.nLen;
			// 				if (m_pDesSend.EncryptString(data->buffer,deslen,DESENCRYPTKEY3)<=0)
			// 				{
			// 					m_pLog->LogMp(LOG_ERROR_FAULT,__FILE__,__LINE__,"加密出错");
			// 					return false;
			// 				}
			// 				data->head.nLen = deslen;
			//				data->head.stComm.cZip = FLAG_ZIPFIXEDKEY;
		}
		else
		{
		}
		break;
	case FLAG_ZIPCERTKEY:
		if (m_pRes->g_nZipFlag == 1)
		{
			if (data->head.stComm.cZip == 0)
			{
				memcpy(zipDataBuf, data->buffer, data->head.nLen);
				ziplen = CLIENTDATASIZE;
				if (!CBF_Tools::Compress(
				        (unsigned char *)data->buffer, ziplen, (unsigned char *)(zipDataBuf), data->head.nLen))
				{
					m_pLog->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__, "数据压缩失败");
					return false;
				}
				data->head.nLen = ziplen;
				data->head.stComm.cZip = FLAG_ZIP;
				m_pGateLog->LogCgate(LOG_DEBUG, data, info->s_nIndex, info->s_sSessionKey);
			}
			if (data->head.stComm.cZip != FLAG_ZIP)
			{
				m_pLog->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__, "数据不是压缩数据");
				return false;
			}
			if (m_pRes->g_nUseCert == 1)
			{
				shortlen = data->head.nLen;
				m_pLog->LogMp(LOG_PROMPT,
				              __FILE__,
				              __LINE__,
				              "ip[%s] index[%d] 加密公钥长度[%d]",
				              inet_ntoa(info->s_pSocketAddr.sin_addr),
				              info->s_nIndex,
				              info->s_nEncryptPubKeyLen);
				if (!m_pRes->g_pCertClass->Encrypt(
				        info->s_sEncryptPubKey, info->s_nEncryptPubKeyLen, data->buffer, shortlen))
				{
					m_pLog->LogMp(
					    LOG_ERROR_FAULT, __FILE__, __LINE__, "加密出错 %s", m_pRes->g_pCertClass->GetErrMsg().c_str());
					return false;
				}
				data->buffer[shortlen] = 0;
				data->head.nLen = shortlen;
				data->head.stComm.cZip = FLAG_ZIPCERTKEY;
			}
		}
		else
		{
			if (m_pRes->g_nUseCert == 1)
			{
				shortlen = data->head.nLen;
				m_pLog->LogMp(LOG_PROMPT,
				              __FILE__,
				              __LINE__,
				              "ip[%s] index[%d] 加密公钥长度[%d]",
				              inet_ntoa(info->s_pSocketAddr.sin_addr),
				              info->s_nIndex,
				              info->s_nEncryptPubKeyLen);
				if (!m_pRes->g_pCertClass->Encrypt(
				        info->s_sEncryptPubKey, info->s_nEncryptPubKeyLen, data->buffer, shortlen))
				{
					m_pLog->LogMp(
					    LOG_ERROR_FAULT, __FILE__, __LINE__, "加密出错 %s", m_pRes->g_pCertClass->GetErrMsg().c_str());
					return false;
				}
				data->buffer[shortlen] = 0;
				data->head.nLen = shortlen;
				if (data->head.stComm.cZip == 0)
				{
					data->head.stComm.cZip = FLAG_CERTKEY;
				}
				else
				{
					data->head.stComm.cZip = FLAG_ZIPCERTKEY;
				}
			}
		}
		break;
	default:
		return true;
	}
	m_pGateLog->LogCgate(LOG_DEBUG, data, info->s_nIndex, info->s_sSessionKey);
	return true;
}

bool CSendThread::UnzipDrebBuf(S_CGATE_SMSG &data)
{
	//0明文 1des加密密钥长度16 2压缩 3DES加密 4DES加密并压缩
	if (data.data.head.nLen == 0)
	{
		return true;
	}
	if (data.data.head.stComm.cZip > 0 && data.data.head.stComm.cZip <= 4)
	{
		int ddlen;
		switch (data.data.head.stComm.cZip)
		{
		case 1:
			ddlen = data.data.head.nLen;
			if (m_pDes.UncryptString(data.data.buffer, ddlen, DESENCRYPTKEY) < 1)
			{
				m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "解密出错");
				return false;
			}
			data.data.head.nLen = ddlen;
			data.data.head.stComm.cZip = 0;
			break;
		case 2:
			break;
		case 3:
			ddlen = data.data.head.nLen;
			if (m_pDes.UncryptString(data.data.buffer, ddlen, DESENCRYPTKEY3) < 1)
			{
				m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "解密出错");
				return false;
			}
			data.data.head.nLen = ddlen;
			data.data.head.stComm.cZip = 0;
			break;
		case 4:
			ddlen = data.data.head.nLen;
			if (m_pDes.UncryptString(data.data.buffer, ddlen, DESENCRYPTKEY3) < 1)
			{
				m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "解密出错");
				return false;
			}
			data.data.head.nLen = ddlen;
			data.data.head.stComm.cZip = 2;
			break;
		default:
			return false;
		}
	}

	return true;
}

void CSendThread::SendSubscribeMsg(S_CGATE_SMSG *msg)
{
	// 复用活动快照遍历；isBC != 1 的回报广播始终执行订阅校验。
	SendBCMsg(msg);
}
