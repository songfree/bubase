// 内存目录与选路模块：CMemDB 将多张索引表组合成消息处理线程使用的查询接口。
// 本文件只维护登记信息、选择目标/下一跳；报文解析、socket 收发及 V2 报文封装由调用模块完成。
//
// 五类数据的分工：
//   m_svrTbl：连接在本节点上的服务实例，以及断线保留期间的发送队列。
//   m_drebTbl：本节点和直连总线节点；本节点 nStep=0，正常直连节点 nStep=1。
//   m_routeTbl：从邻居学习到的间接节点路由，nIndex 表示到达目的节点所用的第一条连接。
//   m_serviceTbl：本地及远端的“节点 + 服务实例 + 功能号”目录，也承接 V2 服务投影。
//   m_subscribe：广播订阅关系；本文件没有展开其增删，消息处理模块直接使用该成员。
//
// 两阶段寻址：
//   ResolveService 先确定提供服务的节点与服务实例，SelectForwardRoute 再确定该节点的下一跳。
//   节点/服务身份是最终目的地，连接 nIndex 是本次转发出口，二者不能互相代替。
//   V2 服务投影行的高位 nIndex 用来标识源节点目录，不是 socket 下标，发送前须解析实际路径。
//
// 缓存与数据生存期：
//   本类 m_forwardCache 仅缓存旧式节点选路的值副本，包括空结果；目录/连接变化时整体失效。
//   服务查询缓存由 CServiceTbl 管理，V2 图和路径缓存由 Engine 管理，三者各有维护入口。
//   返回“表内指针”的接口只借出记录，调用方不得 delete，也不能跨删表、替换目录等操作保存指针。
//   返回结构体副本也不转移其中 pSendQueue 的所有权；队列仍由相关连接/表的资源管理流程维护。
//   多数 vector 输出接口向已有容器追加，不负责清空；通常应传入新建的空容器。
//
// 并发约定：本类未给组合操作及轮询游标加锁，由所属消息处理流程保证访问串行化。
// 启用 V2 时，目录与 Engine 应在同一事件循环中更新；查询成功仅表示选到了记录，不代表发送完成。
// 服务选择与节点下一跳选择分离：入口固定逻辑服务目标，中继仅按目标节点转发。
// 路由缓存依赖表更新和连接变更时的失效操作；不要将表内指针跨越删除或重建过程保存。

// MemDB.cpp: implementation of the CMemDB class.
//
//////////////////////////////////////////////////////////////////////

#include "MemDB.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

namespace
{
// 节点路由的可用性筛选：排除已标记断线的行。
// 这里只检查目录标志，不查询 SocketMgr，也不检测物理连接是否仍然存活。
bool RouteIsUsable(const S_DREB_ROUTE *route)
{
	return !route->bIsClose;
}
// 服务行没有 bIsClose 字段，此重载不再进行连接状态检查。
// 服务行的超时淘汰及最优候选筛选由 CServiceTbl 查询完成，本函数不验证实际发送出口。
bool RouteIsUsable(const S_SERVICE_ROUTE *)
{
	return true;
}
// 在未必已排序的候选中，先取最小 nStep，再取该距离下的最大 nbandwidth。
// 第一遍统计同等最优行数，第二遍按 cursor 取其中一行，实现无排序的两遍扫描。
// 返回 routes.size() 表示无可用候选；cursor 为值参数，其递增由调用方负责。
// 输入指针应在本次扫描期间保持有效；本函数不保存指针、不修改记录。
template <class Route> size_t BestRouteIndex(const std::vector<Route *> &routes, unsigned int cursor)
{
	unsigned int minStep = ~0u, bandwidth = 0;
	size_t count = 0;
	// 第一遍仅统计当前最优等级；发现更短路径或同距离更大带宽时，旧等级计数作废。
	for (size_t i = 0; i < routes.size(); ++i)
	{
		const Route *row = routes[i];
		if (!RouteIsUsable(row))
			continue;
		if (row->nStep < minStep || (row->nStep == minStep && row->nbandwidth > bandwidth))
		{
			minStep = row->nStep;
			bandwidth = row->nbandwidth;
			count = 0;
		}
		if (row->nStep == minStep && row->nbandwidth == bandwidth)
			++count;
	}
	// 空集合或全为关闭节点时返回越界哨兵，由调用方转成 false。
	if (!count)
		return routes.size();
	// 只在同等最优候选中分摊，不会为了轮询而退选较长或较低带宽的路径。
	size_t selected = cursor % count;
	for (size_t i = 0; i < routes.size(); ++i)
	{
		const Route *row = routes[i];
		if (RouteIsUsable(row) && row->nStep == minStep && row->nbandwidth == bandwidth)
			if (selected-- == 0)
				return i;
	}
	return routes.size();
}
}

// 建立默认超时与轮询状态，不在构造阶段登记本节点或分配连接队列。
// 使用前由外部设置 m_pLog、m_pRes，并调用 SetPara/SetLocalDrebInfo 完成配置。
CMemDB::CMemDB()
{
	m_routeCursor = 0;
	m_pRes = NULL;
	m_nDeleteTime = 300; //5分钟
	m_nServiceDeleteTime = 60;
	memset(&m_pLocalDreb, 0, sizeof(S_DREB_ROUTE));

	m_pLog = NULL;
}

// 析构时只清空借用的日志指针，成员表随后按自身析构规则清理其资源。
// 本类不拥有 CGlobalVar 和日志对象，不能在这里删除这些共享对象。
CMemDB::~CMemDB()
{
	m_pLog = NULL;
}

