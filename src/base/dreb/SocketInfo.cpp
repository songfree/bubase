// 收包使用起始游标避免逐包搬移尾部；发包使用剩余长度跟踪短写，保证 TCP 帧连续和顺序。

// SocketInfo.cpp: implementation of the CSocketInfo class.
//
//////////////////////////////////////////////////////////////////////

#include "SocketInfo.h"
#include "BF_Zip.h"
#ifndef _WINDOWS
#include <netinet/tcp.h>
#endif

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CSocketInfo::CSocketInfo()
{
	memset(m_sAddress, 0, sizeof(m_sAddress)); //请求连接上来的IP
	memset(m_sSendBuffer, 0, sizeof(m_sSendBuffer));

	ResetInfo();
	m_pMemPool = NULL;
	m_pStatInfo = NULL;
	m_nCloseTime = 0;
	m_nQueueTime = 60;
	m_pSendQueue = NULL;
	m_sendNum = 10;
	m_pRes = NULL;
}

CSocketInfo::~CSocketInfo()
{
	if (m_sock != INVALID_SOCKET)
	{
		closesocket(m_sock);
	}
	m_pMemPool = NULL;
	m_pRes = NULL;
	m_pStatInfo = NULL;
}

void CSocketInfo::SetGlobalVar(CGlobalVar *pVar, CBF_BufferPool *pool, int deltime)
{
	m_pRes = pVar;
	m_pMemPool = pool;
	m_pStatInfo = &pVar->g_pDrebStatInfo;
	m_nLogLevel = m_pRes->g_nLogLevel;
	m_sLogFile = m_pRes->g_sLogFileName;
	m_nQueueTime = deltime;
	m_log = &(m_pRes->g_pLog);

	ResetInfo();
	m_nCloseTime = 0;
}

bool CSocketInfo::IsCanSelect()
{
	if (m_sock != INVALID_SOCKET)
	{
		return true;
	}
	else
	{
		return false;
	}
}

void CSocketInfo::OnClose(const char *msg, const char *filename, int fileline)
{
	if (m_pRes && m_pRes->g_cascade.Remove(m_index))
	{
		m_pRes->g_bNodeRouteDirty = true;
		m_pRes->g_bServiceRouteDirty = true;
	}
	CBF_PMutex pp(&m_mutex);
	m_datetime.Update();
	m_datetime.ToCharDate(m_cCloseDate);
	if (m_nType == SOCK_CLI || m_nType == SOCK_UNKNOW)
	{
		//清空队列
		m_log->LogMp(LOG_ERROR_GENERAL,
		             filename,
		             fileline,
		             "%s,关闭连接[%s:%d] index[%d] type[%s]",
		             msg,
		             m_sAddress,
		             m_sock,
		             m_index,
		             GetSockType(m_nType).c_str());
		closesocket(m_sock);
		m_sock = INVALID_SOCKET;
		ClearQueue();
		ResetInfo();
	}
	else
	{
		m_log->LogMp(LOG_ERROR_GENERAL,
		             filename,
		             fileline,
		             "%s,关闭连接[%s:%d] index[%d] type[%s]",
		             msg,
		             m_sAddress,
		             m_sock,
		             m_index,
		             GetSockType(m_nType).c_str());
		closesocket(m_sock);
		m_sock = INVALID_SOCKET;
		//检查队列中第一个数据包是否发送部分，若是则删除，重连后发送完整数据包
		CheckFirstData();

		//20170205 songfree add 还是把队列里的数据清掉吧，以后可以考虑把数据放回分配队列
		ClearQueue();
		//20170205 songfree add end

		ResetSInfo();
		if (m_nType == SOCK_TODREB) //是主动建立连接
		{
			m_s_center.bNeedConnect = true; //需要连接
		}
		m_pSendQueue = NULL;
	}
	m_nCloseTime = time(NULL);
}

void CSocketInfo::OnShutdown()
{
	closesocket(m_sock);
	//清空队列
	ClearQueue();
	ResetInfo();
	m_nCloseTime = 0;
}

bool CSocketInfo::IsFree()
{
	if (m_sock != INVALID_SOCKET)
	{
		return false;
	}
	if (m_nType == SOCK_LISTEN) //是侦听
	{
		return false;
	}
	if (m_nType == SOCK_TODREB) //和其它通讯平台的连接
	{
		return false;
	}
	return true;
}

// 只在原连接即将关闭/清队列时使用；部分发送的旧 TCP 流关闭后，新连接从完整帧开始发送。
// 本函数移交消息，不重放请求、不增加确认；原请求源身份与关联流水保持不变。
bool CSocketInfo::MoveResponseToFailover(S_DREB_RSMSG *msg)
{
	if (!m_pRes || !m_pRes->g_nCascadeMode || !m_bCascadeV2)
		return false;
	drebv2::Meta &meta = drebv2::Ext(msg);
	const drebv2::Node local = m_pRes->g_cascade.m_nLocalNode;
	if (!local || meta.cKind != drebv2::DATA || meta.cNodeCount < 2 || meta.cNodeCount > drebv2::PATH_LIMIT ||
	    !meta.cNodePos || meta.cNodePos >= meta.cNodeCount || meta.nPath[meta.cNodePos - 1] != local)
		return false;
	DREB_HEAD head = msg->message.head;
	m_pDrebEndian.Endian2LocalHost(&head); // 队列内头已经转换成线格式，载荷沿用现有压缩状态。
	const drebv2::Node destination = drebv2::Id(head.s_Sinfo.s_nNodeId, (unsigned char)head.s_Sinfo.s_cNodePrivateId);
	if (!head.cRaflag || head.cCmd < CMD_DPCALL || !drebv2::ValidNode(destination) ||
	    destination == local || destination != meta.nPath[meta.cNodeCount - 1] || head.nLen > DREBDATASIZE)
		return false;
	msg->message.head = head;
	--meta.cNodePos; // 退回发送前的本节点位置，备用发送再推进到新的下一跳。
	meta.nPrefixLen = 0;
	m_pRes->g_vResponseFailover.push_back(msg);
	return true;
}

