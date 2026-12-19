// SendData.h: interface for the CSendData class.
//
//////////////////////////////////////////////////////////////////////

#if !defined(AFX_SENDDATA_H__9AA28FCE_97D2_493E_8D62_D2AB8EC75101__INCLUDED_)
#define AFX_SENDDATA_H__9AA28FCE_97D2_493E_8D62_D2AB8EC75101__INCLUDED_

#if _MSC_VER > 1000
#pragma once
#endif // _MSC_VER > 1000

#include "public.h"
#include "GateHead.h"
#include "BF_Mutex.h"
#include "GateResource.h"
#include <chrono>
#include <memory>
#include <vector>
#include <cstddef>

// 延时优化：队列只保存元数据和实际正文，不再为小报文复制整个约 64KB 结构。
// shared_ptr 只在生产者与取走该消息的消费者之间转移所有权，不跨线程修改正文。
struct S_SEND_QUEUE_DATA
{
	std::vector<char> buffer;
	std::chrono::steady_clock::time_point enqueueTime;
};
typedef std::shared_ptr<S_SEND_QUEUE_DATA> SEND_DATA_POINT;
typedef std::deque<SEND_DATA_POINT> LIST_SENDDATA;

//总线过来的，要发给客户的队列

class CSendData  
{
public:
	CSendData();
	virtual ~CSendData();
public:
	int GetSize();
	bool GetData(S_CGATE_SMSG &data);
	int PushData(const S_CGATE_SMSG &data, int prio);
	void GetLatencyInfo(unsigned long long &count, unsigned long long &waitUs, unsigned long long &maxWaitUs);

	CGateResource *m_pRes;
protected:
	LIST_SENDDATA m_poolDataList[3];//处理数据列表  
	unsigned int m_nSchedule;
	unsigned long long m_nDequeueCount;
	unsigned long long m_nQueueWaitUs;
	unsigned long long m_nMaxQueueWaitUs;
	CBF_Mutex m_mutex;//取连接互斥量
	CBF_MutexEvent m_pEvent;
};

#endif // !defined(AFX_SENDDATA_H__9AA28FCE_97D2_493E_8D62_D2AB8EC75101__INCLUDED_)
