// 订阅报文先完整校验，再在同一把锁内提交；取消全部必须同时清理旧的逐项订阅。

// SubScribeInfo.cpp: implementation of the CSubScribeInfo class.
//
//////////////////////////////////////////////////////////////////////

#include "SubScribeInfo.h"
#include <cstddef>

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CSubScribeInfo::CSubScribeInfo()
{
	m_pLog = NULL;
	m_nSubscribFlag = 1;
}

CSubScribeInfo::~CSubScribeInfo()
{
}
bool CSubScribeInfo::SubscribeAll(bool allflag, char *msg)
{
	CBF_PMutex guard(&m_mutex);
	// 修复 C04：协议的“取消全部”必须清除旧项目，否则退出全订阅后仍会收到旧 key。
	// flag 0/1 的按项增删不调用此函数，避免误删其他显式订阅。
	if (!allflag)
	{
		m_key.Clear();
		m_table.Clear();
	}
	m_nSubscribFlag = allflag ? 2 : 1;
	return true;
}
// 输入按网络字节序读取，先完整解析到临时项目列表，再持锁提交，不能修改调用方 const 缓冲。
bool CSubScribeInfo::Subscribe(const char *data, int datalen, char *msg)
{
	// 修复 C05：packed 网络结构先复制到局部变量；不再强转并修改 const 输入。
	// 先验证整包，再持同一把锁提交模式及项目，失败请求不能改变旧订阅。
	const size_t prefix = offsetof(S_GATE_SUBSCRIBE, subinfo);
	if (data == NULL || datalen < (int)(prefix))
	{
		sprintf(msg, "订阅报文头长度不足");
		return false;
	}
	S_GATE_SUBSCRIBE header = {};
	memcpy(&header, data, prefix);
	m_pEndian.Endian2LocalHost((unsigned char *)(&header.datanum), sizeof(header.datanum));
	const unsigned int flag = (unsigned char)(header.flag);
	if (flag > 3)
	{
		sprintf(msg, "订阅标志错误 %u", flag);
		return false;
	}
	if (flag == 2 || flag == 3)
	{
		// 兼容旧 API 发送的完整固定结构，也接受不带占位项目的控制报文。
		if (datalen != (int)(prefix) && datalen != sizeof(S_GATE_SUBSCRIBE))
		{
			sprintf(msg, "全部订阅控制报文长度错误");
			return false;
		}
		return SubscribeAll(flag == 2, msg);
	}
	const size_t payload = (size_t)(datalen)-prefix;
	if (header.datanum == 0 || payload % sizeof(S_SUBSCRIBE_) != 0 || header.datanum != payload / sizeof(S_SUBSCRIBE_))
	{
		// 除法校验避免 (datanum-1)*sizeof(item) 的无符号下溢及乘法溢出。
		sprintf(msg, "订阅条数与报文长度不符: %u", header.datanum);
		return false;
	}
	std::vector<S_SUBSCRIBE_> items(header.datanum);
	for (size_t i = 0; i < items.size(); ++i)
	{
		memcpy(&items[i], data + prefix + i * sizeof(S_SUBSCRIBE_), sizeof(S_SUBSCRIBE_));
		m_pEndian.Endian2LocalHost((unsigned char *)(&items[i].nServiceNo), sizeof(items[i].nServiceNo));
		m_pEndian.Endian2LocalHost((unsigned char *)(&items[i].nKey), sizeof(items[i].nKey));
	}
	CBF_PMutex guard(&m_mutex);
	m_nSubscribFlag = 1;
	for (size_t i = 0; i < items.size(); ++i)
	{
		const int result = flag == 0 ? UnSubscribeLocked(items[i].nServiceNo, items[i].nKey)
		                             : SubscribeLocked(items[i].nServiceNo, items[i].nKey);
		if (result < 0 && m_pLog != NULL)
		{
			m_pLog->LogMp(LOG_WARNNING,
			              __FILE__,
			              __LINE__,
			              "订阅项目未改变 flag[%u] func[%u] key[%u]",
			              flag,
			              items[i].nServiceNo,
			              items[i].nKey);
		}
	}
	return true;
}
void CSubScribeInfo::Clear()
{
	CBF_PMutex pp(&m_mutex);
	m_table.Clear();
	m_key.Clear();
}
bool CSubScribeInfo::IsSubscribe(unsigned int funcno, unsigned int key, int ndate, int ntime)
{
	// 修复 C05：模式与订阅表使用同一把锁，避免与控制报文提交状态竞争。
	CBF_PMutex guard(&m_mutex);
	int rid;
	if (m_nSubscribFlag == 2)
	{
		if (!m_key.Select(rid, funcno, key))
		{
			S_SUBSCRIBE_TBL sub;
			sub.nServiceNo = funcno;
			sub.nKey = key;
			sub.s_nSerial = ndate;
			sub.s_nGateIndex = ntime;
			rid = m_table.Add(sub);
			m_key.Add(rid, m_table.m_table[rid].nServiceNo, m_table.m_table[rid].nKey);
			return true;
		}
		// 20260702 去掉行情过滤
		//if (m_table.m_table[rid].s_nSerial > ndate) //日期未更新
		//{
		//    return false;
		//}
		//else if (m_table.m_table[rid].s_nSerial == ndate && m_table.m_table[rid].s_nGateIndex > ntime) //日期未更新但时间戳小于上一个
		//{
		//    return false;
		//}
		//else  //日期相同，但时间戳大于等于，要发送，日期大于也要发送
		//{
		//    m_table.m_table[rid].s_nSerial = ndate;
		//    m_table.m_table[rid].s_nGateIndex = ntime;
		//    return true;
		//}
		return true;
	}
	if (!m_key.Select(rid, funcno, key))
	{
		return false;
	}
	// 20260702 去掉行情过滤
	//if (m_table.m_table[rid].s_nSerial > ndate) //日期未更新
	//{
	//    return false;
	//}
	//else if (m_table.m_table[rid].s_nSerial == ndate && m_table.m_table[rid].s_nGateIndex > ntime) //日期未更新但时间戳小于上一个
	//{
	//    return false;
	//}
	//else  //日期相同，但时间戳大于等于，要发送，日期大于也要发送
	//{
	//    m_table.m_table[rid].s_nSerial = ndate;
	//    m_table.m_table[rid].s_nGateIndex = ntime;
	//    return true;
	//}
	return true;
}
int CSubScribeInfo::Subscribe(unsigned int funcno, unsigned int key)
{
	CBF_PMutex guard(&m_mutex);
	return SubscribeLocked(funcno, key);
}