void CSocketInfo::ClearQueue()
{
	if (m_pSendQueue == NULL)
	{
		return;
	}
	RDQUEUE::iterator prn;

	while (m_pSendQueue->m_qSendData.datas.size() > 0)
	{
		prn = m_pSendQueue->m_qSendData.datas.begin();
		if (prn == m_pSendQueue->m_qSendData.datas.end())
		{
			break;
		}

		if ((*prn)->message.head.cCmd != CMD_PING && (*prn)->message.head.cCmd != CMD_CONNECT &&
		    (*prn)->message.head.cCmd != CMD_REGSERVICE)
		{
			m_log->LogMp(
			    LOG_ERROR_FAULT,
			    __FILE__,
			    __LINE__,
			    "清空队列 index[%d] type[%s]的消息 DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 业务数据长度[%d]",
			    m_index,
			    GetSockType(m_nType).c_str(),
			    GetDrebCmdType((*prn)->message.head.cCmd).c_str(),
			    (*prn)->message.head.cNextFlag,
			    (*prn)->message.head.cRaflag,
			    (*prn)->message.head.d_Dinfo.d_nServiceNo,
			    (*prn)->message.head.s_Sinfo.s_nNodeId,
			    (*prn)->message.head.s_Sinfo.s_cNodePrivateId,
			    (*prn)->message.head.s_Sinfo.s_nDrebSerial,
			    (*prn)->message.head.nLen);
		}
		else
		{
			m_log->LogMp(LOG_ERROR_FAULT,
			             __FILE__,
			             __LINE__,
			             "清空队列 index[%d] type[%s]的消息 DREB命令[%s]  业务数据长度[%d]",
			             m_index,
			             GetSockType(m_nType).c_str(),
			             GetDrebCmdType((*prn)->message.head.cCmd).c_str(),
			             (*prn)->message.head.nLen);
		}
		m_pRes->g_pDataLog.LogDreb(LOG_ERROR_FAULT, &((*prn)->message), true);
		S_DREB_RSMSG *discarded = *prn;
		m_pSendQueue->DeleteSend(prn);
		if (!MoveResponseToFailover(discarded))
			m_pMemPool->PoolFree(discarded);
	}
}

bool CSocketInfo::Listen(int port, bool blockflag, int queuenum)
{
	//	if (!m_tcpSocket.Create(AF_UNIX,blockflag))
	if (!m_tcpSocket.Create(AF_INET, blockflag))
	{
		CBF_Tools::StringCopy(m_errMsg, 255, m_tcpSocket.GetErrorMsg().c_str());
		return false;
	}
	m_s_listen.nPort = port;
	if (!m_tcpSocket.Listen(m_s_listen.nPort, queuenum))
	{
		sprintf(m_errMsg, "侦听端口[%d]失败,侦听队列大小%d", port, queuenum);
		return false;
	}

	m_nType = SOCK_LISTEN; //侦听
	m_sock = m_tcpSocket.GetSocket();

	m_bChecked = true;
	m_bNeedread = true;

	return true;
}

bool CSocketInfo::ListenIpc(int port, bool blockflag, int queuenum)
{
	if (!m_tcpSocket.Create(AF_UNIX, blockflag))
	{
		CBF_Tools::StringCopy(m_errMsg, 255, m_tcpSocket.GetErrorMsg().c_str());
		return false;
	}
	m_s_listen.nPort = port;
	if (!m_tcpSocket.Listen(m_s_listen.nPort, queuenum))
	{
		sprintf(m_errMsg, "侦听端口[%d]失败,侦听队列大小%d", port, queuenum);
		return false;
	}

	m_nType = SOCK_LISTEN; //侦听
	m_sock = m_tcpSocket.GetSocket();

	m_bChecked = true;
	m_bNeedread = true;

	return true;
}

void CSocketInfo::ResetInfo()
{
	m_bCascadeV2 = false;
	memset(m_sAddress, 0, sizeof(m_sAddress));
	memset(&m_s_center, 0, sizeof(DREB_CENTER));
	memset(&m_s_listen, 0, sizeof(DREB_LISTEN));
	memset(&m_s_conn, 0, sizeof(DREB_CONN));
	memset(&m_s_srv, 0, sizeof(DREB_SRV));

	//心跳参数
	m_nBeatheartcount = 0; //发送心跳次数
	//socket公共参数
	m_sock = INVALID_SOCKET; //socket id
	m_nType = SOCK_UNKNOW; //socket type SOCK_UNKNOW SOCK_CLI SOCK_DREB SOCK_SRV SOCK_TODREB
	m_bChecked = false; //是否检查认证过，即确认过连接类型
	m_bNeedread = false; //是否需要读数据

	m_nReadtime = 0; //上次读数据时间
	//	m_nConntime=0;              //连接建立时间
	m_nSendtime = 0; //上次发送数据时间
	m_nPingTime = 0;

	m_nSend_packs = 0; //自连接建立起发送的数据包
	m_nRcv_packs = 0; //自连接建立起接收的数据包
	m_nSendBytes = 0; //自连接建立起发送的字节数
	m_nRcvBytes = 0; //自连接建立起接收的字节数

	//发送接收数据
	memset(m_sRcvBuffer, 0, sizeof(m_sRcvBuffer)); //接收数据缓冲
	m_nRcvBufLen = 0;
	m_nRcvStart = 0;
	m_bRecvPending = false; //接收的数据长度  可多次接收一个数据包

	memset(m_cCreateDate, 0, sizeof(m_cCreateDate)); //连接建立日期
	m_nConntime = 0;
	memset(m_cCloseDate, 0, sizeof(m_cCloseDate)); //连接关闭日期
	m_nCloseTime = 0;
	m_sendNum = 10;
}

