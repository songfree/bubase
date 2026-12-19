// 查询缓存只保留最少跳数、同跳数最大带宽的去重候选；相同优先级候选轮询。
// 插入、更新和删除会使缓存失效，缓存期限不得越过远端记录的有效期。

// ServiceTbl.cpp: implementation of the CServiceTbl class.
//
//////////////////////////////////////////////////////////////////////

#include "ServiceTbl.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CServiceTbl::CServiceTbl()
{
	m_nDeleteTime = 300; //如果5分内服务没有更新则删除
}

CServiceTbl::~CServiceTbl()
{
}

bool CServiceTbl::Insert(S_SERVICE_ROUTE rt)
{
	int id;
	bool bRet;
	//通过主键查找，不存在则增加
	CBF_PMutex pp(&m_mutex);
	if (!m_pkey.Find(rt.nIndex, rt.nNodeId, rt.cNodePrivateId, rt.nSvrMainId, rt.cSvrPrivateId, rt.nFuncNo))
	{
		if (!(rt.nIndex & 0x80000000u))
			rt.nUpdateTime = time(NULL);
		m_queryCache.clear();
		id = m_table.Add(rt); //增加到表
		m_pkey.Add(
		    id, rt.nIndex, rt.nNodeId, rt.cNodePrivateId, rt.nSvrMainId, rt.cSvrPrivateId, rt.nFuncNo); //增加主键
		m_index_drebindex.Add(id, rt.nIndex); //dreb连接序号的索引，服务路由时根据此索引先删除再增加
		m_index_func.Add(id, rt.nFuncNo); //增加索引,通过功能号查找路由时使用
		m_index_svr.Add(id, rt.nSvrMainId); //通过服务查找路由时使用
		m_index_svrpri.Add(id, rt.nSvrMainId, rt.cSvrPrivateId); //通过服务查找路由时使用
		m_index_route.Add(id, rt.nNodeId, rt.cNodePrivateId, rt.nSvrMainId, rt.cSvrPrivateId);
		m_index_indexroute.Add(id, rt.nIndex, rt.nNodeId, rt.cNodePrivateId, rt.nSvrMainId, rt.cSvrPrivateId);
		m_index_funcsvr.Add(id, rt.nFuncNo, rt.nSvrMainId);
		m_index_drebfuncsvr.Add(id, rt.nNodeId, rt.nFuncNo, rt.nSvrMainId);
		return true;
	}
	m_pLog->LogMp(LOG_ERROR,
	              __FILE__,
	              __LINE__,
	              "交易路由 node[%d %d] svr[%d %d] txcode[%d] 已存在",
	              rt.nNodeId,
	              rt.cNodePrivateId,
	              rt.nSvrMainId,
	              rt.cSvrPrivateId,
	              rt.nFuncNo);
	return false;
}

bool CServiceTbl::SelectByFunc(unsigned int func, std::vector<S_SERVICE_ROUTE> &rt)
{
	CInt iset;
	CInt delset;
	CBF_PMutex pp(&m_mutex);
	if (!m_index_func.Select(iset, func))
	{
		return false;
	}
	int id;
	bool bRet;
	bRet = iset.First(id);
	while (bRet)
	{
		if (time(NULL) - m_table.m_table[id].nUpdateTime > m_nDeleteTime && m_table.m_table[id].nStep > 0) //超时
		{
			delset.Add(id);
			bRet = iset.Next(id);
			continue;
		}
		rt.push_back(m_table.m_table[id]);
		bRet = iset.Next(id);
	}
	bRet = delset.First(id);
	while (bRet)
	{
		DeleteById(id);
		bRet = delset.Next(id);
	}
	return !rt.empty();
}
bool CServiceTbl::SelectByFunc(unsigned int func, std::vector<S_SERVICE_ROUTE *> &rt)
{
	CBF_PMutex guard(&m_mutex);
	QueryKey key = {0, func, 0, 0};
	return SelectBest(key, rt);
}
bool CServiceTbl::Update(S_SERVICE_ROUTE rt)
{
	int id;
	CBF_PMutex pp(&m_mutex);
	if (!m_pkey.Select(id, rt.nIndex, rt.nNodeId, rt.cNodePrivateId, rt.nSvrMainId, rt.cSvrPrivateId, rt.nFuncNo))
	{
		return false;
	}
	//	CBF_PMutex pp(&m_mutex);
	//	m_table.m_table[id].nNodeId = rt.nNodeId;
	//	m_table.m_table[id].cSvrPrivateId = rt.cSvrPrivateId;
	//	m_table.m_table[id].nFuncNo = rt.nFuncNo;
	//	m_table.m_table[id].nIndex = rt.nIndex;
	//	m_table.m_table[id].cNodePrivateId = rt.cNodePrivateId;
	if (m_table.m_table[id].nStep != rt.nStep || m_table.m_table[id].nbandwidth != rt.nbandwidth)
		m_queryCache.clear();
	m_table.m_table[id].nbandwidth = rt.nbandwidth;
	m_table.m_table[id].nStep = rt.nStep;
	//	m_table.m_table[id].nSvrMainId = rt.nSvrMainId;
	m_table.m_table[id].nUpdateTime = (rt.nIndex & 0x80000000u) ? rt.nUpdateTime : (unsigned int)time(NULL);
	return true;
}

