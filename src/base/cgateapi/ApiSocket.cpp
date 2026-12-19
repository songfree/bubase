// 握手字段按报文长度解析，兼容旧版 19 字节随机串；解密解压后再发布有效数据。

// ApiSocket.cpp: implementation of the CApiSocket class.
//
//////////////////////////////////////////////////////////////////////

#include "ApiSocket.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
#define DESENCRYPTKEY3 "wms13711songfree"

#define FLAG_FIXEDKEY 94 //固定key加密
#define FLAG_SESSIONKEY 84 //会话key加密
#define FLAG_CERTKEY 95 //证书key加密

#define FLAG_ZIPFIXEDKEY 14 //压缩并固定key加密
#define FLAG_ZIPSESSIONKEY 4 //压缩并会话key加密
#define FLAG_ZIPCERTKEY 15 //压缩并证书key加密
#define FLAG_ZIP 2 //压缩


namespace
{
// Parse fixed-width wire fields without requiring a trailing NUL or using atoi.
bool ParseGateIndex(const char *text, unsigned int length, unsigned int &index)
{
	unsigned int value = 0;
	unsigned int n = 0;
	while (n < length && text[n] != 0)
	{
		if (text[n] < '0' || text[n] > '9')
		{
			return false;
		}
		const unsigned int digit = text[n] - '0';
		if (value > (2147483647U - digit) / 10)
		{
			return false;
		}
		value = value * 10 + digit;
		++n;
	}
	if (n == 0 || value == 0)
	{
		return false;
	}
	index = value;
	return true;
}

bool ParseGateChallenge(const char *text, unsigned int length, unsigned short &keylen, unsigned int &index)
{
	unsigned int n = 0;
	while (n < length && text[n] >= '0' && text[n] <= '9')
	{
		++n;
	}
	// Old gateways can generate 19 digits after a signed timestamp conversion.
	if (n != 16 && n != 19)
	{
		return false;
	}
	if (n < length && (text[n] != ' ' || !ParseGateIndex(text + n + 1, length - n - 1, index)))
	{
		return false;
	}
	keylen = (unsigned short)n;
	return true;
}
// DES 线上正文 = 8 字节 ASCII 长度头 + 按 8 字节补零的密文。
unsigned int DesPacketSize(unsigned int length)
{
    return 8U + ((length + 7U) & ~7U);
}

// compress=0 关闭；1 按最终密文长度决定；2 强制尝试（用于兼容和测量）。
// 工作区为当前线程私有，不清零未使用部分，也不改变导出类的大小。
bool EncodeDesPacket(CGATE_COMMSTRU &data, int mode, const char *key,
                     unsigned char compressedFlag, unsigned char encryptedFlag)
{
    const unsigned int length = data.head.nLen;
    const unsigned int capacity = sizeof(data.buffer);
    if (length > capacity)
        return false;
    const unsigned int plainWire = DesPacketSize(length);
    if (mode != 0 && (mode == 2 || length >= 128U))
    {
        static thread_local unsigned char packed[CLIENTDATASIZE + CLIENTDATASIZE / 16 + 83];
        unsigned int packedLength = sizeof(packed) - 16;
        if (!CBF_Tools::Compress(packed, packedLength, (unsigned char *)data.buffer, length))
            return false;
        const unsigned int packedWire = DesPacketSize(packedLength);
        const unsigned int minimumSaving = plainWire / 8U > 16U ? plainWire / 8U : 16U;
        const bool usePacked = mode == 2 || plainWire > capacity ||
            (packedWire < plainWire && plainWire - packedWire >= minimumSaving);
        if (usePacked)
        {
            if (packedWire >= capacity)
                return false; // 保留 EncryptString 附加 NUL 的空间。
            memcpy(data.buffer, packed, packedLength);
            CBF_Des des;
            int encodedLength = packedLength;
            if (des.EncryptString(data.buffer, encodedLength, key) <= 0)
                return false;
            data.head.nLen = encodedLength;
            data.head.stComm.cZip = compressedFlag;
            return true;
        }
    }
    if (plainWire >= capacity)
        return false;
    CBF_Des des;
    int encodedLength = length;
    if (des.EncryptString(data.buffer, encodedLength, key) <= 0)
        return false;
    data.head.nLen = encodedLength;
    data.head.stComm.cZip = encryptedFlag;
    return true;
}

}

CApiSocket::CApiSocket()
{

	bzero(m_sRcvBuffer, sizeof(m_sRcvBuffer)); //接收数据缓冲
	bzero(m_sSendBuffer, sizeof(m_sSendBuffer));
	m_nRcvBufferLen = 0; //接收数据缓冲大小

	m_pLog = NULL;

	bzero(m_sSessionKey, sizeof(m_sSessionKey));
	bzero(&m_head, sizeof(CGATE_HEAD));

	bzero(m_sGatePubSignKey, sizeof(m_sGatePubSignKey));
	bzero(m_sGatePubRsaKey, sizeof(m_sGatePubRsaKey));
	m_nGatePubSignKeyLen = 0;
	m_nGatePubRsaKeyLen = 0;
	m_nIndex = 0;

	m_nSocketStatus = 0;
}

CApiSocket::~CApiSocket()
{
	m_pLog = NULL;
	m_pRes = NULL;

	m_nSocketStatus = 0;
}

