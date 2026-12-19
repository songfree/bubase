// 向多个总线发送请求时使用明确的自动选路哨兵，由 DREBAPI 在已认证连接中选择。

// MsgThread.cpp: implementation of the CMsgThread class.
//
//////////////////////////////////////////////////////////////////////

#include "MsgThread.h"
#include "dreberrcode.h"

#define DESENCRYPTKEY3 "wms13711songfree"
//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CMsgThread::CMsgThread()
{
	m_pRes = NULL;
	m_pMemPool = NULL;

	m_sThreadName, "CMsgThread";
    bzero(m_sDestBuffer, sizeof(m_sDestBuffer));
    bzero(m_sSrcBuffer, sizeof(m_sSrcBuffer));
    
}

CMsgThread::~CMsgThread()
{
}
std::string CMsgThread::GenSignString()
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
void CMsgThread::ExitThreadInstance()
{
	return;
}
bool CMsgThread::InitThreadInstance()
{
	return true;
}
bool CMsgThread::PushData(S_BPC_RSMSG data)
{
    return (!m_pPoolData.PushData(data));
}
bool CMsgThread::SetGlobalVar(CGateResource *res, CBF_BufferPool *mempool, CBF_DrebServer *drebapi, CIAioSend* aiosend, CSendData* senddata)
{
	m_pRes = res;
	m_pDrebApi = drebapi;
	m_pMemPool = mempool;
	m_pAioSend = aiosend;
    m_pSendData = senddata;
	m_pPoolData.m_pRes = m_pRes;

	m_pLog = m_pRes->g_pLog;
	m_pDesZip.SetLogPara(m_pLog);
    m_pGateLog = &(m_pRes->g_pGateLog);
	return true;
}
int CMsgThread::Run()
{
	m_pLog->LogMp(LOG_PROMPT, __FILE__, __LINE__, "启动消息处理线程");
	while (!m_pRes->g_bIsExit)
	{
		if (m_pPoolData.GetData(m_pDataBuf))
		{
            if (!ProcessGateData(m_pDataBuf))
            {
                if (m_pDataBuf.sMsgBuf != NULL)
                {
                    m_pMemPool->PoolFree(m_pDataBuf.sMsgBuf);
                    m_pDataBuf.sMsgBuf = NULL;
                }
                continue;
            }
			//分发数据
			Dispatch();
		}
	}
	m_pLog->LogMp(LOG_WARNNING, __FILE__, __LINE__, "停止消息处理线程");
	return 0;
}
bool CMsgThread::ProcessGateData(S_BPC_RSMSG data)
{
    if (data.sMsgBuf == NULL)
    {
        return false;
    }
    // 关闭通知已包含完整的总线报文；此时原连接可以已关闭、归还甚至复用。
    if (data.sMsgBuf->sBpcHead.cMsgType == MSG_GATECLOSE)
    {
        return true;
    }

    PSOCKET_POOL_DATA info = m_pAioSend->GetAioInfo(data.index);
    if (info == NULL)
    {
        m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "连接index[%d]非法", data.index);
        return false;
    }
    S_RECV_SESSION session;
    {
        CBF_PMutex guard(&info->s_mutex);
        // index 只标识池槽；时间戳才区分同一槽上的旧连接和新连接。
        if (info->s_cLifeState != AIO_SLOT_ACTIVE || info->s_hSocket == INVALID_SOCKET ||
            info->s_nTimestamp != data.s_nDrebSerial)
        {
            return false;
        }
        session.index = info->s_nIndex;
        session.timestamp = data.s_nDrebSerial;
        memcpy(session.sessionKey, info->s_sSessionKey, sizeof(session.sessionKey));
    }

    memcpy(&m_pGatemsg.head, data.sBpuGroupName, CGATEHEADLEN);
    if (m_pGatemsg.head.nLen > sizeof(m_pGatemsg.buffer) ||
        m_pGatemsg.head.nLen > sizeof(data.sMsgBuf->sBuffer))
    {
        return false;
    }
    if (m_pGatemsg.head.nLen > 0)
    {
        memcpy(m_pGatemsg.buffer, data.sMsgBuf->sBuffer, m_pGatemsg.head.nLen);
    }
    // 解码只访问当前线程的报文、DES/临时区和会话快照，不持有连接锁。
    const bool decoded = UnzipBuf(session, m_pGatemsg);

    CBF_PMutex guard(&info->s_mutex);
    // 解码期间可能发生断线、槽位复用或密钥更新；旧任务不得提交到新会话。
    if (info->s_cLifeState != AIO_SLOT_ACTIVE || info->s_hSocket == INVALID_SOCKET ||
        info->s_nTimestamp != session.timestamp ||
        memcmp(info->s_sSessionKey, session.sessionKey, sizeof(session.sessionKey)) != 0)
    {
        return false;
    }
    if (!decoded)
    {
        m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "数据解密解压缩失败");
        m_pGatemsg.head.stComm.cRaflag = 1;
        m_pGatemsg.head.stComm.cZip = 0;
        m_pGatemsg.head.nLen = 0;
        m_pGatemsg.head.nRetCode = ERR_DATA_ENCRYPTZIP;
        SendData(&m_pGatemsg, session.index);
        return false;
    }
    // 保持原接收回调的锁约定：状态更新及订阅对象访问与 OnClosed 互斥。
    return ProcessRcvMsg(info, m_pGatemsg, session.timestamp);
}
void CMsgThread::Dispatch()
{
	// SendMsg 会接管并回收池块，连接标识必须在调用前保存，不能事后再读 sMsgBuf。
	// 关闭通知没有客户端请求；已有应答也不再生成应答，避免误用上一次的 m_pGatemsg。
	const bool needReply = m_pDataBuf.sMsgBuf->sBpcHead.cMsgType != MSG_GATECLOSE &&
	    m_pDataBuf.sMsgBuf->sDBHead.cRaflag == 0;
	const int requestIndex = m_pDataBuf.sMsgBuf->sDBHead.s_Sinfo.s_nGateIndex;
	const unsigned int requestTimestamp = m_pDataBuf.sMsgBuf->sDBHead.s_Sinfo.s_nHook;

	// 修复 C09：使用明确的自动路由标志，总线数量增加时含义不会变。
	m_pDataBuf.sMsgBuf->sBpcHead.nIndex = DREB_AUTO_ROUTE;
	LogDrebHead(LOG_DEBUG, m_pDataBuf.sMsgBuf->sDBHead, "发到总线的数据 ", __FILE__, __LINE__);
	const int result = m_pDrebApi->SendMsg(m_pDataBuf);
	// 返回 0/1 表示已发送/已入队；失败时也已接管缓冲，不可再次释放或重发原请求。
	if (result < 0 || result >= 100)
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "转发总线失败 result[%d]", result);
		if (!needReply)
		{
			return;
		}

		PSOCKET_POOL_DATA info = m_pAioSend->GetAioInfo(requestIndex);
		if (info == NULL)
		{
			return;
		}
		CBF_PMutex guard(&info->s_mutex);
		// 总线发送期间可能已断线或复用槽位，错误应答只能交付给原请求会话。
		if (info->s_cLifeState != AIO_SLOT_ACTIVE || info->s_hSocket == INVALID_SOCKET ||
		    info->s_nTimestamp != requestTimestamp)
		{
			return;
		}

		// m_pGatemsg 是本线程保留的客户端报文，保留原流水和路由，仅返回无正文的系统错误。
		m_pGatemsg.head.nRetCode = ERR_SYSTEM;
		m_pGatemsg.head.stComm.cRaflag = 1;
		m_pGatemsg.head.stComm.cZip = 0;
		m_pGatemsg.head.stComm.cNextFlag = 0;
		m_pGatemsg.head.nLen = 0;
		bool replyAccepted;
		if (info->s_cCheckFlag == CHECKFLAG_NORMAL)
		{
			// 已登录连接走原发送队列，发送线程还会复核时间戳并完成加密及字节序转换。
			replyAccepted = SendData(&m_pGatemsg, requestIndex, false, (int)requestTimestamp) >= 0;
		}
		else
		{
			// 验证尚未完成时不能进入只接收正常会话的发送线程，沿用认证消息的直接发送路径。
			replyAccepted = SendData(&m_pGatemsg, requestIndex) > 0;
		}
		if (!replyAccepted)
		{
			m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__,
			    "发送总线失败应答失败 index[%d] serial[%d] result[%d]",
			    requestIndex, m_pGatemsg.head.stDest.nSerial, result);
		}
	}

	return;
}