// 只在缓冲尾部空间用尽时压缩未消费区；完整包解析后移动起始游标，避免粘包场景逐包 memmove。
int CSocketInfo::OnRecv()
{
	if (m_nRcvStart > sizeof(m_sRcvBuffer) ||
	    m_nRcvBufLen > sizeof(m_sRcvBuffer) - m_nRcvStart)
		return -1;
	if (!m_nRcvBufLen)
		m_nRcvStart = 0;
	if (m_nRcvStart && m_nRcvStart + m_nRcvBufLen == sizeof(m_sRcvBuffer))
	{
		memmove(m_sRcvBuffer, m_sRcvBuffer + m_nRcvStart, m_nRcvBufLen);
		m_nRcvStart = 0;
	}
	const unsigned tail = m_nRcvStart + m_nRcvBufLen;
	if (tail >= sizeof(m_sRcvBuffer))
		return -1;
	m_tcpSocket.AttachSocket(m_sock, "");
	int ret = m_tcpSocket.Receive(m_sRcvBuffer + tail, sizeof(m_sRcvBuffer) - tail);
	if (ret > 0)
	{
		m_nRcvBufLen += ret;
		m_bRecvPending = m_nRcvBufLen >= DREBHEADLEN;
		m_nReadtime = (int)time(NULL);
		m_nPingTime = m_nReadtime;
		m_nRcvBytes += ret;
	}
	return ret;
}