int CApiSocket::Send2Gate(PCGATE_COMMSTRU data)
{
	if (data == NULL || data->head.nLen > sizeof(data->buffer))
	{
		return -2;
	}
	int nRet;
	S_CGATEAPI_SMSG smsg;
    // 只复制报文头和有效正文，不为 500 字节报文清理、复制整块 64 KiB。
    smsg.offset = 0;
    memcpy(&smsg.message.head, &data->head, CGATEHEADLEN);
    if (data->head.nLen != 0)
        memcpy(smsg.message.buffer, data->buffer, data->head.nLen);
    // 同一连接的编码与发送保持调用次序；接收解码不持有这把发送锁。
    CBF_PMutex sendGuard(&m_mutex);

	// 	if (m_pRes->IsControlBytes())
	// 	{
	// 		m_pLog->LogMp(LOG_ERROR_GENERAL,__FILE__,__LINE__,"流量控制 每秒字节数");
	// //		m_pSendQueue.PutSendMsg(smsg);
	// 		return 0;
	// 	}
	// 	if (m_pRes->IsControlTx())
	// 	{
	// 		m_pLog->LogMp(LOG_ERROR_GENERAL,__FILE__,__LINE__,"流量控制 每秒交易数");
	// //		m_pSendQueue.PutSendMsg(smsg);
	// 		return 0;
	// 	}
	if (data->head.stComm.cMsgType == MSG_GATEPING)
	{
		m_pLog->LogMp(
		    LOG_DEBUG + 2,
		    __FILE__,
		    __LINE__,
		    "开始发送数据 index[%d] 标识[%d] cMsgType[%s] cCmd[%s] cRaFlag[%d] cNextFlag[%d] Node[%d %d] svr[%d %d] 交易码[%d] next[%d %d]",
		    m_nIndex,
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
		    data->head.stNext.n_nNextOffset);
	}
	else
	{
		m_pLog->LogMp(
		    LOG_DEBUG,
		    __FILE__,
		    __LINE__,
		    "开始请求数据 index[%d] 标识[%d] cMsgType[%s] cCmd[%s] cRaFlag[%d] cNextFlag[%d] Node[%d %d] svr[%d %d] 交易码[%d] next[%d %d]",
		    m_nIndex,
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
		    data->head.stNext.n_nNextOffset);
	}
	smsg.message.head.stComm.cZip = 0;
	//针对不同的消息进行加密压缩
	switch (smsg.message.head.stComm.cMsgType)
	{
	case MSG_GATEPING: //数据不用加密压缩
		break;
	case MSG_GATEPKISTEP1: //数据不用加密压缩
		break;
	case MSG_GATEPKISTEP2: //压缩+固定密钥3DES
        if (!ZipBuf(&smsg.message, 14))
            return -2;
		break;
	case MSG_GATEPKISTEP3: //压缩+API公钥加密
		break;
	case MSG_GATESMS:
	case MSG_GATELOGIN: //压缩+会话密钥DES
	case MSG_GATEREQ:
        if (!ZipBuf(&smsg.message, 4))
            return -2;
		break;
	default:
		break;
	}
	smsg.offset = 0;
	smsg.serial = smsg.message.head.stDest.nSerial;
	smsg.totallen = smsg.message.head.nLen + CGATEHEADLEN;
	smsg.sendlen = 0;
	//字节序转换
	Endian2CommCrc(smsg.message.head);
	//发送数据
	if (m_pSocketTcp.GetSocket() == INVALID_SOCKET)
	{
		m_pLog->LogMp(
		    LOG_WARNNING,
		    __FILE__,
		    __LINE__,
		    "发送数据时连接已被关闭 index[%d] 标识[%d] cMsgType[%s] cCmd[%s] cRaFlag[%d] cNextFlag[%d] Node[%d %d] svr[%d %d] 交易码[%d] next[%d %d]",
		    m_nIndex,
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
		    data->head.stNext.n_nNextOffset);
		return -1;
	}
	// 保留原有的 1 秒发送等待预算；部分发送必须按偏移继续，不能从头重发。
	const unsigned int timeout = 1000;
	const unsigned int btime = (unsigned int)CBF_Date_Time::GetTickCount();
	while (smsg.sendlen < smsg.totallen)
	{
		nRet = m_pSocketTcp.Send(((const char *)&smsg.message) + smsg.sendlen,
		                        smsg.totallen - smsg.sendlen);
		if (nRet < 0)
		{
			m_pLog->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__,
			              "发送数据失败 index[%d] 标识[%d] 已发送[%d/%d] 错误[%d %s]",
			              m_nIndex, smsg.serial, smsg.sendlen, smsg.totallen,
			              m_pSocketTcp.GetErrorNo(), m_pSocketTcp.GetErrorMsg().c_str());
			OnClose(__FILE__, __LINE__, "发送数据失败，关闭连接", LOG_ERROR_GENERAL);
			return -2;
		}
		if (nRet > 0)
		{
			smsg.offset += nRet;
			smsg.sendlen += nRet;
			m_nSendTime = time(NULL);
			if (smsg.sendlen == smsg.totallen)
			{
				break;
			}
		}

		// Send 返回 0 表示暂时不可写或被中断，等待剩余时间后再试。
		const unsigned int elapsed = (unsigned int)CBF_Date_Time::GetTickCount() - btime;
		if (elapsed < timeout)
		{
			nRet = m_pSocketTcp.CheckWriteEvent(timeout - elapsed);
			if (nRet < 0)
			{
				m_pLog->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__,
				              "检查写事件失败 index[%d] 标识[%d] 错误[%d %s]",
				              m_nIndex, smsg.serial, m_pSocketTcp.GetErrorNo(),
				              m_pSocketTcp.GetErrorMsg().c_str());
				OnClose(__FILE__, __LINE__, "检查写事件失败，关闭连接", LOG_ERROR_GENERAL);
				return -2;
			}
			if (nRet > 0 &&
			    (unsigned int)CBF_Date_Time::GetTickCount() - btime < timeout)
			{
				continue;
			}
		}

		// 当前帧未持久化到发送队列，超时后关闭，防止后续帧接到残缺帧后面。
		m_pLog->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__,
		              "1秒内未发送完整数据 index[%d] 标识[%d] 已发送[%d/%d]，关闭连接",
		              m_nIndex, smsg.serial, smsg.sendlen, smsg.totallen);
		OnClose(__FILE__, __LINE__, "1秒内未发送完整数据，关闭连接", LOG_ERROR_GENERAL);
		return 1;
	}

	m_pRes->g_pApiFlowInfo.ReportStat(smsg.totallen);
	m_pLog->LogMp(smsg.serial != 0 ? LOG_DEBUG : LOG_DEBUG + 2,
	              __FILE__, __LINE__, "发送数据 index[%d] 标识[%d]成功 长度[%d]",
	              m_nIndex, smsg.serial, smsg.totallen);
	return 2;
}
//
// int CApiSocket::OnSend()
// {
// 	if (!m_pSendQueue.NeedSend())
// 	{
// 		return 0;
// 	}
// 	if (m_pRes->IsControlBytes())
// 	{
// 		m_pLog->LogMp(LOG_ERROR_GENERAL,__FILE__,__LINE__,"流量控制 每秒字节数");
// 		return 0;
// 	}
// 	if (m_pRes->IsControlTx())
// 	{
// 		m_pLog->LogMp(LOG_ERROR_GENERAL,__FILE__,__LINE__,"流量控制 每秒交易数");
// 		return 0;
// 	}
// 	CGATE_SQUEUE::iterator prq,prn;
// 	unsigned int atimeout;
// 	int nRet;
//
// 	for (prn=m_pSendQueue.m_qSendData.datas.begin(); prn!=m_pSendQueue.m_qSendData.datas.end() ;)
// 	{
// 		prq = prn;
// 		prn++;
// 		if (prq->sendlen  ==  prq->totallen ) //全新数据，要判断超时
// 		{
// 			if (time(NULL) - prq->rtime> m_pRes->g_nTimeOutSend)
// 			{
// 				m_pLog->LogMp(LOG_ERROR,__FILE__,__LINE__,"请求在队列超时 %d 秒",m_pRes->g_nTimeOutSend);
// 				m_pLog->LogBin(LOG_ERROR,__FILE__,__LINE__,"请求在队列超时",prq->message.buffer,prq->totallen);
// 				m_pSendQueue.DeleteSend(prq);
// 				continue;
// 			}
// 			if (prq->sendnum > m_pRes->g_nDataSendNum)
// 			{
// 				m_pLog->LogMp(LOG_ERROR,__FILE__,__LINE__,"请求发送次数超限 %d",m_pRes->g_nDataSendNum);
// 				m_pLog->LogBin(LOG_ERROR,__FILE__,__LINE__,"请求发送次数超限",prq->message.buffer,prq->totallen);
// 				m_pSendQueue.DeleteSend(prq);
// 				continue;
// 			}
// 		}
// 		Send(prq);
// 	}
//
// }