bool CServiceTbl::Delete(int index, int nodeid, int nodeprivated, int svrid, int privateid, unsigned int func)
{
	int id;
	CBF_PMutex pp(&m_mutex);
	if (!m_pkey.Select(id, index, nodeid, nodeprivated, svrid, privateid, func))
	{
		return false;
	}
	CInt iset;
	iset.Add(id);
	m_pkey.Delete(index, nodeid, nodeprivated, svrid, privateid, func);
	m_index_func.Delete(iset, func);
	m_index_drebindex.Delete(iset, m_table.m_table[id].nIndex);
	m_index_svr.Delete(iset, svrid);
	m_index_svrpri.Delete(iset, svrid, privateid);
	m_index_route.Delete(iset, nodeid, nodeprivated, svrid, privateid);
	m_index_indexroute.Delete(iset, m_table.m_table[id].nIndex, nodeid, nodeprivated, svrid, privateid);
	m_index_funcsvr.Delete(iset, func, svrid);
	m_index_drebfuncsvr.Delete(iset, nodeid, func, svrid);
	m_table.Delete(id);
	return true;
}

bool CServiceTbl::SelectByPk(
    int index, int nodeid, int nodeprivated, int svrid, int privateid, unsigned int func, S_SERVICE_ROUTE &rt)
{
	int id;
	CBF_PMutex pp(&m_mutex);
	if (!m_pkey.Select(id, index, nodeid, nodeprivated, svrid, privateid, func))
	{
		return false;
	}
	rt = m_table.m_table[id];
	return true;
}
S_SERVICE_ROUTE *CServiceTbl::SelectByPk(
    int index, int nodeid, int nodeprivated, int svrid, int privateid, unsigned int func)
{
	int id;
	CBF_PMutex pp(&m_mutex);
	if (!m_pkey.Select(id, index, nodeid, nodeprivated, svrid, privateid, func))
	{
		return NULL;
	}
	return &(m_table.m_table[id]);
}
bool CServiceTbl::Select(std::vector<S_SERVICE_ROUTE *> &rtlist)
{
	int id;
	CBF_PMutex pp(&m_mutex);
	bool bret = m_pkey.First(id);
	if (!bret)
	{
		return false;
	}
	while (bret)
	{
		rtlist.push_back(&(m_table.m_table[id]));
		bret = m_pkey.Next(id);
	}
	return true;
}

bool CServiceTbl::SelectBySvr(int svr, std::vector<S_SERVICE_ROUTE> &rtlist)
{
	CInt iset;
	CInt delset;
	CBF_PMutex pp(&m_mutex);
	if (!m_index_svr.Select(iset, svr))
	{
		return false;
	}
	int id;
	unsigned int j;
	bool bRet;
	bool isfind = false;
	bRet = iset.First(id);
	while (bRet)
	{
		if (time(NULL) - m_table.m_table[id].nUpdateTime > m_nDeleteTime && m_table.m_table[id].nStep > 0) //超时
		{
			delset.Add(id);
			bRet = iset.Next(id);
			continue;
		}
		isfind = false;
		for (j = 0; j < rtlist.size(); j++)
		{
			if (rtlist[j].cSvrPrivateId == m_table.m_table[id].cSvrPrivateId &&
			    rtlist[j].nNodeId == m_table.m_table[id].nNodeId &&
			    rtlist[j].cNodePrivateId == m_table.m_table[id].cNodePrivateId) //私有号DREB也相同，过滤掉
			{
				isfind = true;
				break;
			}
		}
		if (!isfind)
		{
			rtlist.push_back(m_table.m_table[id]); //放进去的是不同的服务
		}
		bRet = iset.Next(id);
	}
	bRet = delset.First(id);
	while (bRet)
	{
		DeleteById(id);
		bRet = delset.Next(id);
	}
	return !rtlist.empty();
}