// 按队列顺序逐帧调用 CBF_SocketTcp::Send；字节数和包数限制保持不变。
// 暂时不可写时保留剩余长度；部分帧即使过期也必须续发，不能跳到下一帧。
int CSocketInfo::OnSend()
{
	if (m_sock == INVALID_SOCKET || !m_pSendQueue)
		return -1;
	CBF_PMutex lock(&m_mutex);
	const time_t now = time(NULL);
	unsigned completed = 0, totalSent = 0;
	unsigned limit = TURN_MESSAGES;
	if (m_pRes->g_nBufferLimit > 0)
		limit = (std::min)(limit, (unsigned)m_pRes->g_nBufferLimit);
	auto &queue = m_pSendQueue->m_qSendData.datas;
	while (!queue.empty() && completed < limit && totalSent < TURN_BYTES)
	{
		auto it = queue.begin();
		S_DREB_RSMSG *msg = *it;
		if (msg->msghead.nSendLen == 0 ||
		    (now - msg->msghead.rtime > m_nQueueTime && msg->msghead.nSendLen == msg->msghead.nTotalLen))
		{
			m_pSendQueue->DeleteSend(it);
			m_pMemPool->PoolFree(msg);
			continue;
		}
		const int sent = SendWire(msg, TURN_BYTES - totalSent);
		if (sent < 0)
			return -1;
		if (sent == 0)
			break;
		msg->msghead.nSendLen -= (unsigned int)sent;
		totalSent += (unsigned int)sent;
		m_nSendtime = (int)time(NULL);
		m_pStatInfo->ReportSendByte(m_nType, sent);
		if (msg->msghead.nSendLen == 0)
		{
			m_pSendQueue->DeleteSend(it);
			m_pMemPool->PoolFree(msg);
			m_pStatInfo->ReportSendPack(m_nType, 1);
			++completed;
		}
	}
	return (int)completed;
}
int CSocketInfo::SendMsg(S_DREB_RSMSG *msg, bool sendimmediate, bool retainResponseOnFailure)
{
	if (msg == NULL)
		return 100;
	// 快速路径只保存小报文头和路径位置，不复制业务载荷或整个 V2 元数据。
	// 失败重试沿用压缩后的有效内容，并把已转为线格式的头恢复为主机序。
	drebv2::Meta &meta = drebv2::Ext(msg);
	const unsigned char savedCount = meta.cNodeCount, savedPos = meta.cNodePos, savedKind = meta.cKind;
	DREB_HEAD savedHead;
	bool converted = false;
	auto restoreResponse = [&]()
	{
		if (converted)
			msg->message.head = savedHead;
		meta.cNodeCount = savedCount;
		meta.cNodePos = savedPos;
		meta.cKind = savedKind;
		meta.nPrefixLen = 0;
	};
	auto releaseFailure = [&]()
	{
		if (retainResponseOnFailure)
			restoreResponse();
		else
			m_pMemPool->PoolFree(msg);
	};
	const unsigned int serial = msg->message.head.s_Sinfo.s_nDrebSerial;
	int ret;
	if (m_sock == INVALID_SOCKET)
	{
		releaseFailure();
		//m_log->LogMp(LOG_ERROR_FAULT,__FILE__,__LINE__,"连接 [%d] 已关闭",m_index);
		return -1;
	}
	if (m_nType == SOCK_CLI || m_nType == SOCK_UNKNOW)
	{
		//比较连接时间戳
		if (msg->message.head.s_Sinfo.s_nTimestamp != m_nConntime)
		{
			if (msg->message.head.cCmd != CMD_PING && msg->message.head.cCmd != CMD_CONNECT &&
			    msg->message.head.cCmd != CMD_REGSERVICE)
			{
				m_log->LogMp(
				    LOG_ERROR_FAULT,
				    __FILE__,
				    __LINE__,
				    "连接时间戳不符，删除 index[%d] type[%s]的消息 DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 业务数据长度[%d]",
				    m_index,
				    GetSockType(m_nType).c_str(),
				    GetDrebCmdType(msg->message.head.cCmd).c_str(),
				    msg->message.head.cNextFlag,
				    msg->message.head.cRaflag,
				    msg->message.head.d_Dinfo.d_nServiceNo,
				    msg->message.head.s_Sinfo.s_nNodeId,
				    msg->message.head.s_Sinfo.s_cNodePrivateId,
				    msg->message.head.s_Sinfo.s_nDrebSerial,
				    msg->message.head.nLen);
			}
			else
			{
				m_log->LogMp(LOG_ERROR_FAULT,
				             __FILE__,
				             __LINE__,
				             "连接时间戳不符，删除 index[%d] type[%s]的消息 DREB命令[%s]  业务数据长度[%d]",
				             m_index,
				             GetSockType(m_nType).c_str(),
				             GetDrebCmdType(msg->message.head.cCmd).c_str(),
				             msg->message.head.nLen);
			}
			m_pRes->g_pDataLog.LogDreb(LOG_ERROR_FAULT, &(msg->message), true);
			releaseFailure();
			//记录日志
			return -1;
		}
	}

	if (msg->message.head.nLen > 200 && msg->message.head.cZip == 0) //有数据且未压缩
	{
		if (m_pRes->g_nZip == 1)
		{
#ifndef WIN64
			if (msg->message.head.cCmd == CMD_DPCALL || msg->message.head.cCmd == CMD_DPACALL ||
			    msg->message.head.cCmd == CMD_DPPOST || msg->message.head.cCmd == CMD_DPPUSH ||
			    msg->message.head.cCmd == CMD_DPBC || msg->message.head.cCmd == CMD_DPABC ||
			    msg->message.head.cCmd == CMD_MONITOR_DREB || msg->message.head.cCmd == CMD_MONITOR_BPC)
			{ //当为以上命令字时进行压缩

				unsigned int dlen = sizeof(m_sSendBuffer) - 1;
				if (!CBF_Tools::Compress((unsigned char *)m_sSendBuffer,
				                         dlen,
				                         (unsigned char *)(msg->message.buffer),
				                         msg->message.head.nLen))
				{
					m_log->LogMp(LOG_ERROR_GENERAL, __FILE__, __LINE__, "数据压缩失败");
					//m_pRes->g_pDataLog.LogDreb(LOG_ERROR_FAULT, &(msg->message), true);
				}
				else
				{
					m_log->LogMp(
					    LOG_DEBUG + 1, __FILE__, __LINE__, "数据压缩成功 %d->%d", msg->message.head.nLen, dlen);
					msg->message.head.nLen = dlen;
					memcpy(msg->message.buffer, m_sSendBuffer, dlen);
					msg->message.head.cZip = 2;
				}
			}
#endif
		}
	}
	if (m_log->isWrite(LOG_DEBUG))
	{
		if (msg->message.head.cCmd != CMD_PING && msg->message.head.cCmd != CMD_CONNECT &&
		    msg->message.head.cCmd != CMD_REGSERVICE)
		{
			m_log->LogMp(
			    LOG_DEBUG,
			    __FILE__,
			    __LINE__,
			    "发送 index[%d] type[%s]的消息 DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] cZip[%d] 业务数据长度[%d]",
			    m_index,
			    GetSockType(m_nType).c_str(),
			    GetDrebCmdType(msg->message.head.cCmd).c_str(),
			    msg->message.head.cNextFlag,
			    msg->message.head.cRaflag,
			    msg->message.head.d_Dinfo.d_nServiceNo,
			    msg->message.head.s_Sinfo.s_nNodeId,
			    msg->message.head.s_Sinfo.s_cNodePrivateId,
			    msg->message.head.s_Sinfo.s_nDrebSerial,
			    msg->message.head.cZip,
			    msg->message.head.nLen);
		}
		else
		{
			m_log->LogMp(LOG_DEBUG + 1,
			             __FILE__,
			             __LINE__,
			             "发送 index[%d] type[%s]的消息 DREB命令[%s]  业务数据长度[%d]",
			             m_index,
			             GetSockType(m_nType).c_str(),
			             GetDrebCmdType(msg->message.head.cCmd).c_str(),
			             msg->message.head.nLen);
		}
	}
	m_pRes->g_pDataLog.LogDreb(LOG_DEBUG, &(msg->message), false);

	if (!PrepareV2(msg))
	{
		releaseFailure();
		return -102;
	}
	msg->msghead.nTotalLen = msg->message.head.nLen + DREBHEADLEN + drebv2::Ext(msg).nPrefixLen;
	msg->msghead.nSendLen = msg->msghead.nTotalLen;
	msg->msghead.serial = msg->message.head.s_Sinfo.s_nDrebSerial;

	if (retainResponseOnFailure)
	{
		savedHead = msg->message.head;
		converted = true;
	}
	if (m_pRes->g_nCrcFlag == 1)
	{
		m_pDrebEndian.Endian2CommGenCrc(&(msg->message.head));
	}
	else
	{
		m_pDrebEndian.Endian2Comm(&(msg->message.head));
	}

	m_tcpSocket.AttachSocket(m_sock, "");
	CBF_PMutex pp(&m_mutex);
	if (m_pRes->g_bBatchReceive && !sendimmediate && msg->msghead.nTotalLen <= 4096)
	{
		const bool empty = !NeedSend();
		if (PutSendMsg(msg, retainResponseOnFailure) < 0)
		{
			if (retainResponseOnFailure)
				restoreResponse();
			return 100;
		}
		if (empty)
			m_pRes->g_vReadySends.push_back(m_index);
		return 1;
	}

	if (sendimmediate && !NeedSend())
	{

		ret = SendWire(msg);
		if (ret < 0)
		{
			OnClose("socket send failed", __FILE__, __LINE__);
			releaseFailure();
			return -1;
		}
		if (ret == msg->msghead.nTotalLen)
		{

			//统计信息
			m_pStatInfo->ReportSendByte(m_nType, ret);
			m_pStatInfo->ReportSendPack(m_nType, 1);
			m_pMemPool->PoolFree(msg);
			// 处理成功,停止
			m_nSendtime = time(NULL);
			m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, "发送s_nDrebSerial[%d]完成", serial);
			return 0;
		}
		else
		{
			if (ret > 0)
			{
				msg->msghead.nSendLen = msg->msghead.nTotalLen - ret;
				m_nSendtime = (int)time(NULL);
				m_pStatInfo->ReportSendByte(m_nType, ret);
				m_log->LogMp(LOG_ERROR_GENERAL,
				             __FILE__,
				             __LINE__,
				             "发送部分成功 index[%d] type[%s]的消息 s_nDrebSerial[%d]  数据长度[%d]",
				             m_index,
				             GetSockType(m_nType).c_str(),
				             msg->msghead.serial,
				             msg->msghead.nTotalLen);
			}
			else
			{
				m_log->LogMp(LOG_ERROR_GENERAL,
				             __FILE__,
				             __LINE__,
				             "发送失败 index[%d] type[%s]的消息 s_nDrebSerial[%d]  数据长度[%d]",
				             m_index,
				             GetSockType(m_nType).c_str(),
				             msg->msghead.serial,
				             msg->msghead.nTotalLen);
			}
			msg->msghead.sendnum = 0;
			//如果队列里有数据可能就会有问题
			if (!NeedSend())
			{
				if (PutSendMsg(msg, retainResponseOnFailure) < 0)
				{
					if (retainResponseOnFailure)
						restoreResponse();
					return 100;
				}
				return 1;
			}
			else
			{
				OnClose("直接在连接发送数据不成功，但连接队列里仍有数据", __FILE__, __LINE__);
				releaseFailure();
				return 100;
			}
		}
		return 0;
	}
	else
	{
		if (NeedSend())
		{
			m_log->LogMp(
			    LOG_DEBUG, __FILE__, __LINE__, "发送队列已有数据，放入队列 数据长度[%d]", msg->msghead.nTotalLen);
			if (PutSendMsg(msg, retainResponseOnFailure) < 0)
			{
				if (retainResponseOnFailure)
					restoreResponse();
				return 100;
			}
			return 1;
		}
		else //直接发送
		{

			ret = SendWire(msg);
			if (ret < 0)
			{
				OnClose("socket send failed", __FILE__, __LINE__);
				releaseFailure();
				return -1;
			}
			if (ret == msg->msghead.nTotalLen)
			{
				//统计信息
				m_pStatInfo->ReportSendByte(m_nType, ret);
				m_pStatInfo->ReportSendPack(m_nType, 1);
				m_pMemPool->PoolFree(msg);
				// 处理成功,停止
				m_nSendtime = time(NULL);
				m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, "发送s_nDrebSerial[%d]完成", serial);
				return 0;
			}
			else
			{
				if (ret > 0)
				{
					msg->msghead.nSendLen = msg->msghead.nTotalLen - ret;
					m_nSendtime = (int)time(NULL);
					m_pStatInfo->ReportSendByte(m_nType, ret);
				}
				m_log->LogMp(LOG_PROMPT,
				             __FILE__,
				             __LINE__,
				             "发送部分数据 index[%d] type[%s]的消息 s_nDrebSerial[%d]  数据长度[%d]",
				             m_index,
				             GetSockType(m_nType).c_str(),
				             msg->msghead.serial,
				             msg->msghead.nTotalLen);
				msg->msghead.sendnum = 0;
				if (PutSendMsg(msg, retainResponseOnFailure) < 0)
				{
					if (retainResponseOnFailure)
						restoreResponse();
					return 100;
				}
				if (ret > 0)
				{
					return 2;
				}
				return 1;
			}

			// 			if (msg->message.head.cRaflag == 0)
			//			{
			//				m_pRes->PutTime();
			//			}
		}
	}

	return 0;
}
int CSocketInfo::PutSendMsg(S_DREB_RSMSG *msg, bool retainOnFailure)
{
	const bool partial = msg->msghead.nSendLen > 0 && msg->msghead.nSendLen < msg->msghead.nTotalLen;
	if (m_pSendQueue == NULL)
	{
		if (!retainOnFailure)
		{
			m_pMemPool->PoolFree(msg);
			msg = NULL;
		}
		if (partial)
			OnClose("cannot retain partially sent frame", __FILE__, __LINE__);
		return -2;
	}
	int ret;
	ret = m_pSendQueue->PutSendMsg(msg);
	if (ret < 0)
	{
		m_log->LogMp(
		    LOG_DEBUG,
		    __FILE__,
		    __LINE__,
		    "队列满丢弃 index[%d] type[%s]的消息 DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] cZip[%d] 业务数据长度[%d]",
		    m_index,
		    GetSockType(m_nType).c_str(),
		    GetDrebCmdType(msg->message.head.cCmd).c_str(),
		    msg->message.head.cNextFlag,
		    msg->message.head.cRaflag,
		    msg->message.head.d_Dinfo.d_nServiceNo,
		    msg->message.head.s_Sinfo.s_nNodeId,
		    msg->message.head.s_Sinfo.s_cNodePrivateId,
		    msg->message.head.s_Sinfo.s_nDrebSerial,
		    msg->message.head.cZip,
		    msg->message.head.nLen);
		if (!retainOnFailure)
		{
			m_pMemPool->PoolFree(msg);
			msg = NULL;
		}
		if (partial)
			OnClose("cannot retain partially sent frame", __FILE__, __LINE__);
		return -1;
	}
	return 0;
}