// 设置保留时间，单位均为秒：svrtime 用于断线服务/直连总线的重连保留判断；
// servicetime 用于远端服务功能目录过期，同时传给 CServiceTbl 的实际淘汰逻辑。
// 将已设置的 m_pLog 注入各表；这里没有遍历清理现存条目，也没有重置条目的时间戳。
void CMemDB::SetPara(int svrtime, int servicetime)
{
	m_nDeleteTime = svrtime;
	m_nServiceDeleteTime = servicetime;
	m_serviceTbl.m_nDeleteTime = servicetime;
	m_drebTbl.m_pLog = m_pLog;
	m_svrTbl.m_pLog = m_pLog;
	m_serviceTbl.m_pLog = m_pLog;
	m_routeTbl.m_pLog = m_pLog;
}
// 登记连接到本节点的服务实例，唯一身份为 (svrid, privateid)。
// 新身份创建队列；保留期内重连复用原队列，使暂存消息能在恢复连接后继续处理。
// 仍在线的相同身份被拒绝；已超保留期的身份先注销再创建新队列。
// pque 必须可写，成功路径向其返回该实例队列；调用前须已配置 m_pRes 和日志。
bool CMemDB::RegisterSvr(int svrid, int privateid, int index, CSendQueue **pque)
{
	S_SVR_ROUTE svr;
	if (!m_svrTbl.SelectPrivateid(svrid, privateid, svr))
	{
		//新注册
		svr.bIsClose = false;
		svr.cSvrPrivateId = privateid;
		svr.nCloseTime = 0;
		svr.nIndex = index;
		svr.nSvrMainId = svrid;
		// 队列上限取全局配置；pque 返回的是共享队列地址，不是新分配给调用方独占的副本。
		svr.pSendQueue = new CSendQueue();
		svr.pSendQueue->m_nMaxQueue = m_pRes->g_nMaxQueue;
		*pque = svr.pSendQueue;
		return m_svrTbl.Insert(svr);
	}
	m_pLog->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "服务[%d %d]对应的队列地址[%d]", svrid, privateid, svr.pSendQueue);
	if (!svr.bIsClose)
	{
		//已经注册
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "服务[%d %d]已注册并且未断开", svrid, privateid);
		return false;
	}
	// 重连保留判断用严格小于：到达边界即走后面的注销重建分支。
	if (time(NULL) - svr.nCloseTime < m_nDeleteTime) //关闭但未超时
	{
		svr.bIsClose = false;
		svr.nIndex = index;
		m_svrTbl.Update(svr);
		*pque = svr.pSendQueue;
		return true;
	}
	//已超时，先注销再注册
	//20150723这里不能delete，在表里没有重置，否则死掉
	// 	if (svr.pSendQueue != NULL)
	// 	{
	// 		delete svr.pSendQueue;
	// 		svr.pSendQueue = NULL;
	// 	}

	// 旧队列由服务表注销路径释放，这里不重复 delete，随后建立新的实例队列。
	m_svrTbl.UnRegister(svrid, privateid);
	//新注册
	svr.bIsClose = false;
	svr.cSvrPrivateId = privateid;
	svr.nCloseTime = 0;
	svr.nIndex = index;
	svr.nSvrMainId = svrid;
	svr.pSendQueue = new CSendQueue();
	svr.pSendQueue->m_nMaxQueue = m_pRes->g_nMaxQueue;
	*pque = svr.pSendQueue;
	m_pLog->LogMp(
	    LOG_DEBUG + 1, __FILE__, __LINE__, "新注册后服务[%d %d]对应的队列地址[%d]", svrid, privateid, svr.pSendQueue);
	return m_svrTbl.Insert(svr);
}

// 将本地服务实例置为断线：底层记录关闭时间、清零连接索引，保留实例与队列。
// 这里不撤销 m_serviceTbl 中的功能，也不执行 socket 关闭；调用方另行协调这些动作。
bool CMemDB::CloseSvr(int svrid, int privateid)
{
	//仅标记服务连接关闭，功能目录由调用方另行撤销
	return m_svrTbl.OnClose(svrid, privateid);
}

// 真正移除本地服务实例；CSvrTbl::UnRegister 同时释放该实例持有的发送队列。
// 功能目录撤销应单独调用 UnRegisterService，不能把服务连接表与功能表当成同一张表。
bool CMemDB::UnRegisterSvr(int svrid, int privateid)
{
	//注销服务连接实例及其队列，不在这里操作功能表
	return m_svrTbl.UnRegister(svrid, privateid);
}

// 按服务主号从本节点的实例中选取一个，输出为实例记录副本。
// 多实例时清除超过保留期的关闭实例，优先选择在线实例，同等实例按共享游标轮询。
// 没有在线实例时仍允许返回保留中的关闭实例，供调用方使用其离线暂存队列。
// 注意单实例快路径直接返回，未执行下面的断线/超时检查；true 不等于当前有可用连接。
bool CMemDB::SelectASvr(int svrid, S_SVR_ROUTE &svr)
{
	int id;
	std::vector<S_SVR_ROUTE> svrlist;
	std::vector<int> s_list;
	std::vector<int> c_list;
	if (!m_svrTbl.SelectBySvr(svrid, svrlist))
	{
		return false;
	}
	if (svrlist.size() < 1)
	{
		return false;
	}
	// 此快路径不检查关闭和过期，行为与下面的多实例筛选不同。
	if (svrlist.size() == 1)
	{
		svr = svrlist[0];
		return true;
	}
	//多实例时优先在线，并在同等实例之间轮询

	// svrlist 是值副本，循环中注销表内行不会使该副本数组失效；其中队列指针仍不可再用。
	for (unsigned int i = 0; i < svrlist.size(); i++)
	{
		if (svrlist[i].bIsClose && (time(NULL) - svrlist[i].nCloseTime > m_nDeleteTime))
		{
			m_svrTbl.UnRegister(svrlist[i].nSvrMainId, svrlist[i].cSvrPrivateId); //取消注册
		}
		else if (svrlist[i].bIsClose)
		{
			c_list.push_back(i); //加入关闭连接列表
		}
		else
		{
			s_list.push_back(i); //加入连接正常列表
		}
	}
	if (s_list.size() < 1 && c_list.size() < 1) //无服务
	{
		return false;
	}
	// 优先在线；只有在线列表为空时才退选保留中的关闭实例。
	if (s_list.size() == 1) //有正常一个则返回
	{
		svr = svrlist[s_list[0]];
		return true;
	}
	else if (s_list.size() > 1) //有多个在线实例则轮询取一个
	{
		// Round-robin among equivalent routes.
		// 这是递增游标取模的轮询，不是随机数；游标由本对象多处选路接口共享。
		id = m_routeCursor++ % (s_list.size());
		svr = svrlist[s_list[id]];
		return true;
	}
	else if (c_list.size() == 1) //无正常且关闭有一个，则返回
	{
		svr = svrlist[c_list[0]];
		return true;
	}
	else if (c_list.size() > 1) //无在线实例且有多个保留中的关闭实例，轮询返回
	{
		// Round-robin among equivalent routes.
		id = m_routeCursor++ % (c_list.size());
		svr = svrlist[c_list[id]];
		return true;
	}
	else
	{
		return false;
	}
}

