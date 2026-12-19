// 队列仅拥有报文头和有效正文；对外仍交付原有 CGATE_COMMSTRU。
#include "PoolData.h"
#include "BF_Date_Time.h"

CPoolData::CPoolData() {}
CPoolData::~CPoolData() {}

int CPoolData::PushData(CGATE_COMMSTRU data)
{
    return PushDataRef(data);
}

int CPoolData::PushDataRef(const CGATE_COMMSTRU &data)
{
    if (data.head.nLen > sizeof(data.buffer))
        return -1;
    std::vector<char> packet(CGATEHEADLEN + data.head.nLen);
    memcpy(&packet[0], &data, packet.size());
    m_pEvent.Lock();
    m_poolDataList.push_back(std::move(packet));
    m_pEvent.SetEvent();
    m_pEvent.UnLock();
    return 0;
}

void CPoolData::Clear()
{
    m_pEvent.Lock();
    m_poolDataList.clear();
    m_pEvent.SetEvent();
    m_pEvent.UnLock();
}

bool CPoolData::GetData(CGATE_COMMSTRU &data, int timeout)
{
    return GetDataForSerial(data, timeout, 0);
}

bool CPoolData::GetDataForSerial(CGATE_COMMSTRU &data, int timeout, unsigned int serial)
{
    const unsigned int start = (unsigned int)CBF_Date_Time::GetTickCount();
    m_pEvent.Lock();
    for (;;)
    {
        for (COMPACT_POOLDATA::iterator it = m_poolDataList.begin(); it != m_poolDataList.end(); ++it)
        {
            CGATE_HEAD head;
            memcpy(&head, &(*it)[0], CGATEHEADLEN);
            if (serial == 0 || head.stDest.nSerial == serial)
            {
                memcpy(&data, &(*it)[0], it->size());
                m_poolDataList.erase(it);
                m_pEvent.UnLock();
                return true;
            }
        }
        const unsigned int elapsed = (unsigned int)CBF_Date_Time::GetTickCount() - start;
        if (timeout <= 0 || elapsed >= (unsigned int)timeout)
        {
            m_pEvent.UnLock();
            return false;
        }
        unsigned int remaining = (unsigned int)timeout - elapsed;
        // 多个指定流水等待者共享自动事件时，周期复查，避免被其他流水的唤醒吞掉。
        if (serial != 0 && remaining > 10U)
            remaining = 10U;
        m_pEvent.WaitEventTime(remaining);
    }
}

int CPoolData::GetSize()
{
    m_pEvent.Lock();
    const int result = (int)m_poolDataList.size();
    m_pEvent.UnLock();
    return result;
}