void CMsgThread::LogDrebHead(int loglevel, DREB_HEAD head, const char *msg, const char *filename, int fileline)
{
	//bzero(m_headMsg,sizeof(m_headMsg));
	sprintf(m_headMsg,
	        "%s DREBHEAD信息 cZip=%d cCmd=%s cRaflag=%d cNextFlag=%d cDrebAffirm=%d s_nNodeId=%d \
	   s_cNodePrivateId=%d s_nSvrMainId=%d s_cSvrPrivateId=%d s_nHook=%d s_nSerial=%d \
	   s_nDrebSerial=%d s_nIndex=%d d_nNodeId=%d d_cNodePrivateId=%d d_nSvrMainId=%d \
	   d_cSvrPrivateId=%d d_nServiceNo=%d a_nNodeId=%d a_cNodePrivateId=%d a_nRetCode=%d \
	   n_nNextNo=%d n_nNextOffset=%d b_nSerial=%d b_cIndex=%d nLen=%d",
	        "%s",
	        head.cZip,
	        GetDrebCmdType(head.cCmd).c_str(),
	        head.cRaflag,
	        head.cNextFlag,
	        head.cDrebAffirm,
	        head.s_Sinfo.s_nNodeId,
	        head.s_Sinfo.s_cNodePrivateId,
	        head.s_Sinfo.s_nSvrMainId,
	        head.s_Sinfo.s_cSvrPrivateId,
	        head.s_Sinfo.s_nHook,
	        head.s_Sinfo.s_nSerial,
	        head.s_Sinfo.s_nDrebSerial,
	        head.s_Sinfo.s_nIndex,
	        head.d_Dinfo.d_nNodeId,
	        head.d_Dinfo.d_cNodePrivateId,
	        head.d_Dinfo.d_nSvrMainId,
	        head.d_Dinfo.d_cSvrPrivateId,
	        head.d_Dinfo.d_nServiceNo,
	        head.a_Ainfo.a_nNodeId,
	        head.a_Ainfo.a_cNodePrivateId,
	        head.a_Ainfo.a_nRetCode,
	        head.n_Ninfo.n_nNextNo,
	        head.n_Ninfo.n_nNextOffset,
	        head.b_Cinfo.b_nSerial,
	        head.b_Cinfo.b_cIndex,
	        head.nLen);
	m_pLog->LogMp(loglevel, filename, fileline, m_headMsg, msg);
}