bool CServiceTbl::SelectBySvr(int svr, std::vector<S_SERVICE_ROUTE *> &rtlist)
{
	CBF_PMutex guard(&m_mutex);
	QueryKey key = {1, (unsigned int)svr, 0, 0};
	return SelectBest(key, rtlist);
}
bool CServiceTbl::SelectBySvr(int svr, int privatesvr, std::vector<S_SERVICE_ROUTE> &rtlist)
{
	CInt iset;
	CInt delset;
	CBF_PMutex pp(&m_mutex);
	if (!m_index_svrpri.Select(iset, svr, privatesvr))
	{
		return false;
	}
	int id;
	unsigned int j;
	bool bRet;
	bool isfind = false;
	bRet = iset.First(id);
	while (bRet)
	{
		if (time(NULL) - m_table.m_table[id].nUpdateTime > m_nDeleteTime && m_table.m_table[id].nStep > 0) //超时
		{
			delset.Add(id);
			bRet = iset.Next(id);
			continue;
		}
		isfind = false;
		for (j = 0; j < rtlist.size(); j++)
		{
			if (rtlist[j].cSvrPrivateId == m_table.m_table[id].cSvrPrivateId &&
			    rtlist[j].nNodeId == m_table.m_table[id].nNodeId &&
			    rtlist[j].cNodePrivateId == m_table.m_table[id].cNodePrivateId) //私有号DREB也相同，过滤掉
			{
				isfind = true;
				break;
			}
		}
		if (!isfind)
		{
			rtlist.push_back(m_table.m_table[id]); //放进去的是不同的服务
		}
		bRet = iset.Next(id);
	}
	bRet = delset.First(id);
	while (bRet)
	{
		DeleteById(id);
		bRet = delset.Next(id);
	}
	return !rtlist.empty();
}
bool CServiceTbl::SelectBySvr(int svr, int privatesvr, std::vector<S_SERVICE_ROUTE *> &rtlist)
{
	CBF_PMutex guard(&m_mutex);
	QueryKey key = {2, (unsigned int)svr, (unsigned int)privatesvr, 0};
	return SelectBest(key, rtlist);
}
bool CServiceTbl::SelectByFuncSvr(int func, int svr, std::vector<S_SERVICE_ROUTE *> &rtlist)
{
	CBF_PMutex guard(&m_mutex);
	QueryKey key = {3, (unsigned int)func, (unsigned int)svr, 0};
	return SelectBest(key, rtlist);
}
bool CServiceTbl::SelectByDrebFuncSvr(int drebid, int func, int svr, std::vector<S_SERVICE_ROUTE *> &rtlist)
{
	CBF_PMutex guard(&m_mutex);
	QueryKey key = {4, (unsigned int)drebid, (unsigned int)func, (unsigned int)svr};
	return SelectBest(key, rtlist);
}
bool CServiceTbl::GetAllServiceOrderDrebSvr(std::vector<S_SERVICE_ROUTE *> &rtlist)
{
	bool bRet;
	int id;
	CBF_PMutex pp(&m_mutex);
	bRet = m_index_indexroute.First(id);
	while (bRet)
	{
		rtlist.push_back(&(m_table.m_table[id]));
		bRet = m_index_indexroute.Next(id);
	}

	return true;
}
bool CServiceTbl::DeleteByIndex(int drebindex)
{
	CInt iset;
	CBF_PMutex pp(&m_mutex);
	if (!m_index_drebindex.Select(iset, drebindex))
	{
		return true;
	}
	int id;
	bool bRet = iset.First(id);
	while (bRet)
	{
		if (drebindex == m_table.m_table[id].nIndex)
		{
			DeleteById(id);
		}
		// 		else
		// 		{
		// 			m_pLog->LogMp(LOG_ERROR,__FILE__,__LINE__,"根据index删除，找到非index %d %d",drebindex,m_table.m_table[id].nIndex);
		// 		}

		bRet = iset.Next(id);
	}
	return true;
}