int CSocketInfo::GetRecvData(S_DREB_RSMSG *msg)
{
	m_bRecvPending = false;
	const char *received = m_sRcvBuffer + m_nRcvStart;
	drebv2::Meta &incoming = drebv2::Ext(msg);
	incoming.cKind = drebv2::DATA;
	incoming.cNodeCount = 0;
	incoming.cNodePos = 0;
	incoming.cReserved = 0;
	incoming.nPrefixLen = 0;
	unsigned int prefix = 0, wireSize = 0;
	uint32_t inner = 0;
	if (m_bCascadeV2)
	{
		int parsed = drebv2::Decode((const unsigned char *)received, m_nRcvBufLen, drebv2::Ext(msg), inner);
		if (parsed <= 0)
			return parsed;
		drebv2::Meta &m = drebv2::Ext(msg);
		if (m.nPath[m.cNodePos] != m_pRes->g_cascade.m_nLocalNode || m.nPath[m.cNodePos - 1] != PeerNode())
			return -1;
		prefix = m.nPrefixLen;
		wireSize = parsed;
	}

	//收到的数据大于包头
	if (m_nRcvBufLen >= DREBHEADLEN)
	{
		//记录开始时间，微秒

		//		m_pRes->PutTime();
		//进行字节序处理并校验CRC
		memcpy(&(msg->message.head), received + prefix, DREBHEADLEN);

		if (m_pRes->g_nCrcFlag == 1)
		{
			if (!m_pDrebEndian.Endian2LocalHostChkCrc(&(msg->message.head)))
			{
				//OnClose("CRC错误");
				return -1;
			}
		}
		else
		{
			m_pDrebEndian.Endian2LocalHost(&(msg->message.head));
		}
		if (msg->message.head.nLen < 0 || msg->message.head.nLen > DREBDATASIZE)
		{
			m_log->LogMp(
			    LOG_ERROR_GENERAL, __FILE__, __LINE__, "index[%d] 报文头[%d]长度不符", m_index, msg->message.head.nLen);
			return -1;
		}
		if (m_bCascadeV2 && inner != unsigned(msg->message.head.nLen + DREBHEADLEN))
			return -1;
		if (m_nRcvBufLen < prefix + msg->message.head.nLen + DREBHEADLEN)
		{
			//说明数据没有接收完整
			return 0;
		}
		if (msg->message.head.nLen > 0)
		{
			memcpy(msg->message.buffer, received + prefix + DREBHEADLEN, msg->message.head.nLen);
		}
		//收多了，将原包重新给m_sRcvBuffer
		wireSize = prefix + DREBHEADLEN + msg->message.head.nLen;
		m_nRcvBufLen -= wireSize;
		m_nRcvStart = m_nRcvBufLen ? m_nRcvStart + wireSize : 0;
		m_bRecvPending = m_nRcvBufLen >= DREBHEADLEN;

		//		m_pRes->PutTime();

		//记录通讯平台统计信息
		m_nRcv_packs++;
		m_pStatInfo->ReportRcvByte(m_nType, DREBHEADLEN + msg->message.head.nLen);
		m_pStatInfo->ReportRcvPack(m_nType, 1);

		if (m_nType == SOCK_CLI || m_nType == SOCK_SRV) //将通讯平台信息赋值
		{
			if (msg->message.head.cRaflag == 0)
			{
				msg->message.head.s_Sinfo.s_nDrebSerial = m_pRes->getTick(); //通讯平台流水，标志唯一请求
				//20180328 songfree modi 判断是否为转移，若是不用重新赋值
				if (msg->message.head.a_Ainfo.a_cNodePrivateId != 100)
				{
					msg->message.head.s_Sinfo.s_cNodePrivateId = m_pRes->g_nDrebPrivateId;
					msg->message.head.s_Sinfo.s_nNodeId = m_pRes->g_nDrebId;
					msg->message.head.s_Sinfo.s_cSvrPrivateId = m_s_srv.cSvrPrivateId;
					msg->message.head.s_Sinfo.s_nSvrMainId = m_s_srv.nSvrMainId;
					msg->message.head.s_Sinfo.s_nIndex = m_index;
					msg->message.head.s_Sinfo.s_nTimestamp = m_nConntime;
				}

				//用此字段作为路由路径计数，超过16丢弃
				msg->message.head.a_Ainfo.a_nNodeId = 0;
			}
			else
			{
				msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
				msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
			}
		}

		//记入接收日志
		if (msg->message.head.cCmd != CMD_PING && msg->message.head.cCmd != CMD_CONNECT &&
		    msg->message.head.cCmd != CMD_REGSERVICE)
		{
			if (m_log->isWrite(LOG_DEBUG))
			{
				m_log->LogMp(
				    LOG_DEBUG,
				    __FILE__,
				    __LINE__,
				    "接收数据 index[%d] type[%s]的消息 DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] cZip[%d] 业务数据长度[%d]",
				    m_index,
				    GetSockType(m_nType).c_str(),
				    GetDrebCmdType(msg->message.head.cCmd).c_str(),
				    msg->message.head.cNextFlag,
				    msg->message.head.cRaflag,
				    msg->message.head.d_Dinfo.d_nServiceNo,
				    msg->message.head.s_Sinfo.s_nNodeId,
				    msg->message.head.s_Sinfo.s_cNodePrivateId,
				    msg->message.head.s_Sinfo.s_nDrebSerial,
				    msg->message.head.cZip,
				    msg->message.head.nLen);
			}
		}
		else
		{
			if (m_log->isWrite(LOG_DEBUG + 1))
			{
				m_log->LogMp(LOG_DEBUG + 1,
				             __FILE__,
				             __LINE__,
				             "接收数据 index[%d] type[%s]的消息 DREB命令[%s]  业务数据长度[%d]",
				             m_index,
				             GetSockType(m_nType).c_str(),
				             GetDrebCmdType(msg->message.head.cCmd).c_str(),
				             msg->message.head.nLen);
			}
		}

		if (msg->message.head.cRaflag == 1 &&
		    (msg->message.head.cCmd == CMD_DPABC || msg->message.head.cCmd == CMD_DPPUSH))
		{
			m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, "CMD_DPABC或CMD_DPPUSH的应答,丢弃");
		}
		else
		{

			m_pRes->g_pDataLog.LogDreb(LOG_DEBUG, &(msg->message), false);
		}

		// 		if (msg->message.head.cRaflag == 0)
		// 		{
		// 			m_pRes->PutTime();
		// 		}

		return msg->message.head.nLen + DREBHEADLEN;
	}
	return 0;
}

