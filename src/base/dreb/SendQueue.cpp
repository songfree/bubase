// 队列同时限制消息条数与累计总字节数，防止大包或慢连接无界占用消息池。

// SendQueue.cpp: implementation of the CSendQueue class.
//
//////////////////////////////////////////////////////////////////////

#include "SendQueue.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CSendQueue::CSendQueue()
{
	m_nQueuedBytes = 0;
	m_nMaxQueuedBytes = 64u * 1024u * 1024u;
	m_pMemPool = NULL;
	m_nMaxQueue = 20000;
}

CSendQueue::~CSendQueue()
{
	RDQUEUE::iterator prq, prn;

	for (prn = m_qSendData.datas.begin(); prn != m_qSendData.datas.end();)
	{
		prq = prn;
		prn++;
		S_DREB_RSMSG *msg = *prq;
		DeleteSend(prq);
		m_pMemPool->PoolFree(msg);
	}
	m_pMemPool = NULL;
}

int CSendQueue::PutSendMsg(S_DREB_RSMSG *msg)
{
	msg->msghead.sendnum = 0;
	msg->msghead.rtime = time(NULL);
	//	CBF_PMutex pp(&m_qSendData.m_mutex);
	if (m_nMaxQueue > 0 && m_qSendData.datas.size() < (size_t)m_nMaxQueue && m_nQueuedBytes <= m_nMaxQueuedBytes &&
	    msg->msghead.nTotalLen <= m_nMaxQueuedBytes - m_nQueuedBytes) //队列最大数为3000
	{
		m_qSendData.datas.push_back(msg);
		m_nQueuedBytes += msg->msghead.nTotalLen;
		return 0;
	}

	return -1;
}

bool CSendQueue::NeedSend()
{
	if (m_qSendData.datas.size() > 0)
	{
		return true;
	}
	else
	{
		return false;
	}
}

void CSendQueue::DeleteSend(RDQUEUE::iterator data)
{
	//	CBF_PMutex pp(&m_qSendData.m_mutex);
	m_nQueuedBytes -= (*data)->msghead.nTotalLen;
	m_qSendData.datas.erase(data);
}