void CApiSocket::OnClose(const char *filename, int fileline, const char *msg, int loglevel)
{
    CBF_PMutex sendGuard(&m_mutex);
    CBF_PMutex sessionGuard(&m_mutexCompress);
	if (m_pSocketTcp.GetSocket() == INVALID_SOCKET)
	{
		return;
	}
	m_pSocketTcp.Close();
	m_pLog->LogMp(loglevel, filename, fileline, "关闭连接 %s", msg);
	bzero(m_sRcvBuffer, sizeof(m_sRcvBuffer)); //接收数据缓冲
	bzero(m_sSendBuffer, sizeof(m_sSendBuffer));
	m_nRcvBufferLen = 0; //接收数据缓冲大小
	bzero(m_sSessionKey, sizeof(m_sSessionKey));
	bzero(&m_head, sizeof(CGATE_HEAD));

	bzero(m_sGatePubSignKey, sizeof(m_sGatePubSignKey));
	bzero(m_sGatePubRsaKey, sizeof(m_sGatePubRsaKey));
	m_nGatePubSignKeyLen = 0;
	m_nGatePubRsaKeyLen = 0;
	m_nIndex = 0;

	m_nSocketStatus = 0; //未连接
	m_pAnsQueue.Clear();
	m_pReqQueue.Clear();
}

void CApiSocket::SetPara(CGlobalResource *res)
{
	m_pRes = res;
	m_pLog = &(res->g_pLog);
	m_pGateLog = &(m_pRes->g_pCgateLog);
	if (m_pRes->g_nUseCert == 1)
	{
		m_pRes->g_pCertClass->GetPubicKey(
		    m_sLocalPubSignKey, m_nLocalPubSignKeyLen, m_sLocalPubRsaKey, m_nLocalPubRsaKeyLen);
	}
}

bool CApiSocket::UnzipBuf(CGATE_COMMSTRU &data)
{
    const unsigned int wireLength = data.head.nLen;
    if (wireLength > sizeof(data.buffer))
        return false;
    const unsigned char flag = (unsigned char)data.head.stComm.cZip;
    if (flag == 0)
        return true;
    if (wireLength == 0)
        return false;
    if (flag == FLAG_ZIPCERTKEY || flag == FLAG_CERTKEY)
        return UnzipCertificate(data);
    const bool compressed = flag == FLAG_ZIP || flag == FLAG_ZIPSESSIONKEY || flag == FLAG_ZIPFIXEDKEY;
    const bool session = flag == FLAG_ZIPSESSIONKEY || flag == FLAG_SESSIONKEY;
    const bool encrypted = session || flag == FLAG_ZIPFIXEDKEY || flag == FLAG_FIXEDKEY;
    if (!compressed && !encrypted)
        return false;
    char key[49] = { 0 };
    unsigned int index = 0;
    if (session)
    {
        CBF_PMutex guard(&m_mutexCompress);
        memcpy(key, m_sSessionKey, sizeof(key));
        index = m_nIndex;
    }
    else if (encrypted)
        memcpy(key, DESENCRYPTKEY3, 8);
    // 接收与发送使用各自调用栈上的 DES；LZO 工作区本来就是线程私有。
    CBF_Des des;
    int plainLength = wireLength;
    if (compressed)
    {
        static thread_local char packed[CLIENTDATASIZE + 1];
        memcpy(packed, data.buffer, wireLength);
        if (encrypted && (des.UncryptString(packed, plainLength, key) <= 0 ||
            plainLength <= 0 || (unsigned int)plainLength > wireLength - 8U))
            return false;
        unsigned int outputLength = sizeof(data.buffer);
        if (!CBF_Tools::Uncompress((unsigned char *)data.buffer, outputLength,
                                  (unsigned char *)packed, plainLength))
            return false;
        data.head.nLen = outputLength;
    }
    else
    {
        if (des.UncryptString(data.buffer, plainLength, key) <= 0 || plainLength <= 0 ||
            (unsigned int)plainLength > wireLength - 8U)
            return false;
        data.head.nLen = plainLength;
    }
    if (session)
    {
        CBF_PMutex guard(&m_mutexCompress);
        // 解码期间发生关闭/重连时，不把旧会话的数据交给新的会话。
        if (index != m_nIndex || memcmp(key, m_sSessionKey, sizeof(key)) != 0)
            return false;
    }
    data.head.stComm.cZip = 0;
    return true;
}