// 按 (服务主号, 私有实例号) 精确查本地服务表。
// 关闭且超过保留期时注销并返回 false；仍在保留期的关闭实例可以返回 true。
// 调用方需要根据 bIsClose、nIndex 和发送场景决定直接发送还是进入暂存队列。
bool CMemDB::SelectSvr(int svrid, int privateid, S_SVR_ROUTE &svr)
{
	if (!m_svrTbl.SelectPrivateid(svrid, privateid, svr))
	{
		return false;
	}
	if (svr.bIsClose && (time(NULL) - svr.nCloseTime > m_nDeleteTime)) //连接关闭且超时
	{
		m_svrTbl.UnRegister(svrid, privateid);
		return false;
	}
	return true;
}

// 登记直连总线节点，以 (nodeid, privateid) 区分节点实例；bdrate 是选路使用的带宽权重。
// 新登记使用实际连接 index，nStep 固定为 1，并把发送队列通过 psque 返回。
// 在线同身份重复登记失败；断线保留期内恢复连接、更新带宽并复用原发送队列。
// 登记动作使旧式转发缓存失效并标记节点目录待发布；此处不接收远端服务目录。
bool CMemDB::RegisterDreb(int nodeid, int privateid, int index, int bdrate, CSendQueue **psque)
{
	// 即使后面因重复登记返回 false，也会先标脏并清除本地转发缓存。
	if (m_pRes)
		m_pRes->g_bNodeRouteDirty = true;
	m_forwardCache.clear();
	S_DREB_ROUTE dreb;
	if (!m_drebTbl.SelectPrivateid(nodeid, privateid, dreb))
	{
		//新注册
		dreb.bIsClose = false;
		dreb.cNodePrivateId = privateid;
		dreb.nCloseTime = 0;
		dreb.nStep = 1;
		dreb.nIndex = index;
		dreb.nNodeId = nodeid;
		dreb.nbandwidth = bdrate;
		// 与服务实例类似，直连总线也关联暂存发送队列；容量来自 m_pRes 的配置。
		dreb.pSendQueue = new CSendQueue();
		dreb.pSendQueue->m_nMaxQueue = m_pRes->g_nMaxQueue;
		*psque = dreb.pSendQueue;
		m_routeTbl.DeleteByIndex(index); //删除该index所有的总线路由
		return m_drebTbl.Insert(dreb);
	}
	if (!dreb.bIsClose)
	{
		//已经注册
		return false;
	}
	// 保留期内复用队列，只恢复有效连接与链路参数；不重放目录快照。
	if (time(NULL) - dreb.nCloseTime < m_nDeleteTime) //关闭但未超时
	{
		dreb.bIsClose = false;
		dreb.nIndex = index;
		dreb.nStep = 1;
		dreb.nbandwidth = bdrate;
		*psque = dreb.pSendQueue;
		m_drebTbl.Update(dreb);
		return true;
	}
	//已超时，先注销再注册
	m_drebTbl.UnRegister(nodeid, privateid);
	m_routeTbl.DeleteByIndex(index); //删除该index所有的路由
	//新注册
	dreb.bIsClose = false;
	dreb.cNodePrivateId = privateid;
	dreb.nCloseTime = 0;
	dreb.nStep = 1;
	dreb.nIndex = index;
	dreb.nNodeId = nodeid;
	dreb.nbandwidth = bdrate;
	dreb.pSendQueue = new CSendQueue();
	dreb.pSendQueue->m_nMaxQueue = m_pRes->g_nMaxQueue;
	*psque = dreb.pSendQueue;

	return m_drebTbl.Insert(dreb);
}

// 处理直连总线断线：清除该入口学到的间接节点路由，并使转发缓存失效。
// CDrebTbl::OnClose 保留直连记录，标记关闭、记录时间、将步数置为 100、连接索引置零。
// 此处不关闭 socket，不删除服务目录，也不直接修改 V2 邻接关系；这些由外部事件处理。
bool CMemDB::CloseDreb(int nodeid, int privateid, int index)
{
	if (m_pRes)
		m_pRes->g_bNodeRouteDirty = true;
	m_forwardCache.clear();
	m_routeTbl.DeleteByIndex(index);
	return m_drebTbl.OnClose(nodeid, privateid);
}

// 注销指定的直连节点身份，并删除经 index 学到的间接节点路由。
// 与 CloseDreb 的区别是移除直连登记行，不保留其断线状态；同时标记目录变化并清空转发缓存。
// 服务目录、订阅关系以及 socket 资源仍由相应调用流程单独处理。
bool CMemDB::UnRegisterDreb(int nodeid, int privateid, int index)
{
	if (m_pRes)
		m_pRes->g_bNodeRouteDirty = true;
	m_forwardCache.clear();
	m_routeTbl.DeleteByIndex(index);
	return m_drebTbl.UnRegister(nodeid, privateid);
}

// 写入一条间接节点路由；rt.nIndex 必须对应当前已登记的直连入口。
// 同一 (目的节点, 节点私有号, 入口) 的距离/带宽由 UpdateRoute 更新，不必然只保留较小距离。
// 本辅助接口清空转发缓存，但不设置发布标志；整批更新入口负责变更检测与发布标记。
bool CMemDB::AddRoute(S_DREB_ROUTE rt)
{
	m_forwardCache.clear();
	// 防止将没有已登记入口的路由加入间接表；此处不负责 socket 握手或身份认证。
	if (NULL == m_drebTbl.SelectByIndex(rt.nIndex))
	{
		return false;
	}
	//更新相同目的节点及入口的记录，距离增大或减小均可写入
	return m_routeTbl.UpdateRoute(rt);
}

// 按节点主号选路：privateid=0 表示不限定具体私有实例，-1 表示不排除某条入口连接。
// 统一委托 SelectForwardRoute，因此同样适用 V2 优先与旧式目录回退规则。
bool CMemDB::SelectRoute(int nodeid, S_DREB_ROUTE &dreb)
{
	return SelectForwardRoute(nodeid, 0, -1, dreb);
}

// 按节点主号及私有号选路；非零 privateid 限定具体节点实例，传 0 仍表示逻辑节点组。
// 这里不排除来路连接；转发收到的报文时，应直接调用带 excludedIndex 的统一入口。
bool CMemDB::SelectRoute(int nodeid, int privateid, S_DREB_ROUTE &dreb)
{
	return SelectForwardRoute(nodeid, privateid, -1, dreb);
}

// 从节点候选中按最小步数、最大带宽、同等条件轮询选出一条，完整复制记录。
// 每次调用都推进共享游标，即使没有选中候选；返回结果不转移其中队列指针的所有权。
bool CMemDB::GetARoute(const std::vector<S_DREB_ROUTE *> &rt, S_DREB_ROUTE &dreb)
{
	const size_t selected = BestRouteIndex(rt, m_routeCursor++);
	if (selected == rt.size())
		return false;
	dreb = *rt[selected];
	return true;
}