bool CServiceTbl::UnRegisterSvr(int nodeid, int nodeprivated, int svrid, int privateid)
{
	CInt iset;
	CBF_PMutex pp(&m_mutex);
	if (!m_index_route.Select(iset, nodeid, nodeprivated, svrid, privateid))
	{
		return false;
	}
	int id;
	bool bRet = iset.First(id);
	CInt delset;
	while (bRet)
	{
		//步进为0的为本地的服务
		//		if (m_table.m_table[id].nIndex == 0)
		if (m_table.m_table[id].nStep == 0)
		{
			delset.Add(id);
		}
		bRet = iset.Next(id);
	}
	bRet = delset.First(id);
	while (bRet)
	{
		DeleteById(id);
		bRet = delset.Next(id);
	}
	return true;
}

bool CServiceTbl::GetRouteServiceByIndex(int drebid, int privateid, int index, std::vector<S_SERVICE_ROUTE> &rtlist)
{
	bool bRet;
	int id;
	CInt iset;
	CInt delset;
	CBF_PMutex pp(&m_mutex);
	bRet = m_pkey.First(id);
	while (bRet)
	{
		if (time(NULL) - m_table.m_table[id].nUpdateTime > m_nDeleteTime && m_table.m_table[id].nStep > 0) //超时
		{
			delset.Add(id);
		}
		else
		{
			//只有当连接索引不相同的才需要发送路由
			if (m_table.m_table[id].nIndex != index) //dreb连接相同不用取出
			{
				if (m_table.m_table[id].nNodeId == drebid && m_table.m_table[id].cNodePrivateId == privateid)
				{
					//dreb相同，不用放入，防止重复循环
				}
				else
				{
					rtlist.push_back(m_table.m_table[id]);
				}
			}
		}
		bRet = m_pkey.Next(id);
	}
	bRet = delset.First(id);
	while (bRet)
	{
		DeleteById(id);
		bRet = delset.Next(id);
	}
	return true;
}
bool CServiceTbl::GetRouteServiceByIndex(int drebid, int privateid, int index, std::vector<S_SERVICE_ROUTE *> &rtlist)
{
	bool bRet;
	int id;
	CInt iset;
	CInt delset;
	CBF_PMutex pp(&m_mutex);
	bRet = m_pkey.First(id);
	while (bRet)
	{
		if (time(NULL) - m_table.m_table[id].nUpdateTime > m_nDeleteTime && m_table.m_table[id].nStep > 0) //超时
		{
			delset.Add(id);
		}
		else
		{
			//只有当连接索引不相同的才需要发送路由
			if (m_table.m_table[id].nIndex != index) //dreb连接相同不用取出
			{
				if (m_table.m_table[id].nNodeId == drebid && m_table.m_table[id].cNodePrivateId == privateid)
				{
					//dreb相同，不用放入，防止重复循环
				}
				else
				{
					rtlist.push_back(&(m_table.m_table[id]));
				}
			}
		}
		bRet = m_pkey.Next(id);
	}
	bRet = delset.First(id);
	while (bRet)
	{
		DeleteById(id);
		bRet = delset.Next(id);
	}
	return true;
}
bool CServiceTbl::UpdateRouteServiceByIndex(int index)
{
	bool bRet;
	int id;
	CInt iset;
	CBF_PMutex pp(&m_mutex);
	bRet = m_pkey.First(id);
	while (bRet)
	{
		if (m_table.m_table[id].nIndex == index) //dreb连接相同不用取出
		{
			if (time(NULL) - m_table.m_table[id].nUpdateTime > m_nDeleteTime && m_table.m_table[id].nStep > 0) //超时
			{
				iset.Add(id);
			}
		}
		bRet = m_pkey.Next(id);
	}

	bRet = iset.First(id);
	if (!bRet)
	{
		return true;
	}
	char tmpchar[300];
	bzero(tmpchar, sizeof(tmpchar));
	std::string msg;
	msg = tmpchar;
	while (bRet)
	{
		DeleteById(id);
		sprintf(tmpchar,
		        " id[%d] pid[%d] svrid[%d] svrpid[%d] txcode[%d] step[%d] ",
		        m_table.m_table[id].nNodeId,
		        m_table.m_table[id].cNodePrivateId,
		        m_table.m_table[id].nSvrMainId,
		        m_table.m_table[id].cSvrPrivateId,
		        m_table.m_table[id].nFuncNo,
		        m_table.m_table[id].nStep);
		msg = msg + tmpchar;
		bRet = iset.Next(id);
	}
	if (msg.length() > 1 && msg.length() < LOG_BUFFERSIZE)
	{
		m_pLog->LogMp(LOG_DEBUG, __FILE__, __LINE__, "服务超时，删除index=%d 的路由:%s", index, msg.c_str());
	}
	return true;
}

