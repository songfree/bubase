// 发送优先级队列由同一事件锁保护；积压统计包含全部优先级，避免遗漏行情队列。

// SendData.cpp: implementation of the CSendData class.
//
//////////////////////////////////////////////////////////////////////

#include "SendData.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CSendData::CSendData()
{
	m_pRes = NULL;
	m_nSchedule = 0;
	m_nDequeueCount = m_nQueueWaitUs = m_nMaxQueueWaitUs = 0;
}

CSendData::~CSendData()
{
}

int CSendData::PushData(const S_CGATE_SMSG &data, int prio)
{
	if (prio < 0 || prio > 2 || data.data.head.nLen > sizeof(data.data.buffer))
	{
		return -1;
	}
	const size_t prefix = offsetof(S_CGATE_SMSG, data) + offsetof(CGATE_COMMSTRU, buffer);
	SEND_DATA_POINT message(new S_SEND_QUEUE_DATA());
	message->buffer.resize(prefix + data.data.head.nLen);
	memcpy(&message->buffer[0], &data, message->buffer.size());
	const int rtime = (int)time(NULL);
	memcpy(&message->buffer[offsetof(S_CGATE_SMSG, rtime)], &rtime, sizeof(rtime));
	memcpy(&message->buffer[offsetof(S_CGATE_SMSG, prio)], &prio, sizeof(prio));
	message->enqueueTime = std::chrono::steady_clock::now();
	// 分配及正文复制已在锁外完成，队列锁内只插入消息指针并通知消费者。
	m_pEvent.Lock();
	m_poolDataList[prio].push_back(message);
	m_pEvent.SetEvent();
	m_pEvent.UnLock();
	return 0;
}

bool CSendData::GetData(S_CGATE_SMSG &data)
{
	if (m_pRes == NULL || m_pRes->g_bIsExit)
	{
		return false;
	}
	// 8:4:1 加权轮转，维持应答优先，同时保证持续满载时行情也有消费机会。
	// 同一优先级仍为 FIFO；此计数由队列锁保护，所有消费线程共同遵循同一调度顺序。
	static const int schedule[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2};
	const unsigned int scheduleSize = sizeof(schedule) / sizeof(schedule[0]);
	SEND_DATA_POINT message;
	m_pEvent.Lock();
	for (int attempt = 0; attempt < 2 && !message; ++attempt)
	{
		if (m_pRes->g_bIsExit)
		{
			break;
		}
		for (unsigned int i = 0; i < scheduleSize; ++i)
		{
			const unsigned int position = (m_nSchedule + i) % scheduleSize;
			LIST_SENDDATA &queue = m_poolDataList[schedule[position]];
			if (!queue.empty())
			{
				message = queue.front();
				queue.pop_front();
				m_nSchedule = (position + 1) % scheduleSize;
				break;
			}
		}
		if (!message && attempt == 0)
		{
			m_pEvent.WaitEventTime(1000);
		}
	}
	if (message)
	{
		const unsigned long long waitUs = (unsigned long long)std::chrono::duration_cast<std::chrono::microseconds>(
		    std::chrono::steady_clock::now() - message->enqueueTime).count();
		++m_nDequeueCount;
		m_nQueueWaitUs += waitUs;
		if (waitUs > m_nMaxQueueWaitUs)
		{
			m_nMaxQueueWaitUs = waitUs;
		}
	}
	m_pEvent.UnLock();
	if (!message)
	{
		return false;
	}
	// 消费者已经独占消息；正文恢复到线程本地缓冲时不占用共享队列锁。
	memcpy(&data, &message->buffer[0], message->buffer.size());
	return true;
}

int CSendData::GetSize()
{
	// 修复 C06：push/pop 使用 m_pEvent，另一把 m_mutex 无法保护这些 deque。
	m_pEvent.Lock();
	int datanum = 0;
	for (size_t i = 0; i < sizeof(m_poolDataList) / sizeof(m_poolDataList[0]); ++i)
	{
		datanum += (int)(m_poolDataList[i].size());
	}
	m_pEvent.UnLock();
	return datanum;
}

// 监控线程按周期取走累计值，避免为了观察延时而逐报文写日志。
void CSendData::GetLatencyInfo(unsigned long long &count, unsigned long long &waitUs, unsigned long long &maxWaitUs)
{
	m_pEvent.Lock();
	count = m_nDequeueCount;
	waitUs = m_nQueueWaitUs;
	maxWaitUs = m_nMaxQueueWaitUs;
	m_nDequeueCount = m_nQueueWaitUs = m_nMaxQueueWaitUs = 0;
	m_pEvent.UnLock();
}
