// 容器的 push、pop 与大小统计使用同一同步对象，统计路径也不能无锁读取正在变化的 deque。

// PoolData.cpp: implementation of the CPoolData class.
//
//////////////////////////////////////////////////////////////////////

#include "PoolData.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CPoolData::CPoolData()
{
	m_pRes = NULL;
}

CPoolData::~CPoolData()
{
}

int CPoolData::PushData(S_BPC_RSMSG data)
{
	m_pEvent.Lock();
	m_poolDataList.push_back(data);
	m_pEvent.SetEvent();
	m_pEvent.UnLock();
	return 0;
}

bool CPoolData::GetData(S_BPC_RSMSG &data)
{
	if (m_pRes == NULL)
	{
		return false;
	}
	if (m_pRes->g_bIsExit)
	{
		return false;
	}
	m_pEvent.Lock();
	//	CPMUTEX pp(&m_mutex);

	if (m_poolDataList.size() > 0)
	{
		data = m_poolDataList.front();
		m_poolDataList.pop_front();
		m_pEvent.UnLock();
		return true;
	}

#ifdef _WINDOWS
	m_pEvent.WaitEventTime(1000);
#else
	m_pEvent.WaitEventTime(1000);
#endif
	if (m_pRes->g_bIsExit)
	{
		m_pEvent.UnLock();
		return false;
	}

	if (m_poolDataList.size() > 0)
	{
		data = m_poolDataList.front();
		m_poolDataList.pop_front();
		m_pEvent.UnLock();
		return true;
	}

	m_pEvent.UnLock();
	return false;
}

int CPoolData::GetSize()
{
	// 修复 C06：统计与 push/pop 使用相同的锁，不能无同步读取容器大小。
	m_pEvent.Lock();
	const int size = (int)(m_poolDataList.size());
	m_pEvent.UnLock();
	return size;
}