bool CApiSocket::UnzipCertificate(CGATE_COMMSTRU &data)
{
	if (data.head.nLen > sizeof(data.buffer))
	{
		return false;
	}
	if (data.head.stComm.cZip == 0)
	{
		return true;
	}
	if (data.head.nLen == 0)
	{
		return false;
	}
	CBF_PMutex pp(&m_mutexCompress);
	char zipDataBuf[CLIENTDATASIZE + 1];
	memcpy(zipDataBuf, data.buffer, data.head.nLen);
	int plainlen = data.head.nLen;
	bool compressed = false;
	const char *key = NULL;
	switch (data.head.stComm.cZip)
	{
	case FLAG_ZIP:
		compressed = true;
		break;
	case FLAG_ZIPSESSIONKEY:
		compressed = true;
		key = m_sSessionKey;
		break;
	case FLAG_SESSIONKEY:
		key = m_sSessionKey;
		break;
	case FLAG_ZIPFIXEDKEY:
		compressed = true;
		key = DESENCRYPTKEY3;
		break;
	case FLAG_FIXEDKEY:
		key = DESENCRYPTKEY3;
		break;
	case FLAG_ZIPCERTKEY:
	case FLAG_CERTKEY:
		{
			if (m_pRes->g_nUseCert != 1 || m_pRes->g_pCertClass == NULL)
			{
				return false;
			}
			unsigned short rsalen = data.head.nLen;
			if (!m_pRes->g_pCertClass->UnEncrypt(zipDataBuf, rsalen) || rsalen > data.head.nLen)
			{
				return false;
			}
			plainlen = rsalen;
			compressed = data.head.stComm.cZip == FLAG_ZIPCERTKEY;
		}
		break;
	default:
		return false;
	}
	if (key != NULL && (m_pDes.UncryptString(zipDataBuf, plainlen, key) <= 0 ||
	                   plainlen <= 0 || (unsigned int)plainlen > (unsigned int)data.head.nLen - 8))
	{
		return false;
	}
	if (compressed)
	{
		unsigned int ziplen = sizeof(data.buffer);
		if (!Uncompress((unsigned char *)data.buffer, ziplen, (unsigned char *)zipDataBuf, plainlen))
		{
			m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "Uncompress failed, index[%d]", m_nIndex);
			return false;
		}
		data.head.nLen = ziplen;
	}
	else
	{
		memcpy(data.buffer, zipDataBuf, plainlen);
		data.head.nLen = plainlen;
	}
	data.head.stComm.cZip = 0;
	return true;
}
bool CApiSocket::ZipBuf(PCGATE_COMMSTRU data, int nZipFlag)
{
    if (data == NULL || data->head.nLen > sizeof(data->buffer))
        return false;
    if (data->head.stComm.cZip != 0 || data->head.nLen == 0)
        return true;
    if (nZipFlag == FLAG_ZIPSESSIONKEY || nZipFlag == FLAG_ZIPFIXEDKEY)
    {
        char key[49] = { 0 };
        {
            CBF_PMutex guard(&m_mutexCompress);
            if (nZipFlag == FLAG_ZIPSESSIONKEY)
                memcpy(key, m_sSessionKey, sizeof(key));
            else
                memcpy(key, DESENCRYPTKEY3, 8);
        }
        m_pGateLog->LogCgate(LOG_DEBUG + 1, data, m_nIndex, key);
        const bool result = EncodeDesPacket(*data, m_pRes->g_nZipFlag, key,
            nZipFlag == FLAG_ZIPSESSIONKEY ? FLAG_ZIPSESSIONKEY : FLAG_ZIPFIXEDKEY,
            nZipFlag == FLAG_ZIPSESSIONKEY ? FLAG_SESSIONKEY : FLAG_FIXEDKEY);
        if (result)
            m_pGateLog->LogCgate(LOG_DEBUG, data, m_nIndex, key);
        return result;
    }

    CBF_PMutex pp(&m_mutexCompress);
	//0明文 1des加密密钥长度16 2压缩 3DES加密 4DES加密并压缩
	if (data->head.stComm.cZip != 0)
	{
		return true;
	}
	if (data->head.nLen == 0)
	{
		return true;
	}
	char zipDataBuf[CLIENTDATASIZE];
	bzero(zipDataBuf, sizeof(zipDataBuf));
	unsigned int ziplen = CLIENTDATASIZE;
	int deslen;
	unsigned short rsalen;
	m_pGateLog->LogCgate(LOG_DEBUG + 1, data, m_nIndex, m_sSessionKey);
	switch (nZipFlag)
	{
	case FLAG_ZIPCERTKEY:
		if (m_pRes->g_nZipFlag != 0)
		{
			memcpy(zipDataBuf, data->buffer, data->head.nLen);
			ziplen = CLIENTDATASIZE;
			if (!Compress((unsigned char *)data->buffer, ziplen, (unsigned char *)(zipDataBuf), data->head.nLen))
			{
				m_pLog->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__, "数据压缩失败");
				return false;
			}
			data->head.nLen = ziplen;
			data->head.stComm.cZip = FLAG_ZIP;
			m_pGateLog->LogCgate(LOG_DEBUG, data, m_nIndex, m_sSessionKey);
			if (m_pRes->g_nUseCert == 1)
			{
				rsalen = data->head.nLen;
				if (!m_pRes->g_pCertClass->Encrypt(m_sLocalPubRsaKey, m_nLocalPubRsaKeyLen, data->buffer, rsalen))
				{
					m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "加密出错");
					return false;
				}
				data->buffer[rsalen] = 0;
				data->head.nLen = rsalen;
				data->head.stComm.cZip = FLAG_ZIPCERTKEY;
			}
		}
		else
		{
			if (m_pRes->g_nUseCert == 1)
			{
				rsalen = data->head.nLen;
				if (!m_pRes->g_pCertClass->Encrypt(m_sLocalPubRsaKey, m_nLocalPubRsaKeyLen, data->buffer, rsalen))
				{
					m_pLog->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "加密出错");
					return false;
				}
				data->buffer[rsalen] = 0;
				data->head.nLen = rsalen;
				data->head.stComm.cZip = FLAG_CERTKEY;
			}
		}

		break;
	default:
		return true;
	}
	m_pGateLog->LogCgate(LOG_DEBUG, data, m_nIndex, m_sSessionKey);
	return true;
}

std::string CApiSocket::GetMsgType(int type)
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
std::string CApiSocket::GetDrebCmdType(int cmdtype)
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

void CApiSocket::Endian2CommCrc(CGATE_HEAD &head)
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
		//	m_pLog->LogMp(LOG_DEBUG,__FILE__,__LINE__,"CRC值[%d]",head.stComm.nCrc );
		m_pEndian.Endian2Comm((unsigned char *)&(head.stComm.nCrc), sizeof(head.stComm.nCrc));
	}
}
bool CApiSocket::Endian2HostCrc(CGATE_HEAD &head)
{
	m_pEndian.Endian2LocalHost((unsigned char *)&(head.stComm.nCrc), sizeof(head.stComm.nCrc));
	if (m_pRes->g_nCrcFlag == 1)
	{
		unsigned short crc1 = head.stComm.nCrc;
		//	m_pLog->LogMp(LOG_DEBUG,__FILE__,__LINE__,"CRC值[%d]",head.stComm.nCrc );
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

int CApiSocket::OnRcv()
{
	if (m_nRcvBufferLen < 0 || m_nRcvBufferLen >= DREBBUFSIZE)
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__,
		              "接收缓冲区已满或长度无效 index[%d] 长度[%d]", m_nIndex, m_nRcvBufferLen);
		return -1;
	}

	const int ret = m_pSocketTcp.Receive(m_sRcvBuffer + m_nRcvBufferLen,
	                                       DREBBUFSIZE - m_nRcvBufferLen);
	if (ret > 0)
	{
		m_nRcvTime = time(NULL);
		m_nPingTime = m_nRcvTime;
		m_nRcvBufferLen += ret;
	}
	else if (ret < 0 )
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__,
		              "接收数据失败 index[%d] 错误[%d %s]", m_nIndex,
		              m_pSocketTcp.GetErrorNo(), m_pSocketTcp.GetErrorMsg().c_str());
		OnClose(__FILE__, __LINE__, "对端已关闭", LOG_ERROR);
	}
	// 0：暂时无数据；-1：接收失败；-2：EOF。由调用方决定是否关闭。
	return ret;
}