bool CMsgThread::UnzipBuf(const S_RECV_SESSION& session, CGATE_COMMSTRU& data)
{
    if (data.head.nLen > sizeof(data.buffer))
    {
        return false;
    }
    if (data.head.nLen == 0 || data.head.stComm.cZip == 0)
    {
        return true;
    }
    m_pGateLog->LogCgate(LOG_DEBUG, &data, session.index, session.sessionKey);

    // #ifdef LINUX
    // 	jmp_buf sJmp;
    // 	if(!setjmp(sJmp))
    // 	{
    // 		char* s = (char *)alloca(4096);
    // 		memset(s, 0, 4096);
    // 		longjmp(sJmp, 1);
    // 	}
    // #endif

    unsigned int ziplen = CLIENTDATASIZE;
    int deslen;
    unsigned short shortlen;
    int desnum = 0;
    bool issuccess = false;
    switch (data.head.stComm.cZip)
    {
    case FLAG_ZIP:
        break;
    case FLAG_ZIPSESSIONKEY:
        while (desnum < 3)
        {
            memcpy(m_sSrcBuffer, data.buffer, data.head.nLen);
            deslen = data.head.nLen;
            if (m_pDes.UncryptString(m_sSrcBuffer, deslen, session.sessionKey) <= 0 ||
                deslen <= 0 || (unsigned int)deslen > (unsigned int)data.head.nLen - 8)
            {
                m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "解密出错 [%s] %d", session.sessionKey, deslen);
                return false;
            }

            if (m_pRes->g_nUnCommpress == 1)
            {
                ziplen = sizeof(data.buffer);
                if (!CBF_Tools::Uncompress(
                    (unsigned char*)m_sDestBuffer, ziplen, (unsigned char*)m_sSrcBuffer, deslen))
                {
                    m_pLog->LogMp(LOG_ERROR_FAULT,
                        __FILE__,
                        __LINE__,
                        "解压缩出错 可能是解密的数据已经不对 次数[%d] [%s]",
                        desnum,
                        session.sessionKey);
                    desnum++;
                    continue; //再次尝试解密
                }
                issuccess = true;
                data.head.nLen = ziplen;
                data.head.stComm.cZip = 0;
                memcpy(data.buffer, m_sDestBuffer, ziplen);
                m_pGateLog->LogCgate(LOG_DEBUG, &data, session.index, session.sessionKey);
                m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "解压缩成功 次数[%d] [%s]", desnum, session.sessionKey);
                break;
            }
            else
            {
                issuccess = true;
                data.head.nLen = deslen;
                data.head.stComm.cZip = FLAG_ZIP;
                memcpy(data.buffer, m_sSrcBuffer, deslen);
                m_pGateLog->LogCgate(LOG_DEBUG, &data, session.index, session.sessionKey);
                break;
            }
        }
        if (!issuccess)
        {
            return false;
        }
        break;
    case FLAG_SESSIONKEY:
    {
        // 原地解密前校验原文长度，为库函数补 NUL 的位置保留空间。
        char plainLenText[9] = { 0 };
        if (data.head.nLen <= 8)
        {
            return false;
        }
        memcpy(plainLenText, data.buffer, 8);
        const int plainLen = atoi(plainLenText);
        if (plainLen <= 0 || (unsigned int)plainLen > (unsigned int)data.head.nLen - 8)
        {
            return false;
        }
        deslen = data.head.nLen;
        // unencrypt64 支持原地解密，省去转入、转出共享临时区的两次拷贝。
        if (m_pDes.UncryptString(data.buffer, deslen, session.sessionKey) <= 0 ||
            deslen <= 0 || (unsigned int)deslen > (unsigned int)data.head.nLen - 8)
        {
            m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "解密出错 [%s] %d", session.sessionKey, deslen);
            return false;
        }
        data.head.nLen = deslen;
        data.head.stComm.cZip = 0;
        break;
    }
    case FLAG_ZIPFIXEDKEY:
        memcpy(m_sSrcBuffer, data.buffer, data.head.nLen);
        deslen = data.head.nLen;
        if (m_pDes.UncryptString(m_sSrcBuffer, deslen, DESENCRYPTKEY3) <= 0 ||
            deslen <= 0 || (unsigned int)deslen > (unsigned int)data.head.nLen - 8)
        {
            m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "解密出错 [%s]", session.sessionKey);
            return false;
        }
        data.head.nLen = deslen;
        data.head.stComm.cZip = 2;
        m_pGateLog->LogCgate(LOG_DEBUG, &data, session.index, session.sessionKey);

        ziplen = CLIENTDATASIZE;
        if (!CBF_Tools::Uncompress((unsigned char*)m_sDestBuffer, ziplen, (unsigned char*)m_sSrcBuffer, deslen))
        {
            m_pLog->LogMp(
                LOG_ERROR_FAULT, __FILE__, __LINE__, "解压缩出错 可能是解密的数据已经不对 [%s]", session.sessionKey);
            return false;
        }
        data.head.nLen = ziplen;
        data.head.stComm.cZip = 0;
        memcpy(data.buffer, m_sDestBuffer, ziplen);
        break;
    case FLAG_FIXEDKEY:

        memcpy(m_sSrcBuffer, data.buffer, data.head.nLen);
        deslen = data.head.nLen;
        if (m_pDes.UncryptString(m_sSrcBuffer, deslen, DESENCRYPTKEY3) <= 0 ||
            deslen <= 0 || (unsigned int)deslen > (unsigned int)data.head.nLen - 8)
        {
            m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "解密出错 [%s]", session.sessionKey);
            return false;
        }
        memcpy(data.buffer, m_sSrcBuffer, deslen);
        data.head.nLen = deslen;
        data.head.stComm.cZip = 0;
        break;
    case FLAG_ZIPCERTKEY:
        memcpy(m_sSrcBuffer, data.buffer, data.head.nLen);
        deslen = data.head.nLen;
        if (m_pRes->g_nUseCert == 1)
        {
            shortlen = data.head.nLen;
            if (!m_pRes->g_pCertClass->UnEncrypt(m_sSrcBuffer, shortlen) || shortlen > data.head.nLen)
            {
                m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "解密出错");
                return false;
            }
            deslen = shortlen;
            data.head.stComm.cZip = FLAG_ZIP;
        }
        ziplen = CLIENTDATASIZE;
        if (!CBF_Tools::Uncompress((unsigned char*)m_sDestBuffer, ziplen, (unsigned char*)m_sSrcBuffer, deslen))
        {
            m_pLog->LogMp(
                LOG_ERROR_FAULT, __FILE__, __LINE__, "解压缩出错 可能是解密的数据已经不对 [%s]", session.sessionKey);
            return false;
        }
        data.head.nLen = ziplen;
        data.head.stComm.cZip = 0;
        memcpy(data.buffer, m_sDestBuffer, ziplen);
        break;
    case FLAG_CERTKEY:
        if (m_pRes->g_nUseCert == 1)
        {
            shortlen = data.head.nLen;
            if (!m_pRes->g_pCertClass->UnEncrypt(data.buffer, shortlen) || shortlen > data.head.nLen)
            {
                m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "解密出错");
                return false;
            }
            data.head.nLen = shortlen;
            data.head.stComm.cZip = 0;
        }
        break;
    default:
        m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "未知的标志类型[%d]", data.head.stComm.cZip);
        return false;
    }
    return true;
}