// 从服务候选中选择一行，再转成节点路由结果：只保留节点身份、索引、距离和带宽。
// 先清零输出，因此不会带出服务主号/私有号，也不提供该节点连接的发送队列。
// V2 投影行中的索引仍是目录标识，不能把此转换当成对实际 socket 出口的解析。
bool CMemDB::GetARoute(const std::vector<S_SERVICE_ROUTE *> &rt, S_DREB_ROUTE &dreb)
{
	const size_t selected = BestRouteIndex(rt, m_routeCursor++);
	if (selected == rt.size())
		return false;
	const S_SERVICE_ROUTE &row = *rt[selected];
	bzero(&dreb, sizeof(dreb));
	dreb.nNodeId = row.nNodeId;
	dreb.cNodePrivateId = row.cNodePrivateId;
	dreb.nIndex = row.nIndex;
	dreb.nStep = row.nStep;
	dreb.nbandwidth = row.nbandwidth;
	return true;
}
// 选择服务候选并复制完整服务记录，保留服务实例、功能号、更新时间等字段。
// 与上个重载使用同一最优规则及共享游标，但不丢弃服务身份。
bool CMemDB::GetARoute(const std::vector<S_SERVICE_ROUTE *> &rt, S_SERVICE_ROUTE &dreb)
{
	const size_t selected = BestRouteIndex(rt, m_routeCursor++);
	if (selected == rt.size())
		return false;
	dreb = *rt[selected];
	return true;
}

// 生成准备向连接 index 通告的旧式节点目录，而不是查询“经 index 到达”的路由。
// 直连表与间接表先排除该出口，避免把从邻居学到的路由立即原路通告回去。
// 过滤关闭/已达最大步数的记录，再按目的节点身份去重，保留最短、同距离最大带宽的一行。
// 向 routes 追加表内指针；该排除规则只能避免直接回告，不能等同于 V2 的完整路径防环。
bool CMemDB::GetRouteByIndex(int index, std::vector<S_DREB_ROUTE *> &routes)
{
	std::vector<S_DREB_ROUTE *> all;
	// 这两个底层接口都排除 index 对应的行，服务于向该邻居发送目录。
	m_drebTbl.SelectRouteByIndex(index, all);
	m_routeTbl.GetRouteByIndex(index, all);
	std::map<std::pair<unsigned short, char>, S_DREB_ROUTE *> best;
	for (auto row : all)
	{
		// 接收方传播时还需增加一跳，已达到配置上限的行不再向外通告。
		if (row->bIsClose || row->nStep >= m_pRes->g_nMaxRouteStep)
			continue;
		// 每个目的节点实例只通告一个最佳条目，避免将多条等价出口重复编码。
		auto key = std::make_pair(row->nNodeId, row->cNodePrivateId);
		auto old = best.find(key);
		if (old == best.end() || row->nStep < old->second->nStep ||
		    (row->nStep == old->second->nStep && row->nbandwidth > old->second->nbandwidth))
			best[key] = row;
	}
	for (auto entry : best)
		routes.push_back(entry.second);
	return !routes.empty();
}

// 以一个邻居送来的完整快照替换该 index 的间接节点目录，而非逐行增量追加。
// 先验证入口并按目的节点身份归并重复行，再比较节点集合、步数和带宽是否真正变化。
// 完全相同则直接成功；发生变化才删除旧目录、写入新目录并标记需要发布。
// 空快照表示撤销该入口的全部间接路由；这里没有数据库事务或失败回滚机制。
bool CMemDB::AddRoute(int index, std::vector<S_DREB_ROUTE> rtlist)
{
	if (!m_drebTbl.SelectByIndex(index))
		return false;
	typedef std::pair<unsigned short, char> Identity;
	std::map<Identity, S_DREB_ROUTE> incoming;
	for (const auto &row : rtlist)
	{
		// 先检查整批记录的入口一致性，任何不匹配均在删除原目录之前返回。
		if (row.nIndex != (unsigned int)index)
			return false;
		auto key = std::make_pair(row.nNodeId, row.cNodePrivateId);
		auto previous = incoming.find(key);
		if (previous == incoming.end() || row.nStep < previous->second.nStep ||
		    (row.nStep == previous->second.nStep && row.nbandwidth > previous->second.nbandwidth))
			incoming[key] = row;
	}
	// 比较仅关注节点身份、步数和带宽；时间、队列地址等字段不是此次变更判据。
	std::vector<S_DREB_ROUTE *> previous;
	m_routeTbl.SelectByIndex(index, previous);
	bool changed = previous.size() != incoming.size();
	if (!changed)
		for (auto row : previous)
		{
			auto found = incoming.find(std::make_pair(row->nNodeId, row->cNodePrivateId));
			if (found == incoming.end() || found->second.nStep != row->nStep ||
			    found->second.nbandwidth != row->nbandwidth)
			{
				changed = true;
				break;
			}
		}
	if (!changed)
		return true;
	// 替换后旧表内指针失效；缓存保存的是副本，也必须清除，防止继续使用旧出口。
	m_forwardCache.clear();
	m_routeTbl.DeleteByIndex(index);
	// 逐条写入，当前实现未汇总辅助 AddRoute 的失败结果，不能据此宣称具备事务保证。
	for (const auto &entry : incoming)
		AddRoute(entry.second);
	m_pRes->g_bNodeRouteDirty = true;
	return true;
}

// 枚举本地登记服务，顺便清理已经超过断线保留期的实例。
// 向输出追加记录副本，包括在线实例和仍在保留期内的关闭实例；没有条目也返回 true。
// 结构体内的队列仍为借用指针，不能跨实例注销后继续使用。
bool CMemDB::GetAllSvr(std::vector<S_SVR_ROUTE> &svrlist)
{
	std::vector<S_SVR_ROUTE *> reslist;
	m_svrTbl.Select(reslist);
	for (unsigned int i = 0; i < reslist.size(); i++)
	{
		// 这是读接口附带的延迟淘汰：删除实例也会释放它原来持有的队列。
		if (reslist[i]->bIsClose && time(NULL) - reslist[i]->nCloseTime > m_nDeleteTime)
		{
			UnRegisterSvr(reslist[i]->nSvrMainId, reslist[i]->cSvrPrivateId);
		}
		else
		{
			svrlist.push_back(*reslist[i]);
		}
	}
	return true;
}