int CApiSocket::ReceiveGateMessage(CGATE_COMMSTRU &data, unsigned int tms)
{
	const unsigned int btime = (unsigned int)CBF_Date_Time::GetTickCount();
	for (;;)
	{
		// 先处理已有缓冲，避免完整报文已经收到却继续等待新的读事件。
		int ret = GetRecvData(&data);
		if (ret != 0)
		{
			return ret;
		}
		const unsigned int elapsed = (unsigned int)CBF_Date_Time::GetTickCount() - btime;
		if (tms > 0 && elapsed >= tms)
		{
			return 0;
		}
		const unsigned int remain = (tms == 0) ? 0 : tms - elapsed;
		ret = m_pSocketTcp.CheckReadEvent(remain);
		if (ret <= 0)
		{
			return ret;
		}
		ret = OnRcv();
		if (ret < 0)
		{
			return ret;
		}
		if (ret == 0 && tms == 0)
		{
			return 0;
		}
		// 暂时无数据或报文未收全，下一轮仍使用同一总超时预算。
	}
}

int CApiSocket::GetRecvData(CGATE_COMMSTRU *msg)
{
	//收到的数据大于包头
	if (m_nRcvBufferLen >= CGATEHEADLEN)
	{
		//进行字节序处理并校验CRC
		memcpy(&m_head, m_sRcvBuffer, CGATEHEADLEN);
		if (!Endian2HostCrc(m_head))
		{
			OnClose(__FILE__, __LINE__, "CRC错误", LOG_ERROR);
			return -1;
		}
		if (m_head.nLen > sizeof(msg->buffer))
		{
			OnClose(__FILE__, __LINE__, "Invalid gateway payload length", LOG_ERROR);
			return -1;
		}
		if (m_nRcvBufferLen < m_head.nLen + CGATEHEADLEN)
		{
			//说明数据没有接收完整
			//			m_pLog->LogMp(LOG_PROMPT,__FILE__,__LINE__,"数据未接收完整 index[%d] 标识[%d] 数据长度[%d] nLen[%d]  msgtype[%d] raflag[%d]",\
//				m_nIndex,msg->head.stDest.nSerial,m_nRcvBufferLen,m_head.nLen ,m_head.stComm.cMsgType,m_head.stComm.cRaflag);
			return 0;
		}
		memcpy(&(msg->head), &m_head, CGATEHEADLEN);
		if (m_head.nLen > 0)
		{
			memcpy(&(msg->buffer), m_sRcvBuffer + CGATEHEADLEN, m_head.nLen);
		}

		//记入接收日志
		if (msg->head.stComm.cMsgType != MSG_GATEPING)
		{
			if (msg->head.stComm.cMsgType == MSG_PUSH)
			{
				m_pLog->LogMp(
				    LOG_DEBUG + 1,
				    __FILE__,
				    __LINE__,
				    "接收到的数据 推送数据 index[%d] cMsgType[%s] cCmd[%s] cRaFlag[%d] cNextFlag[%d] Node[%d %d] svr[%d %d] 交易码[%d] next[%d %d] cZip[%d] nLen[%d]",
				    m_nIndex,
				    GetMsgType(msg->head.stComm.cMsgType).c_str(),
				    GetDrebCmdType(msg->head.stComm.cCmd).c_str(),
				    msg->head.stComm.cRaflag,
				    msg->head.stComm.cNextFlag,
				    msg->head.stDest.nNodeId,
				    msg->head.stDest.cNodePrivateId,
				    msg->head.stDest.nSvrMainId,
				    msg->head.stDest.cSvrPrivateId,
				    msg->head.stDest.nServiceNo,
				    msg->head.stNext.n_nNextNo,
				    msg->head.stNext.n_nNextOffset,
				    msg->head.stComm.cZip,
				    msg->head.nLen);
			}
			else
			{
				m_pLog->LogMp(
				    LOG_DEBUG,
				    __FILE__,
				    __LINE__,
				    "接收到的数据 index[%d] 标识[%d] cMsgType[%s] cCmd[%s] cRaFlag[%d] cNextFlag[%d] Node[%d %d] svr[%d %d] 交易码[%d] next[%d %d] cZip[%d] nLen[%d]",
				    m_nIndex,
				    msg->head.stDest.nSerial,
				    GetMsgType(msg->head.stComm.cMsgType).c_str(),
				    GetDrebCmdType(msg->head.stComm.cCmd).c_str(),
				    msg->head.stComm.cRaflag,
				    msg->head.stComm.cNextFlag,
				    msg->head.stDest.nNodeId,
				    msg->head.stDest.cNodePrivateId,
				    msg->head.stDest.nSvrMainId,
				    msg->head.stDest.cSvrPrivateId,
				    msg->head.stDest.nServiceNo,
				    msg->head.stNext.n_nNextNo,
				    msg->head.stNext.n_nNextOffset,
				    msg->head.stComm.cZip,
				    msg->head.nLen);
			}
		}
		else
		{
			m_pLog->LogMp(
			    LOG_DEBUG + 2,
			    __FILE__,
			    __LINE__,
			    "接收到的数据 index[%d] 标识[%d] cMsgType[%s] cCmd[%s] cRaFlag[%d] cNextFlag[%d] Node[%d %d] svr[%d %d] 交易码[%d] next[%d %d] cZip[%d] nLen[%d]",
			    m_nIndex,
			    msg->head.stDest.nSerial,
			    GetMsgType(msg->head.stComm.cMsgType).c_str(),
			    GetDrebCmdType(msg->head.stComm.cCmd).c_str(),
			    msg->head.stComm.cRaflag,
			    msg->head.stComm.cNextFlag,
			    msg->head.stDest.nNodeId,
			    msg->head.stDest.cNodePrivateId,
			    msg->head.stDest.nSvrMainId,
			    msg->head.stDest.cSvrPrivateId,
			    msg->head.stDest.nServiceNo,
			    msg->head.stNext.n_nNextNo,
			    msg->head.stNext.n_nNextOffset,
			    msg->head.stComm.cZip,
			    msg->head.nLen);
		}

		//收多了，将原包重新给m_sRcvBuffer
	        const unsigned int consumed = CGATEHEADLEN + m_head.nLen;
        const unsigned int remaining = m_nRcvBufferLen - consumed;
        if (remaining != 0)
            memmove(m_sRcvBuffer, m_sRcvBuffer + consumed, remaining);
		m_nRcvBufferLen = m_nRcvBufferLen - CGATEHEADLEN - m_head.nLen;
		//解压缩数据
		if (!UnzipBuf(*msg))
		{
			m_pLog->LogMp(LOG_ERROR,
			              __FILE__,
			              __LINE__,
			              "数据解压缩解密失败 index[%d] 标识[%d]",
			              m_nIndex,
			              msg->head.stDest.nSerial);
			OnClose(__FILE__, __LINE__, "数据解压缩解密失败", LOG_ERROR);
			return -1;
			// 			msg->head.nRetCode = 18;
			// 			return m_head.nLen+CGATEHEADLEN;
		}
		m_pLog->LogMp(
		    LOG_DEBUG + 1, __FILE__, __LINE__, "数据 nLen[%d] cZip[%d]", msg->head.nLen, msg->head.stComm.cZip);
		m_pLog->LogBin(LOG_DEBUG + 1, __FILE__, __LINE__, "接收到的数据", msg->buffer, msg->head.nLen);
		return m_head.nLen + CGATEHEADLEN;
	}
	return 0;
}