void CSocketInfo::SetToDreb(const char *ip, int port, int brate)
{
	memset(&m_s_center, 0, sizeof(DREB_CENTER));
	strcpy(m_sAddress, ip);
	strcpy(m_s_center.sAddress, ip);
	m_s_center.bNeedConnect = true;
	m_s_center.nPort = port;
	m_s_center.nbandwidth = brate;

	m_nType = SOCK_TODREB;
	m_nConntime = 0;
	m_nReadtime = 0;
	m_nSendtime = 0;
	m_nCloseTime = 0;
	m_bChecked = false;
	m_bNeedread = false;
	m_nBeatheartcount = 0;
}

void CSocketInfo::SetClient()
{
	m_nType = SOCK_CLI;
	m_bChecked = true;
	m_bNeedread = true;
	m_nSendtime = time(NULL);
	m_nReadtime = time(NULL);
	m_nBeatheartcount = 0;
}

void CSocketInfo::SetDreb(unsigned short NodeId, char cNodePrivateId, int bdrate, CSendQueue *sque)
{
	m_nType = SOCK_DREB;
	m_bChecked = true;
	m_bNeedread = true;
	m_nSendtime = time(NULL);
	m_nReadtime = time(NULL);
	m_s_conn.nNodeId = NodeId;
	m_s_conn.cNodePrivateId = cNodePrivateId;
	m_s_conn.nbandwidth = bdrate;
	m_nBeatheartcount = 0;
	if (m_pSendQueue != NULL)
	{
		delete m_pSendQueue;
		m_pSendQueue = NULL;
	}
	m_pSendQueue = sque;
	m_pSendQueue->m_pMemPool = m_pMemPool;
}

void CSocketInfo::SetSvr(unsigned int nSvrMainId, char cSvrPrivateId, CSendQueue *sque)
{
	m_nType = SOCK_SRV;
	m_bChecked = true;
	m_bNeedread = true;
	m_nSendtime = time(NULL);
	m_nReadtime = time(NULL);
	m_s_srv.cSvrPrivateId = cSvrPrivateId;
	m_s_srv.nSvrMainId = nSvrMainId;
	m_nBeatheartcount = 0;
	if (m_pSendQueue != NULL)
	{
		delete m_pSendQueue;
		m_pSendQueue = NULL;
	}
	m_pSendQueue = sque;
	m_pSendQueue->m_pMemPool = m_pMemPool;
}