bool CMsgThread::ZipBuf(PSOCKET_POOL_DATA info, PCGATE_COMMSTRU data, int nZipFlag)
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
                    (unsigned char*)data->buffer, ziplen, (unsigned char*)(zipDataBuf), data->head.nLen))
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
                    (unsigned char*)data->buffer, ziplen, (unsigned char*)(zipDataBuf), data->head.nLen))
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
                    (unsigned char*)data->buffer, ziplen, (unsigned char*)(zipDataBuf), data->head.nLen))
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

bool CMsgThread::ProcessRcvMsg(PSOCKET_POOL_DATA info, CGATE_COMMSTRU& data, unsigned int requestTimestamp)
{
    // 调用方持有 info->s_mutex，并已校验请求代次；应答始终使用入队时的时间戳。

    // #define  MSG_GATEPING      1          //和网关的PING消息
    // #define  MSG_GATEREQ       2          //发给网关的请求数据
    // #define  MSG_GATELOGIN     3          //网关登录
    // #define  MSG_GATESMS       4          //网关验证
    // #define  MSG_PUSH          5          //api收到的推送数据流，公共流(行情、公告)，私有流(回报等)
    // #define  MSG_GATEPKISTEP1  6          //网关PKI认证第一步 网关返回签名串
    // #define  MSG_GATEPKISTEP2  7          //网关PKI认证第二步 API发给网关签名及证书公钥、签名字符串
    // #define  MSG_GATEPKISTEP3  8          //网关PKI认证第三步 网关发给API签名及证书公钥、会话密钥

    // #define  CHECKFLAG_UNKNOW   0   //连接未知
    // #define  CHECKFLAG_STEP1    1    //接接客户端发送签名及公钥
    // #define  CHECKFLAG_STEP2    2    //接收客户端验证及登录
    // #define  CHECKFLAG_NORMAL   5    //正常连接，登录后置为正常连接
    if (info->s_cCheckFlag == CHECKFLAG_STEP1)
    {
        if (data.head.stComm.cMsgType != MSG_GATEPKISTEP2)
        {
            m_pLog->LogMp(LOG_ERROR,
                __FILE__,
                __LINE__,
                "消息非法，应为消息认证第二步 [%s]",
                GetMsgType(data.head.stComm.cMsgType).c_str());
            return false;
        }
    }

    if (info->s_cCheckFlag == CHECKFLAG_STEP2)
    {
        if (data.head.stComm.cMsgType != MSG_GATELOGIN && data.head.stComm.cMsgType != MSG_GATESMS)
        {
            m_pLog->LogMp(LOG_ERROR,
                __FILE__,
                __LINE__,
                "消息非法，应为登录或验证 [%s]",
                GetMsgType(data.head.stComm.cMsgType).c_str());
            data.head.nRetCode = ERR_CGATE_NOLOGIN;
            data.head.nLen = 0;
            //确定不加密
            SendData(&data, info->s_nIndex);
            m_pAioSend->CloseSocket(info, "消息非法"); //关闭连接
            return false;
        }
    }

    PKI_GATESTEP23* pkidata = NULL;
    char keyserial[40];
    unsigned short keyseriallen;
    unsigned short nSignBufferLen;
    unsigned short nSignPubKeyLen;
    unsigned short nRsaPubKeyLen;

    CSubScribeInfo* psub = NULL;
    char errmsg[255];
    bzero(errmsg, sizeof(errmsg));
    switch (data.head.stComm.cMsgType)
    {
    case MSG_GATEPING: //心跳消息
        data.head.stComm.cRaflag = 1;
        data.head.nLen = 0;
        data.head.stComm.cZip = 0;
        //确定不加密
        SendData(&data, info->s_nIndex, false, requestTimestamp);
        return false;
    case MSG_GATEPKISTEP2:
        // 修复 C02：先验证结构长度，再读取其中任何长度字段。
        if (m_pRes->g_nUseCert != 1 || m_pRes->g_pCertClass == NULL || info->s_cCheckFlag != CHECKFLAG_STEP1 ||
            data.head.nLen != sizeof(PKI_GATESTEP23))
        {
            data.head.nRetCode = ERR_CGATE_CHECKCERT;
            m_pLog->LogMp(LOG_ERROR,
                __FILE__,
                __LINE__,
                "验证签名失败 来自[%s] index[%d] ",
                inet_ntoa(info->s_pSocketAddr.sin_addr),
                info->s_nIndex);
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            SendData(&data, info->s_nIndex);
            m_pAioSend->CloseSocket(info, "验证签名失败"); //关闭连接
            return false;
        }
        pkidata = (PKI_GATESTEP23*)data.buffer;
        m_pEndian.Endian2LocalHost((unsigned char*)&(pkidata->nSignBufferLen), sizeof(pkidata->nSignBufferLen));
        m_pEndian.Endian2LocalHost((unsigned char*)&(pkidata->nSignStrLen), sizeof(pkidata->nSignStrLen));
        m_pEndian.Endian2LocalHost((unsigned char*)&(pkidata->nRsaPubKeyLen), sizeof(pkidata->nRsaPubKeyLen));
        m_pEndian.Endian2LocalHost((unsigned char*)&(pkidata->nSignPubKeyLen), sizeof(pkidata->nSignPubKeyLen));
        m_pEndian.Endian2LocalHost((unsigned char*)&(pkidata->nKeySerialLen), sizeof(pkidata->nKeySerialLen));

        m_pLog->LogMp(LOG_PROMPT,
            __FILE__,
            __LINE__,
            "来自[%s] index[%d] nSignBufferLen:%d nSignPubKeyLen:%d",
            inet_ntoa(info->s_pSocketAddr.sin_addr),
            info->s_nIndex,
            pkidata->nSignBufferLen,
            pkidata->nSignPubKeyLen);

        // 修复 C02：在证书库、LogBin 和补 NUL 之前统一验证内部边界。
        // 签名是二进制，可用满数组；需要补 NUL 的字符串必须留一字节。
        if (pkidata->nSignBufferLen == 0 || pkidata->nSignBufferLen > sizeof(pkidata->sSignBuffer) ||
            pkidata->nSignStrLen == 0 || pkidata->nSignStrLen >= sizeof(pkidata->sSignStr) ||
            pkidata->nSignPubKeyLen == 0 || pkidata->nSignPubKeyLen >= sizeof(pkidata->sSignPubKey) ||
            pkidata->nRsaPubKeyLen >= sizeof(pkidata->sRsaPubKey) ||
            pkidata->nKeySerialLen >= sizeof(pkidata->sKeySerial))
        {
            data.head.nRetCode = ERR_CGATE_CHECKCERT;
            m_pLog->LogMp(LOG_ERROR,
                __FILE__,
                __LINE__,
                "验证签名失败 来自[%s] index[%d] ",
                inet_ntoa(info->s_pSocketAddr.sin_addr),
                info->s_nIndex);
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            //确定不加密
            SendData(&data, info->s_nIndex);
            m_pAioSend->CloseSocket(info, "验证签名失败"); //关闭连接
            return false;
        }
        pkidata->sSignPubKey[pkidata->nSignPubKeyLen] = 0;

        if (!m_pRes->g_pCertClass->CheckSign(pkidata->sSignPubKey,
            pkidata->nSignPubKeyLen,
            info->s_sSignString,
            (unsigned short)strlen(info->s_sSignString),
            pkidata->sSignBuffer,
            pkidata->nSignBufferLen))
        {
            m_pLog->LogBin(LOG_ERROR, __FILE__, __LINE__, "客户端公钥", pkidata->sSignPubKey, pkidata->nSignPubKeyLen);
            m_pLog->LogBin(LOG_ERROR, __FILE__, __LINE__, "客户端签名", pkidata->sSignBuffer, pkidata->nSignBufferLen);
            m_pLog->LogBin(
                LOG_ERROR, __FILE__, __LINE__, "签名字符串", info->s_sSignString, strlen(info->s_sSignString));
            data.head.nRetCode = ERR_CGATE_CHECKCERT;
            m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "验证签名失败 %s", m_pRes->g_pCertClass->GetErrMsg().c_str());
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            //确定不加密
            SendData(&data, info->s_nIndex);
            m_pAioSend->CloseSocket(info, "验证签名失败"); //关闭连接
            return false;
        }
        //取对端证书序列号
        bzero(keyserial, sizeof(keyserial));
        keyseriallen = sizeof(keyserial);
        if (!m_pRes->g_pCertClass->GetCertSerial(
            pkidata->sSignPubKey, pkidata->nSignPubKeyLen, keyserial, keyseriallen))
        {
            data.head.nRetCode = ERR_CGATE_GETCLIENTCERT;
            m_pLog->LogMp(
                LOG_ERROR, __FILE__, __LINE__, "取对端证书序列号失败 %s", m_pRes->g_pCertClass->GetErrMsg().c_str());
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            //确定不加密
            SendData(&data, info->s_nIndex);
            m_pAioSend->CloseSocket(info, "取对端证书序列号失败"); //关闭连接
            return false;
        }
        //若对端送过来的证书序列号和公钥里的不一致，报错
        // 			if (strncmp(keyserial,pkidata->sKeySerial,keyseriallen) != 0)
        // 			{
        // 				data.head.nRetCode = 104;
        // 				m_pLog->LogMp(LOG_ERROR,__FILE__,__LINE__,"证书序列号不符");
        // 				SendData(&data,info->s_nIndex,true);
        // 				CloseClient(info);//关闭连接
        // 				return ;
        // 			}

        //验证签名成功 保存公钥
        memcpy(info->s_sSignPubKey, pkidata->sSignPubKey, pkidata->nSignPubKeyLen);
        info->s_nSignPubKeyLen = pkidata->nSignPubKeyLen;
        info->s_sSignPubKey[info->s_nSignPubKeyLen] = 0;

        memcpy(info->s_sEncryptPubKey, pkidata->sSignPubKey, pkidata->nSignPubKeyLen);
        info->s_nEncryptPubKeyLen = pkidata->nSignPubKeyLen;
        info->s_sEncryptPubKey[info->s_nEncryptPubKeyLen] = 0;

        //本地进行签名
        pkidata->sSignStr[pkidata->nSignStrLen] = 0;
        nSignBufferLen = 500;
        if (!m_pRes->g_pCertClass->Sign(pkidata->sSignStr, pkidata->nSignStrLen, pkidata->sSignBuffer, nSignBufferLen))
        {
            data.head.nRetCode = ERR_CGATE_SIGN;
            m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "签名失败 %s", m_pRes->g_pCertClass->GetErrMsg().c_str());
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            //确定不加密
            SendData(&data, info->s_nIndex);
            m_pAioSend->CloseSocket(info, "签名失败"); //关闭连接
            return false;
        }
        pkidata->nSignBufferLen = nSignBufferLen;

        //取本地公钥返回
        nRsaPubKeyLen = sizeof(pkidata->sRsaPubKey);
        nSignPubKeyLen = sizeof(pkidata->sSignPubKey);
        if (!m_pRes->g_pCertClass->GetPubicKey(
            pkidata->sSignPubKey, nSignPubKeyLen, pkidata->sRsaPubKey, nRsaPubKeyLen))
        {
            data.head.nRetCode = ERR_CGATE_GETLOCALPUBKEY;
            m_pLog->LogMp(
                LOG_ERROR, __FILE__, __LINE__, "取本地公钥失败 %s", m_pRes->g_pCertClass->GetErrMsg().c_str());
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            //确定不加密
            SendData(&data, info->s_nIndex);
            m_pAioSend->CloseSocket(info, "取本地公钥失败"); //关闭连接
            return false;
        }
        pkidata->nRsaPubKeyLen = nRsaPubKeyLen;
        pkidata->nSignPubKeyLen = nSignPubKeyLen;

        m_pLog->LogMp(LOG_PROMPT,
            __FILE__,
            __LINE__,
            "服务端发给[%s] index[%d]的公钥 nSignPubKeyLen:%d nRsaPubKeyLen:%d",
            inet_ntoa(info->s_pSocketAddr.sin_addr),
            info->s_nIndex,
            pkidata->nSignPubKeyLen,
            pkidata->nRsaPubKeyLen);
        //随机生成会话密钥
        data.head.stComm.cMsgType = MSG_GATEPKISTEP3;
        data.head.nRetCode = 0;
        bzero(info->s_sSessionKey, sizeof(info->s_sSessionKey));
        CBF_Tools::StringCopy(info->s_sSessionKey, 48, GenSignString().c_str());
        strcpy(pkidata->sSignStr, info->s_sSessionKey);
        pkidata->nSignStrLen = strlen(pkidata->sSignStr);

        m_pLog->LogMp(LOG_PROMPT,
            __FILE__,
            __LINE__,
            "ip[%s] index[%d] 会话密钥[%s]",
            inet_ntoa(info->s_pSocketAddr.sin_addr),
            info->s_nIndex,
            info->s_sSessionKey);

        //取本地证书序列号返回
        if (!m_pRes->g_pCertClass->GetCertSerial(
            pkidata->sSignPubKey, pkidata->nSignPubKeyLen, pkidata->sKeySerial, keyseriallen))
        {
            data.head.nRetCode = ERR_CGATE_GETLOCALCERT;
            m_pLog->LogMp(
                LOG_ERROR, __FILE__, __LINE__, "取本地证书序列号失败 %s", m_pRes->g_pCertClass->GetErrMsg().c_str());
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            //确定不加密
            SendData(&data, info->s_nIndex);
            m_pAioSend->CloseSocket(info, "取本地证书序列号失败"); //关闭连接
            return false;
        }
        pkidata->nKeySerialLen = keyseriallen;
        data.head.nLen = sizeof(PKI_GATESTEP23);
        m_pEndian.Endian2Comm((unsigned char*)&(pkidata->nSignBufferLen), sizeof(pkidata->nSignBufferLen));
        m_pEndian.Endian2Comm((unsigned char*)&(pkidata->nSignStrLen), sizeof(pkidata->nSignStrLen));
        m_pEndian.Endian2Comm((unsigned char*)&(pkidata->nRsaPubKeyLen), sizeof(pkidata->nRsaPubKeyLen));
        m_pEndian.Endian2Comm((unsigned char*)&(pkidata->nSignPubKeyLen), sizeof(pkidata->nSignPubKeyLen));
        m_pEndian.Endian2Comm((unsigned char*)&(pkidata->nKeySerialLen), sizeof(pkidata->nKeySerialLen));
        //将连接序号返回
        sprintf(pkidata->sIndex, "%d", info->s_nIndex);
        info->s_cCheckFlag = m_pRes->g_nLoginFunc == 0 ? CHECKFLAG_NORMAL : CHECKFLAG_STEP2;
        //返回网关本地公钥、证收序列号、签名结果
        //确定使用证书加密
        SendData(&data, info->s_nIndex);
        return false;
    case MSG_GATESMS:
    case MSG_GATELOGIN:
    case MSG_GATEREQ:
        m_pDataBuf.index = info->s_nIndex;
        m_pDataBuf.nRtime = time(NULL);
        if (m_pDataBuf.sMsgBuf == NULL)
        {
            data.head.nRetCode = ERR_CGATE_POOLMALLOC;
            // 修复 C03：本地错误是应答；不回送原请求体，也不以 timestamp=0 冒充广播。
            data.head.stComm.cRaflag = 1;
            data.head.stComm.cZip = 0;
            data.head.nLen = 0;
            m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "分配缓冲区失败");
            if (info->s_cCheckFlag != CHECKFLAG_NORMAL) //未验证通过，暂不发送
            {
                //确定不加密
                SendData(&data, info->s_nIndex);
            }
            else
            {
                //通过发送线程加密发送
                SendData(&data, info->s_nIndex, false, requestTimestamp);
            }

            return false;
        }
        if (info->s_cCheckFlag != CHECKFLAG_NORMAL)
        {
            if (m_pRes->g_nLoginFunc != 0)    //配置了登录功能号
            {
                if (data.head.stDest.nServiceNo != m_pRes->g_nLoginFunc)  //只能发登录
                {
                    data.head.nRetCode = ERR_CGATE_NOLOGIN;
                    data.head.stComm.cRaflag = 1;
                    data.head.stComm.cZip = 0;
                    data.head.nLen = 0;
                    m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "连接未登录，拒绝发送数据");
                    //确定不加密
                    SendData(&data, info->s_nIndex);
                    return false;
                }
            }
            else
            {
                info->s_cCheckFlag = CHECKFLAG_NORMAL;
            }
        }
        
        // 修复 C11：清的是报文头，不是 PBPCCOMMSTRU 指针本身的 4/8 字节。
        // payload 只复制有效长度，避免每个小包额外清零整个约 64KB 缓冲。
        bzero(&m_pDataBuf.sMsgBuf->sBpcHead, sizeof(m_pDataBuf.sMsgBuf->sBpcHead));
        bzero(&m_pDataBuf.sMsgBuf->sDBHead, sizeof(m_pDataBuf.sMsgBuf->sDBHead));
        if (data.head.nLen > 0 && data.head.nLen < DREBDATASIZE)
        {
            memcpy(m_pDataBuf.sMsgBuf->sBuffer, data.buffer, data.head.nLen);
        }
        else if (data.head.nLen >= DREBDATASIZE)
        {
            data.head.nRetCode = ERR_CGATE_DATALEN;
            // 修复 C03：本地错误是应答；不回送原请求体，也不以 timestamp=0 冒充广播。
            data.head.stComm.cRaflag = 1;
            data.head.stComm.cZip = 0;
            data.head.nLen = 0;
            m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "客户端数据长度不符 [%d]", data.head.nLen);
            if (info->s_cCheckFlag != CHECKFLAG_NORMAL) //未验证通过，暂不发送
            {
                //确定不加密
                SendData(&data, info->s_nIndex);
            }
            else
            {
                data.head.nLen = 0;
                data.head.stComm.cZip = 0;
                //通过发送线程加密发送
                SendData(&data, info->s_nIndex, false, requestTimestamp);
            }
            m_pMemPool->PoolFree(m_pDataBuf.sMsgBuf);
            m_pDataBuf.sMsgBuf = NULL;
            return false;
        }
        bzero(&(m_pDataBuf.sMsgBuf->sDBHead), DREBHEADLEN);
        m_pDataBuf.nTotalLen = BPCHEADLEN + DREBHEADLEN + data.head.nLen;
        //报文头
        m_pDataBuf.sMsgBuf->sDBHead.nLen = data.head.nLen;
        m_pDataBuf.sMsgBuf->sDBHead.cCmd = data.head.stComm.cCmd;
        m_pDataBuf.sMsgBuf->sDBHead.cZip = data.head.stComm.cZip;
        m_pDataBuf.sMsgBuf->sDBHead.cDrebAffirm = 0;
        m_pDataBuf.sMsgBuf->sDBHead.cNextFlag = data.head.stComm.cNextFlag; //是否是取后续包
        m_pDataBuf.sMsgBuf->sDBHead.cRaflag = data.head.stComm.cRaflag; //请求应答标志

        //目的信息、服务号交易码等
        m_pDataBuf.sMsgBuf->sDBHead.d_Dinfo.d_nNodeId = data.head.stDest.nNodeId;
        m_pDataBuf.sMsgBuf->sDBHead.d_Dinfo.d_cNodePrivateId = data.head.stDest.cNodePrivateId;
        m_pDataBuf.sMsgBuf->sDBHead.d_Dinfo.d_nSvrMainId = data.head.stDest.nSvrMainId;
        m_pDataBuf.sMsgBuf->sDBHead.d_Dinfo.d_cSvrPrivateId = data.head.stDest.cSvrPrivateId;
        m_pDataBuf.sMsgBuf->sDBHead.d_Dinfo.d_nServiceNo = data.head.stDest.nServiceNo;

        //取后续包的信息
        m_pDataBuf.sMsgBuf->sDBHead.n_Ninfo.n_nNextNo = data.head.stNext.n_nNextNo;
        m_pDataBuf.sMsgBuf->sDBHead.n_Ninfo.n_nNextOffset = data.head.stNext.n_nNextOffset;
        //连接信息、客户端流水、连接时间戳
        m_pDataBuf.sMsgBuf->sDBHead.s_Sinfo.s_nGateIndex = info->s_nIndex; //连接index
        m_pDataBuf.sMsgBuf->sDBHead.s_Sinfo.s_nSerial = data.head.stDest.nSerial; //客户端流水
        m_pDataBuf.sMsgBuf->sDBHead.s_Sinfo.s_nHook = requestTimestamp; //时间戳

        //if (data.head.stComm.cMsgType == MSG_GATELOGIN)
        //{
        //    info->s_cCheckFlag = CHECKFLAG_NORMAL;
        //}
        return true;
    case MSG_GATESUBSCRIBE: //行情或回报订阅
        if (NULL == info->ptr)
        {
            data.head.nRetCode = ERR_SYSTEM;
            m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "行情订阅时订阅类指针为NULL");
            if (info->s_cCheckFlag != CHECKFLAG_NORMAL) //未验证通过，暂不发送
            {
                data.head.nLen = 0;
                data.head.stComm.cZip = 0;
                data.head.stComm.cRaflag = 1;
                data.head.stComm.cMsgType = MSG_GATESUBSCRIBE;
                //确定不加密
                SendData(&data, info->s_nIndex);
            }
            else
            {
                data.head.nLen = 0;
                data.head.stComm.cZip = 0;
                data.head.stComm.cRaflag = 1;
                data.head.stComm.cMsgType = MSG_GATESUBSCRIBE;
                //通过发送线程加密发送
                SendData(&data, info->s_nIndex, false, requestTimestamp);
            }
            return false;
        }
        
        if (info->s_cCheckFlag != CHECKFLAG_NORMAL) //未验证通过，暂不发送
        {
            data.head.nRetCode = ERR_CGATE_NOLOGIN;
            m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "行情订阅时未登录");
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            data.head.stComm.cRaflag = 1;
            data.head.stComm.cMsgType = MSG_GATESUBSCRIBE;
            //确定不加密
            SendData(&data, info->s_nIndex);
            return false;
        }
        psub = (CSubScribeInfo*)info->ptr;
        if (psub == NULL)
        {
            return false;
        }
        m_pLog->LogMp(LOG_INFO,
            __FILE__,
            __LINE__,
            "index[%d] 来自ip[%s] 开始行情订阅",
            info->s_nIndex,
            inet_ntoa(info->s_pSocketAddr.sin_addr));
        if (!psub->Subscribe(data.buffer, data.head.nLen, errmsg))
        {
            data.head.nRetCode = ERR_CGATE_SUBSCRIBE;
            m_pLog->LogMp(LOG_ERROR,
                __FILE__,
                __LINE__,
                "index[%d] 来自ip[%s] 行情订阅失败 %s",
                info->s_nIndex,
                inet_ntoa(info->s_pSocketAddr.sin_addr),
                errmsg);
            if (info->s_cCheckFlag != CHECKFLAG_NORMAL) //未验证通过，暂不发送
            {
                data.head.nLen = 0;
                data.head.stComm.cZip = 0;
                data.head.stComm.cRaflag = 1;
                data.head.stComm.cMsgType = MSG_GATESUBSCRIBE;
                //确定不加密
                SendData(&data, info->s_nIndex);
            }
            else
            {
                data.head.nLen = 0;
                data.head.stComm.cZip = 0;
                data.head.stComm.cRaflag = 1;
                data.head.stComm.cMsgType = MSG_GATESUBSCRIBE;
                //通过发送线程加密发送
                SendData(&data, info->s_nIndex, false, requestTimestamp);
            }
            return false;
        }
        data.head.nRetCode = 0;
        m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "行情订阅成功");
        if (info->s_cCheckFlag != CHECKFLAG_NORMAL) //未验证通过，暂不发送
        {
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            data.head.stComm.cRaflag = 1;
            data.head.stComm.cMsgType = MSG_GATESUBSCRIBE;
            //确定不加密
            SendData(&data, info->s_nIndex);
        }
        else
        {
            data.head.nLen = 0;
            data.head.stComm.cZip = 0;
            data.head.stComm.cRaflag = 1;
            data.head.stComm.cMsgType = MSG_GATESUBSCRIBE;
            //通过发送线程加密发送
            SendData(&data, info->s_nIndex, false, requestTimestamp);
        }
        return false;
    default:
        return false;;
    }
    return true;
}
int CMsgThread::SendData(PCGATE_COMMSTRU data, int index, bool isimmediate, int timestamp)
{
    PSOCKET_POOL_DATA info = m_pAioSend->GetAioInfo(index);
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
int CMsgThread::SendData(PCGATE_COMMSTRU data, int index)
{
    PSOCKET_POOL_DATA info = m_pAioSend->GetAioInfo(index);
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
    //针对不同的消息进行加密压缩
    switch (data->head.stComm.cMsgType)
    {
    case MSG_GATEPING: //数据不用加密压缩
        break;
    case MSG_GATEPKISTEP1: //压缩+固定密钥
        if (!ZipBuf(info, data, FLAG_ZIPFIXEDKEY))
        {
            m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "压缩+固定密钥加密出错");
            return -1;
        }
        break;
    case MSG_GATEPKISTEP2: //压缩+固定密钥
        if (!ZipBuf(info, data, FLAG_ZIPFIXEDKEY))
        {
            m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "压缩+固定密钥加密出错");
            return -1;
        }
        break;
    case MSG_GATEPKISTEP3: //压缩+加密公钥
        if (!ZipBuf(info, data, FLAG_ZIPCERTKEY))
        {
            m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "压缩+加密公钥加密出错");
            return -1;
        }
        break;
    case MSG_GATESMS:
    case MSG_GATELOGIN: //压缩+会话密钥DES
    case MSG_GATEREQ:
    case MSG_PUSH:
    case MSG_GATESUBSCRIBE:
        if (!ZipBuf(info, data, FLAG_ZIPSESSIONKEY))
        {
            m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "压缩+会话密钥DES加密出错");
            return -1;
        }
        break;
    default:
        m_pLog->LogMp(
            LOG_DEBUG, __FILE__, __LINE__, "消息类型[%s]不用在此发送", GetMsgType(data->head.stComm.cMsgType).c_str());
        return -1;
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
    // 	Endian2CommCrc(data->head);
    // 	memcpy(dd.s_sSendBuffer,&(data->head),CGATEHEADLEN);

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
    if (!m_pAioSend->AioSendData(dd, true))
    {
        m_pLog->LogMp(
            LOG_ERROR, __FILE__, __LINE__, "认证 发送失败 index[%d] 标识[%d]", index, data->head.stDest.nSerial);
        return 0;
    }
    m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "认证 发送成功 index[%d] 标识[%d]", index, data->head.stDest.nSerial);
    return 1;
}