bool CServiceTbl::DeleteById(int rowid)
{
	m_queryCache.clear();
	CInt iset;
	iset.Add(rowid);
	m_pkey.Delete(m_table.m_table[rowid].nIndex,
	              m_table.m_table[rowid].nNodeId,
	              m_table.m_table[rowid].cNodePrivateId,
	              m_table.m_table[rowid].nSvrMainId,
	              m_table.m_table[rowid].cSvrPrivateId,
	              m_table.m_table[rowid].nFuncNo);
	m_index_func.Delete(iset, m_table.m_table[rowid].nFuncNo);
	m_index_drebindex.Delete(iset, m_table.m_table[rowid].nIndex);
	m_index_svr.Delete(iset, m_table.m_table[rowid].nSvrMainId);
	m_index_svrpri.Delete(iset, m_table.m_table[rowid].nSvrMainId, m_table.m_table[rowid].cSvrPrivateId);
	m_index_route.Delete(iset,
	                     m_table.m_table[rowid].nNodeId,
	                     m_table.m_table[rowid].cNodePrivateId,
	                     m_table.m_table[rowid].nSvrMainId,
	                     m_table.m_table[rowid].cSvrPrivateId);
	m_index_indexroute.Delete(iset,
	                          m_table.m_table[rowid].nIndex,
	                          m_table.m_table[rowid].nNodeId,
	                          m_table.m_table[rowid].cNodePrivateId,
	                          m_table.m_table[rowid].nSvrMainId,
	                          m_table.m_table[rowid].cSvrPrivateId);
	m_index_funcsvr.Delete(iset, m_table.m_table[rowid].nFuncNo, m_table.m_table[rowid].nSvrMainId);
	m_index_drebfuncsvr.Delete(
	    iset, m_table.m_table[rowid].nNodeId, m_table.m_table[rowid].nFuncNo, m_table.m_table[rowid].nSvrMainId);
	m_table.Delete(rowid);
	return true;
}

CSubscribeTbl::CSubscribeTbl()
{
}
CSubscribeTbl::~CSubscribeTbl()
{
}
void CSubscribeTbl::Subscribe(unsigned int nIndex,
                              std::vector<unsigned int> &funclist,
                              unsigned int nSvrMainId,
                              char cSvrPrivateId)
{
	if (funclist.size() == 0)
	{
		return UnSubscribe(nIndex);
	}
	int rid;
	S_SUBSCRIBE info;
	CBF_PMutex pp(&m_mutex);
	for (int i = 0; i < funclist.size(); i++)
	{
		if (!m_key.Find(nIndex, funclist[i]))
		{
			info.nIndex = nIndex;
			info.nFuncNo = funclist[i];
			info.nSvrMainId = nSvrMainId;
			info.cSvrPrivateId = cSvrPrivateId;
			info.nUpdateTime = time(NULL);
			rid = m_table.Add(info);
			m_key.Add(rid, m_table.m_table[rid].nIndex, m_table.m_table[rid].nFuncNo);
			m_indexFunc.Add(rid, m_table.m_table[rid].nFuncNo);
			m_indexindex.Add(rid, m_table.m_table[rid].nIndex);
		}
	}
}
//取消订阅
void CSubscribeTbl::UnSubscribe(unsigned int nIndex)
{
	CBF_PMutex pp(&m_mutex);
	CInt iset;
	if (m_indexindex.Select(iset, nIndex))
	{
		return;
	}
	//m_indexindex.Delete(iset);
	//m_indexFunc.Delete(iset);
	//m_key.Delete(iset);
	int rid;
	int bret = iset.First(rid);
	while (bret)
	{
		m_key.Delete(m_table.m_table[rid].nIndex, m_table.m_table[rid].nFuncNo);
		m_indexindex.Delete(iset, m_table.m_table[rid].nIndex);
		m_indexFunc.Delete(iset, m_table.m_table[rid].nFuncNo);
		m_table.Delete(rid);
		bret = iset.Next(rid);
	}
	return;
}