// 只枚举旧式间接节点表，追加表内指针；不包含本节点或直连节点。
// 返回值检查输出容器是否为空；本函数不遍历 V2 Engine 的链路状态目录。
bool CMemDB::GetRouteList(std::vector<S_DREB_ROUTE *> &rt)
{
	m_routeTbl.SelectById(rt);
	if (rt.size() < 1)
	{
		return false;
	}
	return true;
}
// 合并 nIndex>0 的直连行与间接节点表，主要供现有目录查询/监控使用。
// 直连部分跳过本节点以及索引已清零的断线行；合并后不按节点身份去重。
// 输出是借用指针列表，并非 V2 完整拓扑或重新计算后的最优路径集合。
bool CMemDB::GetAllRoute(std::vector<S_DREB_ROUTE *> &rt)
{
	std::vector<S_DREB_ROUTE *> dreblist;
	m_drebTbl.Select(dreblist);
	for (unsigned int i = 0; i < dreblist.size(); i++)
	{
		if (dreblist[i]->nIndex > 0)
		{
			rt.push_back(dreblist[i]);
		}
	}
	m_routeTbl.SelectById(rt);
	if (rt.size() < 1)
	{
		return false;
	}
	return true;
}

// 从直连表枚举节点，不读取间接节点表或 V2 链路状态记录。
// 默认只追加 nIndex>0 的行；inclocal=true 也接纳索引为零的行。
// 索引为零除本节点外还可能是保留中的断线节点，调用方应结合 nStep/bIsClose 区分。
bool CMemDB::GetAllDreb(std::vector<S_DREB_ROUTE *> &dp, bool inclocal)
{
	std::vector<S_DREB_ROUTE *> dreblist;
	if (!m_drebTbl.Select(dreblist))
	{
		return false;
	}
	for (unsigned int i = 0; i < dreblist.size(); i++)
	{
		// 使用连接索引筛选，而不是判断身份是否等于本节点；断线行也可能被清零索引。
		if (dreblist[i]->nIndex > 0) //大于0表示外连节点
		{
			dp.push_back(dreblist[i]);
		}
		else //索引为零的行：可能是本节点，也可能是已关闭节点
		{
			if (inclocal)
			{
				dp.push_back(dreblist[i]);
			}
		}
	}
	return true;
}

// 借出按连接、节点、服务等索引组织的服务功能行，便于汇总或监控输出。
// 结果包含服务表中的本地、远端及 V2 投影条目，并非只枚举本地注册功能。
bool CMemDB::GetAllServiceOrder(std::vector<S_SERVICE_ROUTE *> &rtlist)
{
	return m_serviceTbl.GetAllServiceOrderDrebSvr(rtlist);
}

// 按功能号查询服务目录，再从同等最优服务候选中轮询选取并转成节点路由。
// CServiceTbl 负责远端过期过滤、最小步数/最大带宽筛选及候选去重。
// 此旧接口输出不含完整服务身份；需要先固定服务提供者的流程应使用 ResolveService。
bool CMemDB::SelectRouteByFunc(unsigned int func, S_DREB_ROUTE &rt)
{
	std::vector<S_SERVICE_ROUTE *> slist;

	//查询功能目录，由服务表筛出最小步数、最大带宽的有效候选
	if (!m_serviceTbl.SelectByFunc(func, slist)) //找到功能列表
	{
		return false;
	}
	return GetARoute(slist, rt);
}

// 按服务主号查询服务目录，允许选到不同私有实例及不同目的节点上的提供者。
// 记录调试日志后交给 GetARoute，输出仅为节点路由字段，不是完整服务记录。
// 即使日志文字含“本地”，实际检索范围仍包括远端服务目录。
bool CMemDB::SelectRouteBySvr(int svr, S_DREB_ROUTE &rt)
{
	std::vector<S_SERVICE_ROUTE *> slist;

	if (!m_serviceTbl.SelectBySvr(svr, slist))
	{
		return false;
	}
	if (slist.size() < 1)
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "本地无[%d]服务或此服务已断开", svr);
		return false;
	}
	if (m_pLog->isWrite(LOG_DEBUG + 1))
	{
		m_pLog->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "根据服务[%d]查找路由结果", svr);
		for (int i = 0; i < slist.size(); i++)
		{
			m_pLog->LogMp(LOG_DEBUG + 1,
			              __FILE__,
			              __LINE__,
			              "服务 index[%d] step[%d] 目标[%d %d %d %d]",
			              slist[i]->nIndex,
			              slist[i]->nStep,
			              slist[i]->nNodeId,
			              slist[i]->cNodePrivateId,
			              slist[i]->nSvrMainId,
			              slist[i]->cSvrPrivateId);
		}
	}
	//上面的结果已筛出最小步数且带宽最大的同等候选
	return GetARoute(slist, rt);
}
// 按“功能号且服务主号”联合约束筛选服务行，再返回其节点路由字段。
// 两个条件必须同时满足；本接口不执行 ResolveService 中“功能不匹配时退回按服务查询”的规则。
bool CMemDB::SelectRouteByFuncSvr(int func, int svr, S_DREB_ROUTE &rt)
{
	std::vector<S_SERVICE_ROUTE *> slist;

	if (!m_serviceTbl.SelectByFuncSvr(func, svr, slist))
	{
		return false;
	}
	if (slist.size() < 1)
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "本地无[%d %d]交易码+服务或此服务已断开", func, svr);
		return false;
	}
	if (m_pLog->isWrite(LOG_DEBUG + 1))
	{
		m_pLog->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "根据交易码服务[%d %d]查找路由结果", func, svr);
		for (unsigned int i = 0; i < slist.size(); i++)
		{
			m_pLog->LogMp(LOG_DEBUG + 1,
			              __FILE__,
			              __LINE__,
			              "交易码服务 index[%d] step[%d] 目标[%d %d %d %d]",
			              slist[i]->nIndex,
			              slist[i]->nStep,
			              slist[i]->nNodeId,
			              slist[i]->cNodePrivateId,
			              slist[i]->nSvrMainId,
			              slist[i]->cSvrPrivateId);
		}
	}
	//上面的结果已筛出最小步数且带宽最大的同等候选
	return GetARoute(slist, rt);
}
// 联合限定节点主号、功能号和服务主号，并复制所选的完整服务行。
// 这里没有节点私有号条件，不保证一定命中本机；本地分发调用方还需判断私有号和 nStep。
bool CMemDB::SelectRouteByDrebFuncSvr(int drebid, int func, int svr, S_SERVICE_ROUTE &rt)
{
	std::vector<S_SERVICE_ROUTE *> slist;

	if (!m_serviceTbl.SelectByDrebFuncSvr(drebid, func, svr, slist))
	{
		return false;
	}
	if (slist.size() < 1)
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "本地无[%d]服务或此服务已断开", svr);
		return false;
	}
	if (m_pLog->isWrite(LOG_DEBUG + 1))
	{
		m_pLog->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "根据服务[%d]查找路由结果", svr);
		for (unsigned int i = 0; i < slist.size(); i++)
		{
			m_pLog->LogMp(LOG_DEBUG + 1,
			              __FILE__,
			              __LINE__,
			              "服务 index[%d] step[%d] 目标[%d %d %d %d]",
			              slist[i]->nIndex,
			              slist[i]->nStep,
			              slist[i]->nNodeId,
			              slist[i]->cNodePrivateId,
			              slist[i]->nSvrMainId,
			              slist[i]->cSvrPrivateId);
		}
	}
	//上面的结果已筛出最小步数且带宽最大的同等候选
	return GetARoute(slist, rt);
}