std::string CMsgThread::GetMsgType(int type)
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
std::string CMsgThread::GetDrebCmdType(int cmdtype)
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
void CMsgThread::Endian2CommCrc(CGATE_HEAD& head)
{
    head.stComm.nCrc = 0;
    m_pEndian.Endian2Comm((unsigned char*)&(head.nLen), sizeof(head.nLen));
    m_pEndian.Endian2Comm((unsigned char*)&(head.nRetCode), sizeof(head.nRetCode));
    m_pEndian.Endian2Comm((unsigned char*)&(head.stDest.nNodeId), sizeof(head.stDest.nNodeId));
    m_pEndian.Endian2Comm((unsigned char*)&(head.stDest.nSerial), sizeof(head.stDest.nSerial));
    m_pEndian.Endian2Comm((unsigned char*)&(head.stDest.nServiceNo), sizeof(head.stDest.nServiceNo));
    m_pEndian.Endian2Comm((unsigned char*)&(head.stDest.nSvrMainId), sizeof(head.stDest.nSvrMainId));
    m_pEndian.Endian2Comm((unsigned char*)&(head.stNext.n_nNextNo), sizeof(head.stNext.n_nNextNo));
    m_pEndian.Endian2Comm((unsigned char*)&(head.stNext.n_nNextOffset), sizeof(head.stNext.n_nNextOffset));
    if (m_pRes->g_nCrcFlag == 1)
    {
        head.stComm.nCrc = m_pEndian.CRC(&head, sizeof(CGATE_HEAD));
        m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "CRC值[%d]", head.stComm.nCrc);
        m_pEndian.Endian2Comm((unsigned char*)&(head.stComm.nCrc), sizeof(head.stComm.nCrc));
    }
}
bool CMsgThread::Endian2HostCrc(CGATE_HEAD& head)
{
    m_pEndian.Endian2LocalHost((unsigned char*)&(head.stComm.nCrc), sizeof(head.stComm.nCrc));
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

    m_pEndian.Endian2LocalHost((unsigned char*)&(head.nLen), sizeof(head.nLen));
    m_pEndian.Endian2LocalHost((unsigned char*)&(head.nRetCode), sizeof(head.nRetCode));
    m_pEndian.Endian2LocalHost((unsigned char*)&(head.stDest.nNodeId), sizeof(head.stDest.nNodeId));
    m_pEndian.Endian2LocalHost((unsigned char*)&(head.stDest.nSerial), sizeof(head.stDest.nSerial));
    m_pEndian.Endian2LocalHost((unsigned char*)&(head.stDest.nServiceNo), sizeof(head.stDest.nServiceNo));
    m_pEndian.Endian2LocalHost((unsigned char*)&(head.stDest.nSvrMainId), sizeof(head.stDest.nSvrMainId));
    m_pEndian.Endian2LocalHost((unsigned char*)&(head.stNext.n_nNextNo), sizeof(head.stNext.n_nNextNo));
    m_pEndian.Endian2LocalHost((unsigned char*)&(head.stNext.n_nNextOffset), sizeof(head.stNext.n_nNextOffset));

    return true;
}
