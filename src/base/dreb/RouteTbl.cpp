// 路由更新使用完整键区分来源；修改或删除记录时必须同时维护索引，不能仅改表数据。

// RouteTbl.cpp: implementation of the CRouteTbl class.
//
//////////////////////////////////////////////////////////////////////

#include "RouteTbl.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CRouteTbl::CRouteTbl()
{
}

CRouteTbl::~CRouteTbl()
{
}

bool CRouteTbl::Insert(S_DREB_ROUTE rt)
{
	int id;
	//通过主键查找，不存在则增加
	CBF_PMutex pp(&m_mutex);
	if (!m_pkey.Find(rt.nNodeId, rt.cNodePrivateId, rt.nIndex, rt.nStep))
	{
		id = m_table.Add(rt); //增加到表
		m_pkey.Add(id, rt.nNodeId, rt.cNodePrivateId, rt.nIndex, rt.nStep); //增加主键
		m_index_node.Add(id, rt.nNodeId); //增加索引
		m_index_index.Add(id, rt.nIndex); //增加索引
		m_index_private.Add(id, rt.nNodeId, rt.cNodePrivateId); //增加索引
		return true;
	}
	return false;
}

bool CRouteTbl::Update(S_DREB_ROUTE rt)
{
	int id;
	CBF_PMutex pp(&m_mutex);
	if (!m_pkey.Select(id, rt.nNodeId, rt.cNodePrivateId, rt.nIndex, rt.nStep))
	{
		return false;
	}
	m_table.m_table[id] = rt;
	return true;
}

bool CRouteTbl::DeleteByPk(S_DREB_ROUTE rt)
{
	int id;

	CBF_PMutex pp(&m_mutex);
	if (!m_pkey.Select(id, rt.nNodeId, rt.cNodePrivateId, rt.nIndex, rt.nStep))
	{
		return false;
	}
	CInt iset;
	iset.Add(id);
	m_pkey.Delete(rt.nNodeId, rt.cNodePrivateId, rt.nIndex, rt.nStep);
	m_index_node.Delete(iset, rt.nNodeId);
	m_index_index.Delete(iset, rt.nIndex);
	m_index_private.Delete(iset, rt.nNodeId, rt.cNodePrivateId);
	m_table.Delete(id);
	return true;
}

bool CRouteTbl::DeleteByIndex(int index)
{
	CInt iset;
	CBF_PMutex pp(&m_mutex);
	if (!m_index_index.Select(iset, index))
	{
		return false;
	}
	m_index_index.Delete(iset, index);
	int id;
	bool bret;
	bret = iset.First(id);
	while (bret)
	{
		m_pkey.Delete(m_table.m_table[id].nNodeId,
		              m_table.m_table[id].cNodePrivateId,
		              m_table.m_table[id].nIndex,
		              m_table.m_table[id].nStep);
		m_index_node.Delete(iset, m_table.m_table[id].nNodeId);
		m_index_private.Delete(iset, m_table.m_table[id].nNodeId, m_table.m_table[id].cNodePrivateId);
		m_table.Delete(id);
		bret = iset.Next(id);
	}
	return true;
}

bool CRouteTbl::SelectByNode(int nodeid, std::vector<S_DREB_ROUTE *> &rt)
{
	CBF_PMutex guard(&m_mutex);
	CInt ids;
	rt.clear();
	if (!m_index_node.Select(ids, nodeid))
		return false;
	int id;
	for (bool more = ids.First(id); more; more = ids.Next(id))
		rt.push_back(&m_table.m_table[id]);
	return !rt.empty();
}

bool CRouteTbl::SelectByIndex(int index, std::vector<S_DREB_ROUTE *> &rt)
{
	CInt iset;
	CBF_PMutex pp(&m_mutex);
	if (!m_index_index.Select(iset, index))
	{
		return false;
	}
	int id;
	bool bRet;
	bRet = iset.First(id);
	while (bRet)
	{
		rt.push_back(&(m_table.m_table[id]));
		bRet = iset.Next(id);
	}
	return true;
}

bool CRouteTbl::SelectByPrivateNode(int nodeid, int privateid, std::vector<S_DREB_ROUTE *> &rt)
{
	CBF_PMutex guard(&m_mutex);
	CInt ids;
	rt.clear();
	if (!m_index_private.Select(ids, nodeid, privateid))
		return false;
	int id;
	for (bool more = ids.First(id); more; more = ids.Next(id))
		rt.push_back(&m_table.m_table[id]);
	return !rt.empty();
}

bool CRouteTbl::UpdateRoute(S_DREB_ROUTE rt)
{
	CInt ids;
	int oldId = -1, id;
	if (m_index_private.Select(ids, rt.nNodeId, rt.cNodePrivateId))
	{
		for (bool more = ids.First(id); more; more = ids.Next(id))
		{
			if (m_table.m_table[id].nIndex == rt.nIndex)
			{
				oldId = id;
				break;
			}
		}
	}
	if (oldId >= 0)
	{
		S_DREB_ROUTE old = m_table.m_table[oldId];
		if (old.nStep == rt.nStep)
			return Update(rt);
		DeleteByPk(old);
	}
	return Insert(rt);
}

bool CRouteTbl::GetRouteByIndex(int index, std::vector<S_DREB_ROUTE *> &rtlist)
{
	CBF_PMutex guard(&m_mutex);
	int id;
	for (bool more = m_pkey.First(id); more; more = m_pkey.Next(id))
	{
		if (m_table.m_table[id].nIndex != index)
			rtlist.push_back(&m_table.m_table[id]);
	}
	return !rtlist.empty();
}

bool CRouteTbl::SelectById(std::vector<S_DREB_ROUTE *> &rtlist)
{
	int id;
	CBF_PMutex pp(&m_mutex);
	bool bret = m_index_private.First(id);
	if (!bret)
	{
		return false;
	}
	while (bret)
	{
		rtlist.push_back(&(m_table.m_table[id]));
		bret = m_index_private.Next(id);
	}
	return true;
}