// 按服务主号与服务私有号查询功能目录，选取最优提供者并转为节点路由。
// 这不是本地服务连接表查询：同一服务身份可以出现在不同节点上，结果也可能是远端路由。
bool CMemDB::SelectRouteBySvr(int svr, int privatesvr, S_DREB_ROUTE &rt)
{
	std::vector<S_SERVICE_ROUTE *> slist;
	if (!m_serviceTbl.SelectBySvr(svr, privatesvr, slist))
	{
		return false;
	}
	if (slist.size() < 1)
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "本地无[%d]服务或此服务已断开", svr);
		return false;
	}
	if (m_pLog->isWrite(LOG_DEBUG + 1))
	{
		m_pLog->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "根据服务[%d %d]查找路由结果", svr, privatesvr);
		for (unsigned int i = 0; i < slist.size(); i++)
		{
			m_pLog->LogMp(LOG_DEBUG + 1,
			              __FILE__,
			              __LINE__,
			              "服务 index[%d] step[%d] 目标[%d %d %d %d]",
			              slist[i]->nIndex,
			              slist[i]->nStep,
			              slist[i]->nNodeId,
			              slist[i]->cNodePrivateId,
			              slist[i]->nSvrMainId,
			              slist[i]->cSvrPrivateId);
		}
	}
	//上面的结果已筛出最小步数且带宽最大的同等候选
	return GetARoute(slist, rt);
}

// 撤销指定节点/服务实例的本地功能行。
// 底层 UnRegisterSvr 只删除匹配且 nStep=0 的条目，不用于撤销远端传播来的同身份服务。
// 该动作不删除 m_svrTbl 中的服务连接实例，也不关闭连接。
bool CMemDB::UnRegisterService(int nodeid, int privateid, int svr, int svrprivate)
{
	return m_serviceTbl.UnRegisterSvr(nodeid, privateid, svr, svrprivate);
}

// 增加或更新一条服务功能路由，重复项由 CServiceTbl::Upsert 先尝试更新再插入。
// 服务表负责自身索引和查询缓存失效；调用方须事先填好身份、步数、入口和更新时间。
// 本接口接收内存结构，不解析网络报文，也不触发节点转发缓存失效。
bool CMemDB::AddServiceRoute(S_SERVICE_ROUTE rt)
{
	return m_serviceTbl.Upsert(rt);
}
// 准备向指定邻居通告的服务目录；三个身份/索引参数在底层用作排除条件。
// 排除相同 index 的行及相同 (drebid, privateid) 节点的行，并清理已过期远端条目。
// 结果向 rtlist 追加表内指针；成功返回并不保证列表非空。
bool CMemDB::GetRouteServiceByIndex(int drebid, int privateid, int index, std::vector<S_SERVICE_ROUTE *> &rtlist)
{
	return m_serviceTbl.GetRouteServiceByIndex(drebid, privateid, index, rtlist);
}

// 按入口/目录索引删除服务行，服务表内部同时维护相关查询缓存。
// index 可以是旧式实际连接索引，也可以是 V2 投影使用的源节点目录键。
// 这只影响服务功能表，不删除节点路由或广播订阅。
bool CMemDB::DeleteServiceByIndex(int index)
{
	return m_serviceTbl.DeleteByIndex(index);
}

// 清理指定 index 下已经过期的远端服务行，具体过滤在 CServiceTbl 中完成。
// 名称虽含 Update，实际没有续期或刷新 nUpdateTime；未超时记录及本地 nStep=0 行保留。
bool CMemDB::UpdateRouteServiceByIndex(int index)
{
	return m_serviceTbl.UpdateRouteServiceByIndex(index);
}

// 撤销经指定连接学习到的间接节点路由，并使旧式节点转发缓存失效。
// 不删除对应直连登记行；也不联动服务目录，连接断开时调用方须组合相应清理接口。
bool CMemDB::DeleteRouteByIndex(int index)
{
	m_forwardCache.clear();
	return m_routeTbl.DeleteByIndex(index);
}

// 把本节点作为一条零距离路由登记进直连表，供本地识别及目录通告使用。
// 强制 nIndex/nStep 为零、无发送队列且未关闭；其余身份及带宽等字段沿用传入值。
// 实际写入 m_drebTbl，没有给历史成员 m_pLocalDreb 赋值；查询应以表内记录为准。
bool CMemDB::SetLocalDrebInfo(S_DREB_ROUTE rt)
{
	if (m_pRes)
		m_pRes->g_bNodeRouteDirty = true;
	m_forwardCache.clear();
	rt.nIndex = 0;
	rt.nStep = 0;
	rt.pSendQueue = NULL;
	rt.bIsClose = false;
	return m_drebTbl.Insert(rt);
}

// 收集普通广播所用的旧式目的节点集合，不包含本节点。
// 先放直连节点，再补间接节点，按 (节点主号, 私有号) 去重；重复目的地优先保留先出现的行。
// 本函数没有统一比较所有重复路径的步数/带宽，也不读取 V2 图。
// 它不处理 TransDestBc 配置的额外广播转发目标；那是消息处理层的独立流程。
bool CMemDB::GetAllRouteBc(std::vector<S_DREB_ROUTE *> &rt)
{
	//取所有直连的总线信息，不包括本节点
	GetAllDreb(rt, false);

	CPkeyIntUnordered<2> kk;
	unsigned int i;
	// 把已有输出（包括刚加入的直连行）记入身份集合，后续只补尚未出现的目的节点。
	for (i = 0; i < rt.size(); i++)
	{
		kk.Add(i, rt[i]->nNodeId, rt[i]->cNodePrivateId);
	}
	std::vector<S_DREB_ROUTE *> dreblist;
	m_routeTbl.SelectById(dreblist);

	for (i = 0; i < dreblist.size(); i++)
	{
		if (!kk.Find(dreblist[i]->nNodeId, dreblist[i]->cNodePrivateId)) //没有找到，加入
		{
			rt.push_back(dreblist[i]);
			kk.Add(i, dreblist[i]->nNodeId, dreblist[i]->cNodePrivateId);
		}
	}
	return true;
}