int CSubScribeInfo::SubscribeLocked(unsigned int funcno, unsigned int key)
{
	S_SUBSCRIBE_TBL sub;
	sub.nServiceNo = funcno;
	sub.nKey = key;
	sub.s_nSerial = 0;
	sub.s_nGateIndex = 0;
	if (!m_key.Find(funcno, key))
	{
		int rid = m_table.Add(sub);
		m_key.Add(rid, m_table.m_table[rid].nServiceNo, m_table.m_table[rid].nKey);
		return rid;
	}
	return -1;
}
int CSubScribeInfo::UnSubscribe(unsigned int funcno, unsigned int key)
{
	CBF_PMutex guard(&m_mutex);
	return UnSubscribeLocked(funcno, key);
}

int CSubScribeInfo::UnSubscribeLocked(unsigned int funcno, unsigned int key)
{
	int rid;
	if (!m_key.Select(rid, funcno, key))
	{
		return -1;
	}
	m_key.Delete(funcno, key);
	m_table.Delete(rid);
	return rid;
}
int CSubScribeInfo::Select(std::vector<S_SUBSCRIBE_TBL *> &reslist)
{
	CBF_PMutex pp(&m_mutex);
	int id;
	bool bret = m_key.First(id);
	while (bret)
	{
		reslist.push_back(&m_table.m_table[id]);
		bret = m_key.Next(id);
	}
	return reslist.size();
}