bool CApiSocket::ConnectGate()
{
    CBF_PMutex sendGuard(&m_mutex);
    {
        CBF_PMutex sessionGuard(&m_mutexCompress);
        m_nIndex = 0;
    }
	bool bisConnected = false;
	for (unsigned int i = 0; i < m_pRes->g_lGateList.size(); i++)
	{
		m_pSocketTcp.Close();
		m_pSocketTcp.Create(AF_INET, false);
		if (m_pSocketTcp.ConnectServer(
		        m_pRes->g_lGateList[i].sIp.c_str(), m_pRes->g_lGateList[i].nPort, m_pRes->g_nConnGateTimeOut * 1000))
		{
			bisConnected = true;
			m_pSocketTcp.SetBlockFlag(false);
			m_pRes->g_pLog.LogMp(LOG_WARNNING,
			                     __FILE__,
			                     __LINE__,
			                     "连接网关[%s %d]成功 %d",
			                     m_pRes->g_lGateList[i].sIp.c_str(),
			                     m_pRes->g_lGateList[i].nPort,
			                     m_pRes->g_nConnGateTimeOut * 1000);
			break;
		}
		m_pRes->g_pLog.LogMp(LOG_WARNNING,
		                     __FILE__,
		                     __LINE__,
		                     "连接网关[%s %d]失败 %d",
		                     m_pRes->g_lGateList[i].sIp.c_str(),
		                     m_pRes->g_lGateList[i].nPort,
		                     m_pRes->g_nConnGateTimeOut * 1000);
	}
	if (!bisConnected)
	{
		OnClose(__FILE__, __LINE__, "连接所有的网关IP皆失败", LOG_ERROR);
		return false;
	}
	//PKI认证
	if (m_pRes->g_nUseCert == 1)
	{
		if (!Pki())
		{
			OnClose(__FILE__, __LINE__, "PKI安全认证失败", LOG_ERROR);
			return false;
		}
		m_pRes->g_pLog.LogMp(LOG_PROMPT, __FILE__, __LINE__, "PKI安全认证成功");
	}
	else
	{
		int nRet;
		CGATE_COMMSTRU data;
		bzero(&data, sizeof(CGATE_COMMSTRU));
		nRet = ReceiveGateMessage(data, (unsigned int)m_pRes->g_nConnGateTimeOut * 1000);
		if (nRet <= 0)
		{
			const char *reason = nRet == 0 ? "连接网关 等待完整响应超时" :
			                     nRet == -2 ? "连接网关 对方关闭连接" : "连接网关 接收响应失败";
			OnClose(__FILE__, __LINE__, reason, LOG_ERROR);
			return false;
		}
		if (data.head.stComm.cMsgType != MSG_GATEPKISTEP3 || data.head.nRetCode != 0 ||
		    data.head.nLen != sizeof(PKI_GATESTEP23))
		{
			OnClose(__FILE__, __LINE__, "连接网关 网关发来的数据非MSG_GATEPKISTEP3", LOG_ERROR);
			return false;
		}
		PPKI_GATESTEP23 s2 = (PPKI_GATESTEP23)data.buffer;
		m_pEndian.Endian2LocalHost((unsigned char *)&(s2->nSignBufferLen), sizeof(s2->nSignBufferLen));
		m_pEndian.Endian2LocalHost((unsigned char *)&(s2->nSignStrLen), sizeof(s2->nSignStrLen));
		m_pEndian.Endian2LocalHost((unsigned char *)&(s2->nRsaPubKeyLen), sizeof(s2->nRsaPubKeyLen));
		m_pEndian.Endian2LocalHost((unsigned char *)&(s2->nSignPubKeyLen), sizeof(s2->nSignPubKeyLen));
		unsigned short keylen = 0;
        unsigned int sessionIndex = 0;
		if (s2->nSignStrLen > sizeof(s2->sSignStr) ||
		    !ParseGateChallenge(s2->sSignStr, s2->nSignStrLen, keylen, sessionIndex) || sessionIndex == 0)
		{
			OnClose(__FILE__, __LINE__, "Invalid gateway session key or index", LOG_ERROR);
			return false;
		}
        {
            CBF_PMutex guard(&m_mutexCompress);
            bzero(m_sSessionKey, sizeof(m_sSessionKey));
            memcpy(m_sSessionKey, s2->sSignStr, keylen);
            m_nIndex = sessionIndex;
        }

		m_pRes->g_pLog.LogBin(LOG_PROMPT, __FILE__, __LINE__, "网关发来的连接序号", s2->sSignStr, sizeof(s2->sSignStr));
		if (m_nIndex < 1)
		{
			OnClose(__FILE__, __LINE__, "连接网关 网关发来的连接序号非法", LOG_ERROR);
			return false;
		}
		m_pRes->g_pLog.LogMp(LOG_PROMPT, __FILE__, __LINE__, "无证书验证通过 index[%d]", m_nIndex);
	}
	m_pRes->g_pLog.LogMp(LOG_PROMPT, __FILE__, __LINE__, "连接成功 index[%d]，可以发登录请求了", m_nIndex);
	m_nSocketStatus = 1;
	return true;
}