bool CSubscribeTbl::GetIndex(unsigned int nFunc, std::vector<S_SUBSCRIBE> &indexlist)
{
	CInt iset;
	CBF_PMutex pp(&m_mutex);
	if (!m_indexFunc.Select(iset, nFunc))
	{
		return false;
	}
	int rid;
	S_SUBSCRIBE data;
	bool bret = iset.First(rid);
	while (bret)
	{
		data.cSvrPrivateId = m_table.m_table[rid].cSvrPrivateId;
		data.nFuncNo = m_table.m_table[rid].nFuncNo;
		data.nIndex = m_table.m_table[rid].nIndex;
		data.nSvrMainId = m_table.m_table[rid].nSvrMainId;
		data.nUpdateTime = m_table.m_table[rid].nUpdateTime;
		indexlist.push_back(data);
		bret = iset.Next(rid);
	}
	return true;
}

// 按索引获得候选，过滤到期远端项，先比跳数再比带宽；同一服务实例/路径不能因功能数多而获得额外权重。
bool CServiceTbl::SelectBest(const QueryKey &key, std::vector<S_SERVICE_ROUTE *> &routes)
{
	const time_t now = time(NULL);
	std::map<QueryKey, QueryResult>::iterator cached = m_queryCache.find(key);
	if (cached != m_queryCache.end() && now < cached->second.validUntil)
	{
		routes = cached->second.routes;
		return !routes.empty();
	}
	CInt ids;
	bool found = false;
	switch (key.kind)
	{
	case 0:
		found = m_index_func.Select(ids, key.a);
		break;
	case 1:
		found = m_index_svr.Select(ids, key.a);
		break;
	case 2:
		found = m_index_svrpri.Select(ids, key.a, key.b);
		break;
	case 3:
		found = m_index_funcsvr.Select(ids, key.a, key.b);
		break;
	case 4:
		found = m_index_drebfuncsvr.Select(ids, key.a, key.b, key.c);
		break;
	}
	routes.clear();
	if (!found)
		return false;
	unsigned int minStep = ~0u, maxBandwidth = 0;
	QueryResult result = {};
	result.validUntil = now + m_nDeleteTime + 1;
	// One provider/path must not be weighted by its number of functions.
	std::set<std::array<unsigned int, 5>> selected;
	std::vector<int> expired;
	int id;
	for (bool more = ids.First(id); more; more = ids.Next(id))
	{
		S_SERVICE_ROUTE &row = m_table.m_table[id];
		if (row.nStep > 0)
		{
			const time_t expires = (time_t)row.nUpdateTime + m_nDeleteTime + 1;
			if (now >= expires)
			{
				expired.push_back(id);
				continue;
			}
			if (expires < result.validUntil)
				result.validUntil = expires;
		}
		if (row.nStep < minStep || (row.nStep == minStep && row.nbandwidth > maxBandwidth))
		{
			minStep = row.nStep;
			maxBandwidth = row.nbandwidth;
			result.routes.clear();
			selected.clear();
		}
		if (row.nStep != minStep || row.nbandwidth != maxBandwidth)
			continue;
		const std::array<unsigned int, 5> identity = {{row.nNodeId,
		                                               (unsigned char)row.cNodePrivateId,
		                                               row.nSvrMainId,
		                                               (unsigned char)row.cSvrPrivateId,
		                                               row.nIndex}};
		if (selected.insert(identity).second)
			result.routes.push_back(&row);
	}
	for (size_t i = 0; i < expired.size(); ++i)
		DeleteById(expired[i]);
	routes = result.routes;
	if (routes.empty())
		return false;
	if (m_queryCache.size() >= 4096)
		m_queryCache.clear();
	m_queryCache[key] = result;
	return true;
}