// 按功能号寻找本地提供者，仅接受服务表最优结果中 nStep=0 的条目。
// 底层已按步数/带宽筛出同等候选，所以检查首行即可区分是否存在本地最优服务。
// 多条候选按共享游标轮询；只写下面列出的身份、索引、步数及更新时间字段，不复制带宽。
// 该接口依赖功能目录，区别于下面直接查服务连接表的两个重载。
bool CMemDB::SelectLocalByFunc(unsigned int func, S_SERVICE_ROUTE &fc)
{
	std::vector<S_SERVICE_ROUTE *> rt;
	if (!m_serviceTbl.SelectByFunc(func, rt))
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "根据总线节点路由 交易码[%d]未在本节点注册", func);
		return false;
	}
	if (rt.empty())
		return false;
	// 只得到远端候选时拒绝本地分发，不会自动改用其他节点转发。
	if (rt[0]->nStep != 0)
	{
		m_pLog->LogMp(LOG_ERROR,
		              __FILE__,
		              __LINE__,
		              "根据总线节点路由 交易码[%d]未在本节点注册 nStep[%d] nIndex[%d]",
		              func,
		              rt[0]->nStep,
		              rt[0]->nIndex);
		return false;
	}
	//找到一个对应的index返回
	// 逐字段赋值而非整行复制，fc 中未列出的字段保持调用前的值。
	if (rt.size() == 1)
	{
		fc.cNodePrivateId = rt[0]->cNodePrivateId;
		fc.cSvrPrivateId = rt[0]->cSvrPrivateId;
		fc.nFuncNo = rt[0]->nFuncNo;
		fc.nIndex = rt[0]->nIndex;
		fc.nNodeId = rt[0]->nNodeId;
		fc.nStep = rt[0]->nStep;
		fc.nSvrMainId = rt[0]->nSvrMainId;
		fc.nUpdateTime = rt[0]->nUpdateTime;
		m_pLog->LogMp(LOG_DEBUG + 1,
		              __FILE__,
		              __LINE__,
		              "交易码[%d]本地找到服务[%d %d] nIndex[%d]",
		              func,
		              fc.nSvrMainId,
		              fc.cSvrPrivateId,
		              fc.nIndex);
		return true;
	}
	else
	{
		//有多个同等候选时按共享游标轮询
		// Round-robin among equivalent routes.
		int id = m_routeCursor++ % rt.size();
		fc.cNodePrivateId = rt[id]->cNodePrivateId;
		fc.cSvrPrivateId = rt[id]->cSvrPrivateId;
		fc.nFuncNo = rt[id]->nFuncNo;
		fc.nIndex = rt[id]->nIndex;
		fc.nNodeId = rt[id]->nNodeId;
		fc.nStep = rt[id]->nStep;
		fc.nSvrMainId = rt[id]->nSvrMainId;
		fc.nUpdateTime = rt[id]->nUpdateTime;
		m_pLog->LogMp(LOG_DEBUG + 1,
		              __FILE__,
		              __LINE__,
		              "交易码[%d]本地找到服务[%d %d] nIndex[%d]",
		              func,
		              fc.nSvrMainId,
		              fc.cSvrPrivateId,
		              fc.nIndex);
		return true;
	}
	return true;
}

// 从本地服务连接表按服务主号选一个在线实例，同等实例轮询。
// SelectBySvr2 已排除关闭及索引为零的实例，不允许把离线保留实例当作直接发送目标。
// 仅写 srt 的连接索引、服务主号和私有号，不补节点身份、功能号、距离等其他字段。
bool CMemDB::SelectLocalBySvr(unsigned int svr, S_SERVICE_ROUTE &srt)
{
	std::vector<S_SVR_ROUTE *> svrlist;
	if (!m_svrTbl.SelectBySvr2(svr, svrlist))
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "本地无[%d]服务或此服务已断开", svr);
		return false;
	}
	if (svrlist.size() < 1)
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "本地无[%d]服务或此服务已断开", svr);
		return false;
	}
	// 两个分支都只输出直接投递本地服务所必需的三项字段。
	if (svrlist.size() == 1)
	{
		srt.nIndex = svrlist[0]->nIndex;
		srt.nSvrMainId = svrlist[0]->nSvrMainId;
		srt.cSvrPrivateId = svrlist[0]->cSvrPrivateId;
	}
	else
	{
		//有多个同等候选时按共享游标轮询
		// Round-robin among equivalent routes.
		int id = m_routeCursor++ % svrlist.size();
		srt.nIndex = svrlist[id]->nIndex;
		srt.nSvrMainId = svrlist[id]->nSvrMainId;
		srt.cSvrPrivateId = svrlist[id]->cSvrPrivateId;
	}
	return true;
}
// 精确定位本地在线服务实例；未注册、已关闭或没有有效连接索引均返回 false。
// 成功也只填写服务身份和 nIndex，不检查该实例是否登记了某个功能号。
bool CMemDB::SelectLocalBySvr(unsigned int svr, int privatesvr, S_SERVICE_ROUTE &srt)
{
	S_SVR_ROUTE *svrinfo = m_svrTbl.SelectPrivateid(svr, privatesvr);
	if (svrinfo == NULL || svrinfo->bIsClose || svrinfo->nIndex == 0)
	{
		m_pLog->LogMp(LOG_ERROR, __FILE__, __LINE__, "本地无[%d %d]服务或此服务已断开", svr, privatesvr);
		return false;
	}
	srt.nIndex = svrinfo->nIndex;
	srt.nSvrMainId = svrinfo->nSvrMainId;
	srt.cSvrPrivateId = svrinfo->cSvrPrivateId;
	return true;
}