void CSocketInfo::SetAccept(SOCKET_HANDLE sock, const char *address)
{
	ResetInfo();
	m_nType = SOCK_UNKNOW;
	m_sock = sock;
	m_bChecked = false;
	m_bNeedread = true;
	m_nConntime = time(NULL);
	m_nSendtime = time(NULL);
	m_nReadtime = time(NULL);
	strcpy(m_sAddress, address);
	m_datetime.Update();
	m_datetime.ToCharDate(m_cCreateDate);
	m_nBeatheartcount = 0;
	if (m_pSendQueue == NULL)
	{
		m_pSendQueue = new CSendQueue();
		m_pSendQueue->m_pMemPool = m_pMemPool;
	}
}
void CSocketInfo::SetConnectDreb(SOCKET_HANDLE sock, int conntime, CSendQueue *sque)
{
	m_nType = SOCK_TODREB;
	m_sock = sock;
	m_bChecked = true;
	m_bNeedread = true;
	m_datetime.Update();
	m_datetime.ToCharDate(m_cCreateDate);
	m_nBeatheartcount = 0;
	if (m_pSendQueue != NULL)
	{
		delete m_pSendQueue;
		m_pSendQueue = NULL;
	}
	m_pSendQueue = sque;
	m_pSendQueue->m_pMemPool = m_pMemPool;
}

bool CSocketInfo::NeedSend()
{
	if (m_pSendQueue != NULL)
	{
		return m_pSendQueue->NeedSend();
	}
	else
	{
		return false;
	}
}

bool CSocketInfo::NeedConnect()
{
	return m_s_center.bNeedConnect;
}

bool CSocketInfo::NeedRead()
{
	return m_bNeedread;
}

void CSocketInfo::ResetSInfo()
{
	m_bCascadeV2 = false;
	//心跳参数
	m_nBeatheartcount = 0; //发送心跳次数

	//socket公共参数
	m_sock = INVALID_SOCKET; //socket id
	if (m_nType != SOCK_TODREB)
	{
		m_nType = SOCK_UNKNOW; //socket type SOCK_UNKNOW SOCK_CLI SOCK_DREB SOCK_SRV SOCK_TODREB
	}
	m_bChecked = false; //是否检查认证过，即确认过连接类型
	m_bNeedread = false; //是否需要读数据
	m_nReadtime = 0; //上次读数据时间
	m_nConntime = 0; //连接建立时间
	m_nSendtime = 0; //上次发送数据时间
	m_nSend_packs = 0; //自连接建立起发送的数据包
	m_nRcv_packs = 0; //自连接建立起接收的数据包
	m_nSendBytes = 0; //自连接建立起发送的字节数
	m_nRcvBytes = 0; //自连接建立起接收的字节数
	//发送接收数据
	memset(m_sRcvBuffer, 0, sizeof(m_sRcvBuffer)); //接收数据缓冲
	m_nRcvBufLen = 0;
	m_nRcvStart = 0;
	m_bRecvPending = false; //接收的数据长度  可多次接收一个数据包
	memset(m_cCreateDate, 0, sizeof(m_cCreateDate)); //连接建立日期
	m_nConntime = 0;
	memset(m_cCloseDate, 0, sizeof(m_cCloseDate)); //连接关闭日期
	m_nCloseTime = 0;

	m_sendNum = 10;
}

std::string CSocketInfo::GetSockType(int ntype)
{
	// #define SOCK_UNKNOW   1      //未知
	// #define SOCK_CLI      2      //客户端
	// #define SOCK_DREB     3      //其它数据总线节点到本数据总线节点的连接
	// #define SOCK_SRV      4      //注册的服务端
	// #define SOCK_TODREB   5      //和其它数据总线节点节点的连接
	// #define SOCK_SLOT	  6      //注册的通讯槽
	// #define SOCK_LISTEN	  7      //侦听端口
	char tmpchar[30];
	bzero(tmpchar, sizeof(tmpchar));
	switch (ntype)
	{
	case 1:
		sprintf(tmpchar, "0-SOCK_UNKNOW");
		break;
	case 2:
		sprintf(tmpchar, "1-SOCK_CLI");
		break;
	case 3:
		sprintf(tmpchar, "3-SOCK_DREB");
		break;
	case 4:
		sprintf(tmpchar, "4-SOCK_SRV");
		break;
	case 5:
		sprintf(tmpchar, "5-SOCK_TODREB");
		break;
	case 6:
		sprintf(tmpchar, "6-SOCK_SLOT");
		break;
	case 7:
		sprintf(tmpchar, "7-SOCK_LISTEN");
		break;
	default:
		break;
	}
	return std::string(tmpchar);
}
std::string CSocketInfo::GetDrebCmdType(int cmdtype)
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
	case CMD_DPBC_UNREGTX: //17 //取消服务的交易注册广播
		return "CMD_DPBC_UNREGTX";
	case CMD_SUBSCRIBE: //18 服务向总线订阅广播
		return "CMD_SUBSCRIBE";
	case CMD_UNSUBSCRIBE: //19 服务向总线取消订阅广播
		return "CMD_UNSUBSCRIBE";
	default:
		return "";
	}
}
void CSocketInfo::CheckFirstData()
{
	if (m_pSendQueue == NULL)
	{
		return;
	}
	RDQUEUE::iterator prq, prn;
	for (prn = m_pSendQueue->m_qSendData.datas.begin(); prn != m_pSendQueue->m_qSendData.datas.end();)
	{
		prq = prn;
		prn++;
		if ((*prq)->msghead.nSendLen != (*prq)->msghead.nTotalLen)
		{
			m_log->LogMp(LOG_ERROR_GENERAL,
			             __FILE__,
			             __LINE__,
			             "错误 队列中第一个数据包发送部分数据，重连后删除 %d",
			             (*prq)->msghead.index);
			S_DREB_RSMSG *discarded = *prq;
			m_pSendQueue->DeleteSend(prq);
			if (!MoveResponseToFailover(discarded))
				m_pMemPool->PoolFree(discarded);
		}
		break;
	}
}