bool CServiceTbl::Upsert(S_SERVICE_ROUTE route)
{
	if (Update(route))
		return true;
	return Insert(route);
}

// 续租只更新签发时间，不逐条重建相同功能集合；原缓存到期后自然重新查询。
void CServiceTbl::RefreshByIndex(int index, unsigned issued)
{
	CBF_PMutex lock(&m_mutex);
	CInt ids;
	if (!m_index_drebindex.Select(ids, index))
		return;
	int id;
	for (bool more = ids.First(id); more; more = ids.Next(id))
		m_table.m_table[id].nUpdateTime = issued;
}

// 调用方必须先完成快照校验；在单线程消息处理期间提交，避免分片到一半就删除旧功能。
// 此函数不提供跨线程事务或失败回滚；不能据此假设任意并发读都具有原子快照语义。
bool CServiceTbl::ReplaceByIndex(int index, const std::vector<S_SERVICE_ROUTE> &routes, bool *changed)
{
	bool dirty = false;
	// A validated snapshot is committed without yielding the message loop.
	std::set<std::array<unsigned int, 5>> present;
	for (size_t i = 0; i < routes.size(); ++i)
	{
		if (routes[i].nIndex != (unsigned int)index || routes[i].nStep == 0)
			return false;
		present.insert({{routes[i].nNodeId,
		                 (unsigned char)routes[i].cNodePrivateId,
		                 routes[i].nSvrMainId,
		                 (unsigned char)routes[i].cSvrPrivateId,
		                 routes[i].nFuncNo}});
	}
	CInt ids;
	std::vector<int> removed;
	if (m_index_drebindex.Select(ids, index))
	{
		int id;
		for (bool more = ids.First(id); more; more = ids.Next(id))
		{
			const S_SERVICE_ROUTE &row = m_table.m_table[id];
			const std::array<unsigned int, 5> identity = {{row.nNodeId,
			                                               (unsigned char)row.cNodePrivateId,
			                                               row.nSvrMainId,
			                                               (unsigned char)row.cSvrPrivateId,
			                                               row.nFuncNo}};
			if (row.nStep > 0 && present.find(identity) == present.end())
				removed.push_back(id);
		}
	}
	dirty = !removed.empty();
	for (size_t i = 0; i < removed.size(); ++i)
		DeleteById(removed[i]);
	for (size_t i = 0; i < routes.size(); ++i)
	{
		const S_SERVICE_ROUTE &row = routes[i];
		S_SERVICE_ROUTE old;
		if (!SelectByPk(
		        row.nIndex, row.nNodeId, row.cNodePrivateId, row.nSvrMainId, row.cSvrPrivateId, row.nFuncNo, old) ||
		    old.nStep != row.nStep || old.nbandwidth != row.nbandwidth)
			dirty = true;
		if (!Upsert(row))
			return false;
	}
	if (changed)
		*changed = dirty;
	return true;
}

// The forwarding path returns one row directly; monitoring APIs can still request vectors.
// 热点转发直接取一个缓存候选，避免每个请求复制整个候选 vector；游标只在最终选择时推进。
bool CServiceTbl::PickBest(const QueryKey &key, S_SERVICE_ROUTE &route)
{
	auto found = m_queryCache.find(key);
	if (found == m_queryCache.end() || time(NULL) >= found->second.validUntil)
	{
		std::vector<S_SERVICE_ROUTE *> scratch;
		if (!SelectBest(key, scratch))
			return false;
		found = m_queryCache.find(key);
	}
	QueryResult &result = found->second;
	route = *result.routes[result.cursor++ % result.routes.size()];
	return true;
}

bool CServiceTbl::Resolve(unsigned int func, unsigned int svr, int privateid, S_SERVICE_ROUTE &route)
{
	CBF_PMutex lock(&m_mutex);
	if (svr && privateid)
		return PickBest(QueryKey{2, svr, (unsigned int)privateid, 0}, route);
	if (svr && func)
	{
		if (PickBest(QueryKey{3, func, svr, 0}, route))
			return true;
		return PickBest(QueryKey{1, svr, 0, 0}, route);
	}
	if (svr)
		return PickBest(QueryKey{1, svr, 0, 0}, route);
	return PickBest(QueryKey{0, func, 0, 0}, route);
}