// V2 首选链路状态目录中的路径；逻辑节点组按可达最短候选轮询。旧路由缓存受目录变更失效控制。
// 统一的节点转发出口查询。nodeid 是目的节点主号；privateid 非零限定实例，零表示节点组。
// excludedIndex 用来排除报文来路，避免立即原路转回，传 -1 表示没有指定排除连接。
// V2 启用且 Engine 已有本节点身份时优先查图；允许回退时才查询旧式直连/间接目录。
// 成功返回目的节点的具体身份与第一跳连接；本函数既不发送报文，也不锁定后续拓扑变化。
// 失败时 route 不保证被清空，调用方应只在返回 true 后使用输出。
bool CMemDB::SelectForwardRoute(int nodeid, int privateid, int excludedIndex, S_DREB_ROUTE &route)
{
	if (m_pRes && m_pRes->g_nCascadeMode && m_pRes->g_cascade.m_nLocalNode)
	{
		drebv2::Engine &e = m_pRes->g_cascade;
		const drebv2::Route *selected = nullptr;
		bool known = false;
		const uint32_t now = (uint32_t)time(NULL);
		// 图构建入口会处理链路状态有效期，并在拓扑变化后更新 Engine 的图/路径缓存。
		e.BuildGraph(now);
		if (privateid)
		{
			// V2 节点标识由节点主号与低 8 位私有号组合；水位记录可在目录过期后继续保留。
			const drebv2::Node id = drebv2::Id(nodeid, (unsigned char)privateid);
			known = e.m_mapWatermarks.count(id) != 0;
			selected = e.SelectPath(id, excludedIndex, now);
		}
		else
		{
			// Balance equal-distance private instances as well as their first links.
			// 未固定私有号时，先统计该节点组中可达且距离最短的实例，避免反复落在同一个实例。
			size_t shortest = 0, count = 0;
			for (const auto &row : e.m_mapRecords)
				if (int(row.first >> 8) == nodeid)
				{
					known = true;
					// FindPath 只考察候选；最终选定实例后再用 SelectPath 推进其第一跳轮询状态。
					const auto *candidate = e.FindPath(row.first, excludedIndex, now);
					if (!candidate)
						continue;
					// 路径数组含起点和终点，因此节点数减一才是跳数；此处只比较长度，使用节点数等价。
					const size_t hops = candidate->vNodes.size();
					if (!shortest || hops < shortest)
					{
						shortest = hops;
						count = 0;
					}
					if (hops == shortest)
						++count;
				}
			// 同距离私有实例由本类游标分摊；每个实例内部的等价第一跳再由 Engine 分摊。
			if (count)
			{
				size_t choice = m_routeCursor++ % count;
				for (const auto &row : e.m_mapRecords)
					if (int(row.first >> 8) == nodeid)
					{
						const auto *candidate = e.FindPath(row.first, excludedIndex, now);
						if (candidate && candidate->vNodes.size() == shortest)
						{
							if (!choice)
							{
								selected = e.SelectPath(row.first, excludedIndex, now);
								break;
							}
							--choice;
						}
					}
			}
		}
		if (selected)
		{
			// 先清零输出；身份取路径终点，nIndex 取第一跳实际连接，不能将二者视为同一节点。
			route = {};
			route.nNodeId = selected->vNodes.back() >> 8;
			route.cNodePrivateId = (char)selected->vNodes.back();
			route.nIndex = selected->nIndex;
			route.nStep = (int)selected->vNodes.size() - 1;
			// V2 此处用 1 作为带宽占位值，图选路按跳数进行，不代表测量到的实际链路带宽。
			route.nbandwidth = 1;
			return true;
		}
		// 已知的 V2 目标不可达时直接失败，避免借旧目录绕开图中的不可达结论。
		// 纯 V2 模式（2）对未知目标也失败；混合模式仅在 V2 未知该目标时允许落入旧式查询。
		// 具体实例的 known 查历史水位；节点组的 known 来自当前匹配的链路状态记录。
		if (known || m_pRes->g_nCascadeMode == 2)
			return false;
	}
	// 旧式缓存把目的主号、私有号约束、排除入口共同作为键，防止不同转发条件混用结果。
	const std::array<int, 3> key = {{nodeid, privateid, excludedIndex}};
	auto cached = m_forwardCache.find(key);
	if (cached != m_forwardCache.end())
	{
		// 空向量也是已缓存结果，用来避免重复扫描不存在或不可达的目的地。
		if (cached->second.empty())
			return false;
		route = cached->second[m_routeCursor++ % cached->second.size()];
		return true;
	}
	// 缓存未命中才合并直连和间接候选；表内指针仅用于本次扫描，不进入持久缓存。
	std::vector<S_DREB_ROUTE *> candidates, indirect;
	m_drebTbl.SelectByNode(nodeid, candidates);
	m_routeTbl.SelectByNode(nodeid, indirect);
	candidates.insert(candidates.end(), indirect.begin(), indirect.end());
	std::vector<S_DREB_ROUTE> best;
	int minStep = INT_MAX, maxBandwidth = INT_MIN;
	for (size_t i = 0; i < candidates.size(); ++i)
	{
		S_DREB_ROUTE *row = candidates[i];
		// 排除关闭节点、非目标实例及远端来路；本地零距离记录不受来路排除条件限制。
		if (row->bIsClose || (privateid && row->cNodePrivateId != privateid) ||
		    (row->nStep > 0 && row->nIndex == excludedIndex))
			continue;
		// 按最小跳数、同跳数最大带宽分级，缓存保留所有同等最优行以便轮询。
		if (row->nStep < minStep || (row->nStep == minStep && row->nbandwidth > maxBandwidth))
		{
			minStep = row->nStep;
			maxBandwidth = row->nbandwidth;
			best.clear();
		}
		if (row->nStep == minStep && row->nbandwidth == maxBandwidth)
			// 复制整条节点记录，避免删表/替换快照后缓存仍持有悬空的表内记录指针。
			best.push_back(*row);
	}
	// 达到 4096 个查询键时整体清空；没有单独 TTL，正确性依赖目录变更入口主动失效。
	if (m_forwardCache.size() >= 4096)
		m_forwardCache.clear();
	m_forwardCache[key] = best;
	if (best.empty())
		return false;
	route = best[m_routeCursor++ % best.size()];
	return true;
}

// 服务目标解析入口：委托服务表选择完整提供者记录，再由调用方解析节点实际下一跳。
// 底层条件优先级：服务+私有号精确查询；否则服务+功能优先，失败再按服务；仅服务；仅功能。
// 指定服务私有号时，功能号不再作为额外过滤条件；这是与旧式联合查询接口不同的约定。
// 服务表维护自己的候选缓存和轮询状态，不使用本类 m_forwardCache/m_routeCursor。
bool CMemDB::ResolveService(unsigned int func, unsigned int svr, int privateid, S_SERVICE_ROUTE &route)
{
	return m_serviceTbl.Resolve(func, svr, privateid, route);
}
