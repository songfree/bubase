// 按总帧长度记账：部分发送不提前扣除字节，整条消息离队时一次扣除，保持保守的内存上限。

// BF_DrebSendQueue.cpp: implementation of the CBF_DrebSendQueue class.
//
//////////////////////////////////////////////////////////////////////

#include "BF_DrebSendQueue.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CBF_DrebSendQueue::CBF_DrebSendQueue()
{
	m_nQueuedBytes = 0;
	m_nMaxQueuedBytes = 64u * 1024u * 1024u;
	m_bIsNeedSend = false;
	m_nNeedSendNum = 0;
	m_sendNum = 10;
	m_nQueueSize = 1000;
}

CBF_DrebSendQueue::~CBF_DrebSendQueue()
{
}

int CBF_DrebSendQueue::PutSendMsg(S_BPC_RSMSG msg)
{
	msg.sMsgBuf->sBpcHead.nRtime = time(NULL);
	msg.nRtime = time(NULL);
	m_qSendData.m_pEvent.Lock();
	if (m_nQueueSize > 0 && m_qSendData.datas.size() < (size_t)m_nQueueSize && m_nQueuedBytes <= m_nMaxQueuedBytes &&
	    (size_t)msg.nTotalLen <= m_nMaxQueuedBytes - m_nQueuedBytes) //队列最大数
	{
		m_qSendData.datas.push_back(msg);
		m_nQueuedBytes += msg.nTotalLen;
		m_qSendData.m_pEvent.SetEvent();
		m_nNeedSendNum++;
		m_bIsNeedSend = true;
		m_qSendData.m_pEvent.UnLock();
		return 0;
	}

	m_qSendData.m_pEvent.UnLock();
	return -1;
}

bool CBF_DrebSendQueue::NeedSend()
{
	if (m_nNeedSendNum > 0)
	{
		return true;
	}
	else
	{
		return false;
	}
}

void CBF_DrebSendQueue::DeleteSend(RDQUEUE::iterator data)
{
	m_qSendData.m_mutex.Lock();
	m_nQueuedBytes -= data->nTotalLen;
	m_qSendData.datas.erase(data);
	m_nNeedSendNum--;
	m_qSendData.m_mutex.UnLock();
	if (m_nNeedSendNum < 1)
	{
		m_bIsNeedSend = false;
	}
	else
	{
		m_bIsNeedSend = true;
	}
}

void CBF_DrebSendQueue::Clear()
{
	m_qSendData.datas.clear();
	m_nQueuedBytes = 0;
	m_nNeedSendNum = 0;
	m_bIsNeedSend = false;
}