drebv2::Node CSocketInfo::PeerNode() const
{
	return m_nType == SOCK_TODREB ? drebv2::Id(m_s_center.nNodeId, (unsigned char)m_s_center.cNodePrivateId)
	                              : drebv2::Id(m_s_conn.nNodeId, (unsigned char)m_s_conn.cNodePrivateId);
}
// V2 请求与应答可能走不同 TCP 链路，启用 TCP_NODELAY 避免小帧等待另一链路的延迟确认。
void CSocketInfo::SetCascadeV2(bool enabled)
{
	m_bCascadeV2 = enabled;
	if (enabled)
	{
		// Source-routed requests and replies can use different TCP links.
		// Do not wait for a delayed ACK to send the next small cascade frame.
		const int flag = 1;
		if (setsockopt(m_sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&flag, sizeof(flag)) != 0)
			m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "Cannot enable TCP_NODELAY on V2 cascade index[%d]", m_index);
	}
}
// 入口按已选首跳固定路径，中继只推进 pos；控制帧使用本地到邻居的两节点路径。
// 应答可反转已走过的前缀；这里仅封装，备用后缀由 MsgProcThread::ForwardV2Response 选择。
bool CSocketInfo::PrepareV2(S_DREB_RSMSG *msg)
{
	drebv2::Meta &m = drebv2::Ext(msg);
	m.nPrefixLen = 0;
	if (!m_bCascadeV2 || msg->message.head.cCmd == CMD_CONNECT)
		return true;
	const unsigned char cmd = msg->message.head.cCmd;
	if (m.cKind == drebv2::STATE || cmd == CMD_PING || cmd == CMD_ROUTER || cmd == CMD_SERVICE)
	{
		if (m.cKind != drebv2::STATE)
			m.cKind = drebv2::LINK;
		m.cNodeCount = 2;
		m.cNodePos = 1;
		m.nPath[0] = m_pRes->g_cascade.m_nLocalNode;
		m.nPath[1] = PeerNode();
	}
	else
	{
		m.cKind = drebv2::DATA;
		// Replies generated by monitoring handlers keep the request's incoming context.
		const drebv2::Node replyTarget =
		    drebv2::Id(msg->message.head.s_Sinfo.s_nNodeId, (unsigned char)msg->message.head.s_Sinfo.s_cNodePrivateId);
		if (m.cNodeCount && msg->message.head.cRaflag && m.nPath[m.cNodeCount - 1] != replyTarget)
		{
			if (m.cNodePos >= m.cNodeCount || m.nPath[m.cNodePos] != m_pRes->g_cascade.m_nLocalNode || m.nPath[0] != replyTarget)
				return false;
			std::reverse(m.nPath, m.nPath + m.cNodePos + 1);
			m.cNodeCount = m.cNodePos + 1;
			m.cNodePos = 0;
		}
		if (m.cNodeCount)
		{
			if (m.cNodePos >= m.cNodeCount || m.nPath[m.cNodePos] != m_pRes->g_cascade.m_nLocalNode || m.cNodePos + 1 >= m.cNodeCount)
				return false;
			++m.cNodePos;
		}
		else
		{
			drebv2::Node dest = msg->message.head.cRaflag
			                        ? drebv2::Id(msg->message.head.s_Sinfo.s_nNodeId,
			                                     (unsigned char)msg->message.head.s_Sinfo.s_cNodePrivateId)
			                        : drebv2::Id(msg->message.head.d_Dinfo.d_nNodeId,
			                                     (unsigned char)msg->message.head.d_Dinfo.d_cNodePrivateId);
			const auto *route = m_pRes->g_cascade.FindPath(dest, -1, (uint32_t)time(NULL), m_index);
			if (!route)
				return false;
			m.cNodeCount = (unsigned char)route->vNodes.size();
			m.cNodePos = 1;
			std::copy(route->vNodes.begin(), route->vNodes.end(), m.nPath);
		}
		if (m.nPath[m.cNodePos] != PeerNode())
			return false;
	}
	return drebv2::Encode(m, msg->message.head.nLen + DREBHEADLEN);
}
// offset 统一按“外层前缀 + 原 DREB 帧”计数；每次只提交一个连续片段。
// 短路径仍临时借用队列头前方空间；长路径先发前缀、再按偏移续发正文。
int CSocketInfo::SendWire(S_DREB_RSMSG *msg, unsigned int maxlen)
{
	if (msg == NULL)
		return -1;
	const drebv2::Meta &m = drebv2::Ext(msg);
	if (m.nPrefixLen > sizeof(m.sWire) || msg->msghead.nTotalLen < m.nPrefixLen ||
	    msg->msghead.nTotalLen - m.nPrefixLen > sizeof(msg->message) ||
	    msg->msghead.nSendLen > msg->msghead.nTotalLen)
		return -1;
	const unsigned int requested = (std::min)(msg->msghead.nSendLen, maxlen);
	if (requested == 0)
		return 0;
	const unsigned int offset = msg->msghead.nTotalLen - msg->msghead.nSendLen;
	m_tcpSocket.AttachSocket(m_sock, "");
	if (m.nPrefixLen == 0)
		return m_tcpSocket.Send((const char *)&msg->message + offset, requested);
	if (m.nPrefixLen <= sizeof(DREBQUEUEMSG_HEAD))
	{
		// Send 同步返回后，无论成功、暂时不可写还是失败，都恢复全部队列字段。
		const DREBQUEUEMSG_HEAD saved = msg->msghead;
		char *wire = (char *)&msg->message - m.nPrefixLen;
		memcpy(wire, m.sWire, m.nPrefixLen);
		const int result = m_tcpSocket.Send(wire + offset, requested);
		msg->msghead = saved;
		return result;
	}
	if (offset < m.nPrefixLen)
	{
		const unsigned int prefixLeft = (std::min)(m.nPrefixLen - offset, requested);
		return m_tcpSocket.Send((const char *)m.sWire + offset, prefixLeft);
	}
	return m_tcpSocket.Send((const char *)&msg->message + offset - m.nPrefixLen, requested);
}