SOCKET_HANDLE CApiSocket::GetSocket()
{
	return m_pSocketTcp.GetSocket();
}

bool CApiSocket::Pki()
{
	if (m_pRes->g_pCertClass == NULL)
	{
		m_pRes->g_pLog.LogMp(LOG_ERROR, __FILE__, __LINE__, "证书动态库实例类为NULL");
		return false;
	}
	int nRet;
	CGATE_COMMSTRU data;
	bzero(&data, sizeof(CGATE_COMMSTRU));
	nRet = ReceiveGateMessage(data, (unsigned int)m_pRes->g_nConnGateTimeOut * 1000);
	if (nRet <= 0)
	{
		const char *reason = nRet == 0 ? "安全认证 等待完整响应超时" :
		                     nRet == -2 ? "安全认证 对方关闭连接" : "安全认证 接收响应失败";
		OnClose(__FILE__, __LINE__, reason, LOG_ERROR);
		return false;
	}

	if (data.head.stComm.cMsgType != MSG_GATEPKISTEP1 || data.head.nRetCode != 0)
	{
		OnClose(__FILE__, __LINE__, "安全认证 网关发来的数据非MSG_GATEPKISTEP1", LOG_ERROR);
		return false;
	}
	//得到网关返回的字符串，要对此字符串进行签名并将公钥发给网关
	//签名
	char signstr[4048];
	unsigned short signstrlen = 0;
    unsigned int sessionIndex = 0;
	// A legacy STEP1 can contain just the challenge; STEP3 supplies the index.
	if (!ParseGateChallenge(data.buffer, data.head.nLen, signstrlen, sessionIndex))
	{
		OnClose(__FILE__, __LINE__, "Invalid gateway PKI challenge", LOG_ERROR);
		return false;
	}
	bzero(signstr, sizeof(signstr));
	memcpy(signstr, data.buffer, signstrlen);

	//清空数据，准备返回给网关签名及公钥
	bzero(&data, sizeof(CGATE_COMMSTRU));
	data.head.nRetCode = 0;
	data.head.stComm.cMsgType = MSG_GATEPKISTEP2;

	PPKI_GATESTEP23 pkidata = (PPKI_GATESTEP23)data.buffer;
	pkidata->nSignBufferLen = sizeof(pkidata->sSignBuffer);

	unsigned short clen;
	clen = pkidata->nSignBufferLen;
	//对网关发来的字符串进行签名
	if (!m_pRes->g_pCertClass->Sign(signstr, signstrlen, pkidata->sSignBuffer, clen))
	{
		OnClose(__FILE__, __LINE__, "安全认证 对数据签名失败", LOG_ERROR);
		m_pLog->LogBin(LOG_ERROR, __FILE__, __LINE__, "要签名的数据", signstr, signstrlen);
		return false;
	}
	pkidata->nSignBufferLen = clen;
	//生成给服务端的签名字符串 16位长度
	pkidata->nSignStrLen = sizeof(pkidata->sSignStr);
	memcpy(pkidata->sSignStr, GenSignString().c_str(), 16);
	pkidata->nSignStrLen = 16;

	//保存发给网关的字符串，以签名验证
	bzero(signstr, sizeof(signstr));
	memcpy(signstr, pkidata->sSignStr, 16);
	signstrlen = 16;

	//取公钥
	pkidata->nSignPubKeyLen = sizeof(pkidata->sSignPubKey); //签名公钥
	pkidata->nRsaPubKeyLen = sizeof(pkidata->sRsaPubKey); //加密公钥
	unsigned short dlen = pkidata->nSignPubKeyLen;
	clen = pkidata->nRsaPubKeyLen;
	if (!m_pRes->g_pCertClass->GetPubicKey(pkidata->sSignPubKey, dlen, pkidata->sRsaPubKey, clen))
	{
		OnClose(__FILE__, __LINE__, "安全认证 取本地公钥失败", LOG_ERROR);
		return false;
	}
	pkidata->nSignPubKeyLen = dlen;
	pkidata->nRsaPubKeyLen = clen;
	m_pRes->g_pLog.LogMp(
	    LOG_DEBUG, __FILE__, __LINE__, "客户端公钥长度 %d %d ", pkidata->nSignPubKeyLen, pkidata->nRsaPubKeyLen);
	m_pRes->g_pLog.LogBin(
	    LOG_DEBUG + 1, __FILE__, __LINE__, "客户端公钥", pkidata->sSignPubKey, pkidata->nSignPubKeyLen);
	m_pRes->g_pLog.LogBin(LOG_DEBUG + 1, __FILE__, __LINE__, "签名字符串", signstr, strlen(signstr));
	m_pRes->g_pLog.LogBin(
	    LOG_DEBUG + 1, __FILE__, __LINE__, "客户端签名", pkidata->sSignBuffer, pkidata->nSignBufferLen);

	m_pEndian.Endian2Comm((unsigned char *)&(pkidata->nSignBufferLen), sizeof(pkidata->nSignBufferLen)); //签名
	m_pEndian.Endian2Comm((unsigned char *)&(pkidata->nSignStrLen), sizeof(pkidata->nSignStrLen)); //要签名的字符串
	m_pEndian.Endian2Comm((unsigned char *)&(pkidata->nRsaPubKeyLen), sizeof(pkidata->nRsaPubKeyLen)); //加密公钥
	m_pEndian.Endian2Comm((unsigned char *)&(pkidata->nSignPubKeyLen), sizeof(pkidata->nSignPubKeyLen)); //签名公钥

	data.head.nLen = sizeof(PKI_GATESTEP23);
	m_pRes->g_pLog.LogMp(
	    LOG_DEBUG, __FILE__, __LINE__, "发送给网关签名及本地证书公钥 MSG_GATEPKISTEP2  nLen:%d", data.head.nLen);
	nRet = Send2Gate(&data);
	if (nRet != 2)
	{
		OnClose(__FILE__, __LINE__, "安全认证 发送签名，本地公钥失败", LOG_ERROR);
		return false;
	}
	m_pRes->g_pLog.LogMp(LOG_PROMPT, __FILE__, __LINE__, "准备接收网关的应答 MSG_GATEPKISTEP3");

	bzero(&data, sizeof(CGATE_COMMSTRU));
	nRet = ReceiveGateMessage(data, (unsigned int)m_pRes->g_nConnGateTimeOut * 1000);
	if (nRet <= 0)
	{
		const char *reason = nRet == 0 ? "安全认证 等待完整响应超时" :
		                     nRet == -2 ? "安全认证 对方关闭连接" : "安全认证 接收响应失败";
		OnClose(__FILE__, __LINE__, reason, LOG_ERROR);
		return false;
	}

	m_pRes->g_pLog.LogMp(LOG_PROMPT,
	                     __FILE__,
	                     __LINE__,
	                     "安全认证 接收到的数据长度:%d msgtype:%d nlen:%d retcode:%d",
	                     nRet,
	                     data.head.stComm.cMsgType,
	                     data.head.nLen,
	                     data.head.nRetCode);

	if (data.head.nRetCode != 0)
	{
		m_pRes->g_pLog.LogMp(LOG_ERROR, __FILE__, __LINE__, "PKI认证失败，网关返回 %d ", data.head.nRetCode);
		OnClose(__FILE__, __LINE__, "安全认证 后台返回PKI认证失败", LOG_ERROR);
		return false;
	}

	if (data.head.stComm.cMsgType != MSG_GATEPKISTEP3)
	{
		OnClose(__FILE__, __LINE__, "安全认证 网关发来的数据非MSG_GATEPKISTEP3", LOG_ERROR);
		return false;
	}
	if (data.head.nLen != sizeof(PKI_GATESTEP23))
	{
		OnClose(__FILE__, __LINE__, "安全认证 网关发来的数据非MSG_GATEPKISTEP3", LOG_ERROR);
		return false;
	}
	//保存网关公钥及会话密钥
	pkidata = (PPKI_GATESTEP23)data.buffer;
	m_pEndian.Endian2LocalHost((unsigned char *)&(pkidata->nSignBufferLen), sizeof(pkidata->nSignBufferLen));
	m_pEndian.Endian2LocalHost((unsigned char *)&(pkidata->nSignStrLen), sizeof(pkidata->nSignStrLen));
	m_pEndian.Endian2LocalHost((unsigned char *)&(pkidata->nRsaPubKeyLen), sizeof(pkidata->nRsaPubKeyLen));
	m_pEndian.Endian2LocalHost((unsigned char *)&(pkidata->nSignPubKeyLen), sizeof(pkidata->nSignPubKeyLen));

	bzero(m_sGatePubRsaKey, sizeof(m_sGatePubRsaKey));
	bzero(m_sGatePubSignKey, sizeof(m_sGatePubSignKey));
	// 复制前按目标数组容量校验，不以 PKI 结构体总长度代替其中各字段的边界。
	if (pkidata->nRsaPubKeyLen >= sizeof(m_sGatePubRsaKey) ||
	    pkidata->nRsaPubKeyLen > sizeof(pkidata->sRsaPubKey) ||
	    pkidata->nSignPubKeyLen == 0 || pkidata->nSignPubKeyLen >= sizeof(m_sGatePubSignKey) ||
	    pkidata->nSignPubKeyLen > sizeof(pkidata->sSignPubKey) ||
	    pkidata->nSignBufferLen == 0 || pkidata->nSignBufferLen > sizeof(pkidata->sSignBuffer) ||
	    (pkidata->nSignStrLen != 16 && pkidata->nSignStrLen != 19))
	{
		OnClose(__FILE__, __LINE__, "安全认证 key长度不符", LOG_ERROR);
		return false;
	}
	memcpy(m_sGatePubRsaKey, pkidata->sRsaPubKey, pkidata->nRsaPubKeyLen);
	m_nGatePubRsaKeyLen = pkidata->nRsaPubKeyLen;
	memcpy(m_sGatePubSignKey, pkidata->sSignPubKey, pkidata->nSignPubKeyLen);
	m_nGatePubSignKeyLen = pkidata->nSignPubKeyLen;

	// 	//签名字符串保存的是会话密钥，使用本地公钥加密
	// 	if (!m_pRes->g_pCertClass->UnEncrypt(pkidata->sSignStr,pkidata->nSignStrLen))
	// 	{
	// 		m_pSocketTcp.Close();
	// 		m_pRes->g_pLog.LogMp(LOG_ERROR,__FILE__,__LINE__,"解密会话密钥失败");
	// 		return false;
	// 	}
	// 	if (pkidata->nSignStrLen >= sizeof(m_sSessionKey))
	// 	{
	// 		m_pSocketTcp.Close();
	// 		m_pRes->g_pLog.LogMp(LOG_ERROR,__FILE__,__LINE__,"会话密钥长度[%d]不符",pkidata->nSignStrLen);
	// 		return false;
	// 	}


	//	m_pRes->g_pLog.LogMp(LOG_DEBUG,__FILE__,__LINE__,"会话密钥[%s]",m_sSessionKey);

	//对网关的签名进行验证
	if (!m_pRes->g_pCertClass->CheckSign(m_sGatePubSignKey,
	                                     m_nGatePubSignKeyLen,
	                                     signstr,
	                                     signstrlen,
	                                     pkidata->sSignBuffer,
	                                     pkidata->nSignBufferLen))
	{
		OnClose(__FILE__, __LINE__, "安全认证 验证网关签名失败", LOG_ERROR);
		return false;
	}
	if (!ParseGateIndex(pkidata->sIndex, sizeof(pkidata->sIndex), sessionIndex))
	{
		OnClose(__FILE__, __LINE__, "Invalid gateway PKI index", LOG_ERROR);
		return false;
	}
    {
        CBF_PMutex guard(&m_mutexCompress);
        bzero(m_sSessionKey, sizeof(m_sSessionKey));
        memcpy(m_sSessionKey, pkidata->sSignStr, pkidata->nSignStrLen);
        m_nIndex = sessionIndex;
    }
	return true;
}
int CApiSocket::GetRcvDataLen()
{
	return m_nRcvBufferLen;
}

std::string CApiSocket::GenSignString()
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
bool CApiSocket::Compress(unsigned char *destbuf, unsigned int &destlen, unsigned char *srbuf, int srbuflen)
{
	return CBF_Tools::Compress(destbuf, destlen, srbuf, srbuflen);
}

bool CApiSocket::Uncompress(unsigned char *destbuf, unsigned int &destlen, unsigned char *srbuf, int srbuflen)
{
	return CBF_Tools::Uncompress(destbuf, destlen, srbuf, srbuflen);
}
