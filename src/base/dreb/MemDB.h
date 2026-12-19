// CMemDB 接口阅读约定：
//   本类是总线进程内的登记/目录门面，不是磁盘数据库；组合直连、服务、间接路由和功能索引。
//   “服务实例”标识连接到本节点的业务进程；“服务功能路由”描述本地或远端提供某功能的实例。
//   “节点身份”是最终目的地，“连接索引”是本次发送出口；启用 V2 后尤其需要区分两者。
//
// 常用调用顺序：
//   本地服务上线：RegisterSvr -> AddServiceRoute；断线/注销时分别处理实例表与功能表。
//   直连总线上线：RegisterDreb -> AddRoute/服务目录同步；断线时撤销对应入口的各类目录。
//   按服务/功能发消息：ResolveService 固定提供者 -> SelectForwardRoute 确定节点下一跳。
//
// 输出与生存期：
//   vector 输出通常追加而不清空；返回表内指针的接口只用于即时读取，不能跨目录修改保存。
//   记录副本中的队列指针仍属借用，不能由查询调用方释放；true 也不一定意味着当前连接在线。
//   部分本地查询只填写输出结构的特定字段，详见接口注释，不能假定整个结构都被覆盖。
//   本类不提供组合操作锁，所属事件处理流程须保证表、缓存和轮询游标的访问顺序。
// 转发缓存仅属于当前进程和事件循环，不进入网络协议；节点/连接/路由变化必须清空相关缓存。

// MemDB.h: interface for the CMemDB class.
//
//////////////////////////////////////////////////////////////////////

#if !defined(AFX_MEMDB_H__8CF47224_C394_4279_858C_0ED49F03E2A5__INCLUDED_)
#define AFX_MEMDB_H__8CF47224_C394_4279_858C_0ED49F03E2A5__INCLUDED_

#if _MSC_VER > 1000
#pragma once
#endif // _MSC_VER > 1000

#include "BF_Tools.h"
#include "SvrTbl.h"
#include "DrebTbl.h"
#include "RouteTbl.h"
#include "ServiceTbl.h"
#include "BF_Mutex.h"
#include "IErrLog.h"
#include "BF_Date_Time.h"
#include "GlobalVar.h"

// 历史服务查询汇总结构，将节点路由、连接状态及可选服务身份合在一起。
// 当前 MemDB.cpp 的有效查询路径直接使用 S_DREB_ROUTE/S_SERVICE_ROUTE/S_SVR_ROUTE，
// 未用此结构传递结果；保留定义不表示其中每个字段都会由现有查询自动填充。
typedef struct
{
	unsigned short nNodeId; //目标数据总线节点编号
	char cNodePrivateId; //数据总线节点私有序号
	int nStep; //0本地1直连的数据总线节点>1为数据总线节点间的步进
	int nIndex; //连接索引  通过此连接索引可得到数据总线节点的连接
	CSendQueue *pSendQueue; //发送队列
	int nbandwidth; //带宽
	bool bIsClose; //连接是否关闭
	int nCloseTime; //连接关闭时间，超过一定时间后将自动注销
	unsigned int nSvrMainId; //注册在数据总线节点上的主服务功能号   只有服务调用时才用填写
	char
	    cSvrPrivateId; //注册在数据总线节点上的私有序号 0表示公共 >0为每个服务的序号，s_nSvrMainId+s_cSvrPrivateId 即为私有功能号   只有服务调用时才用填写
} S_SERVICE_QUERY_RESULT;

// 进程内目录聚合类：表负责索引与条目维护，本类组织登记生命周期、选路策略和查询输出。
// 对外开放的成员表也可能被调用方直接使用，修改后必须遵守相应表与转发缓存的失效约定。
class CMemDB
{
public:
	// 统一节点选路：privateid=0 选逻辑节点组，非零固定实例；excludedIndex=-1 表示不排除来路。
	// 优先 V2 图，按模式/目标已知状态决定是否回退旧目录；成功输出目的节点身份和第一跳连接。
	// 失败时输出未必被清空；返回 true 仅表示找到目录路径，实际发送由调用方执行。
	bool SelectForwardRoute(int nodeid, int privateid, int excludedIndex, S_DREB_ROUTE &route);
	// 固定服务提供者，输出完整服务目录行；之后再按其节点身份解析实际下一跳。
	// 优先级为服务+私有号、服务+功能（失败退回服务）、仅服务、仅功能。
	// 服务+私有号查询不附加功能号过滤；V2 投影索引不能直接当作 socket 下标使用。
	bool ResolveService(unsigned int func, unsigned int svr, int privateid, S_SERVICE_ROUTE &route);

	// 函数名: SelectLocalBySvr
	// 编程  : 王明松 2016-1-13 13:34:07
	// 返回  : bool
	// 参数  : unsigned int svr
	// 参数  : int privatesvr
	// 参数  : S_SERVICE_ROUTE &srt
	// 描述  : 根据服务在本地查询信息，供发送
	// 精确选本地在线服务实例；仅填写 srt.nIndex/nSvrMainId/cSvrPrivateId，不验证功能号。
	bool SelectLocalBySvr(unsigned int svr, int privatesvr, S_SERVICE_ROUTE &srt);

	// 函数名: SelectLocalBySvr
	// 编程  : 王明松 2016-1-13 13:34:03
	// 返回  : bool
	// 参数  : unsigned int svr
	// 参数  : S_SERVICE_ROUTE &srt
	// 描述  : 根据服务在本地查询信息，供发送
	// 同主号的本地在线实例轮询；排除关闭及索引为零的实例，仅写连接索引和服务身份。
	bool SelectLocalBySvr(unsigned int svr, S_SERVICE_ROUTE &srt);

	// 函数名: SelectLocalByFunc
	// 编程  : 王明松 2016-1-13 12:57:35
	// 返回  : bool
	// 参数  : unsigned int func
	// 参数  : S_SERVICE_ROUTE &func
	// 描述  : 根据交易码在本地查询交易信息，供发送给对应的服务
	// 按功能选本地零距离服务，同等最优候选轮询；不接受仅有远端提供者的情况。
	// 写节点/服务/功能身份、索引、步数和更新时间，不覆盖带宽等其他字段。
	bool SelectLocalByFunc(unsigned int func, S_SERVICE_ROUTE &fc);

	// 函数名: GetAllRouteBc
	// 编程  : 王明松 2011-1-11 21:28:20
	// 返回  : bool
	// 参数  : vector<S_ROUTE_TBL *> &rt
	// 描述  : 取要发送广播的总线节点信息(不包括本节点) 已经去重。
	// 追加旧式广播目的节点的借用指针，以节点主号+私有号去重，直连项先于间接项。
	// 本接口不读取 V2 图，也不处理 TransDestBc 配置的指定广播转发目标。
	bool GetAllRouteBc(std::vector<S_DREB_ROUTE *> &rt);

	// 函数名: SetLocalDrebInfo
	// 编程  : 王明松 2011-1-11 21:29:03
	// 返回  : bool
	// 参数  : S_DREB_ROUTE rt
	// 描述  : //设置本地节点信息 (步进为0，index为0)
	// 将传入身份以 nStep=0、nIndex=0 登记到直连表；无队列，不写 m_pLocalDreb 历史成员。
	bool SetLocalDrebInfo(S_DREB_ROUTE rt);

	// 函数名: DeleteRouteByIndex
	// 编程  : 王明松 2010-9-22 9:12:06
	// 返回  : bool
	// 参数  : int index
	// 描述  : 根据连接序号删除总线路由，当总线断开时，要将此总线过来的总线路由删除
	// 只删 index 对应的间接节点路由并清空转发缓存；直连行、服务功能与订阅需分别清理。
	bool DeleteRouteByIndex(int index);

	// 函数名: SetPara
	// 编程  : 王明松 2010-9-22 9:11:53
	// 返回  : void
	// 参数  : int svrtime
	// 参数  : int servicetime
	// 描述  : 设置超时参数
	// 时间单位为秒：svrtime 为断线保留窗口，servicetime 为远端服务目录有效期。
	// 同时向各表传递 m_pLog；调用前应先设置日志指针。
	void SetPara(int svrtime, int servicetime);

	// 函数名: DeleteServiceByIndex
	// 编程  : 王明松 2010-9-14 15:08:49
	// 返回  : bool
	// 参数  : int index
	// 描述  : 根据连接序号删除在这个连接序号路由过来的交易路由
	// 按索引删服务功能行；支持实际连接索引和 V2 投影源节点键，不影响节点表或订阅表。
	bool DeleteServiceByIndex(int index);

	// 函数名: UpdateRouteServiceByIndex
	// 编程  : 王明松 2010-9-14 15:10:01
	// 返回  : bool
	// 参数  : int index
	// 描述  : 清理该连接索引下已过期的远端交易路由（不续期）
	// 实际执行指定 index 下过期远端服务行的清理，不刷新 nUpdateTime，不为现存条目续期。
	bool UpdateRouteServiceByIndex(int index);

	// 函数名: GetRouteServiceByIndex
	// 编程  : 王明松 2010-9-7 14:49:20
	// 返回  : bool
	// 参数  : int drebid
	// 参数  : int privateid
	// 参数  : int index
	// 参数  : vector<S_SERVICE_ROUTE *> &rtlist
	// 描述  : 根据dreb连接序号取要在此连接上发送的服务路由信息
	// 为向邻居通告而取服务行：排除同 index 及同节点主号+私有号的目录，清理过期远端项。
	// 追加表内指针，返回 true 不保证非空；不是按参数等值查询该入口的目录。
	bool GetRouteServiceByIndex(int drebid, int privateid, int index, std::vector<S_SERVICE_ROUTE *> &rtlist);

	// 函数名: UnRegisterService
	// 编程  : 王明松 2010-7-30 10:26:05
	// 返回  : bool
	// 参数  : int nodeid
	// 参数  : int privateid
	// 描述  : 服务断开取消注册
	// 撤销指定节点/服务实例匹配的 nStep=0 功能行，不删除服务连接实例，不撤销远端行。
	bool UnRegisterService(int nodeid, int privateid, int svr, int svrprivate);

	// 函数名: SelectRouteByFunc
	// 编程  : 王明松 2010-7-27 9:03:40
	// 返回  : bool
	// 参数  : unsigned int func
	// 参数  : S_DREB_ROUTE &rt
	// 描述  : 根据功能号查找路由
	// 功能目录筛出最短/最大带宽候选后轮询；输出节点字段，不能据此恢复完整服务身份。
	bool SelectRouteByFunc(unsigned int func, S_DREB_ROUTE &rt);

	// 函数名: SelectRouteBySvr
	// 编程  : 王明松 2010-7-27 15:23:10
	// 返回  : bool
	// 参数  : int svr
	// 参数  : int privatesvr
	// 参数  : S_DREB_ROUTE &rt
	// 描述  : 根据服务查找路由
	// 按服务主号和私有号查服务功能目录，可命中远端节点；输出仅为节点路由字段。
	bool SelectRouteBySvr(int svr, int privatesvr, S_DREB_ROUTE &rt);

	// 函数名: SelectRouteBySvr
	// 编程  : 王明松 2010-7-27 15:22:41
	// 返回  : bool
	// 参数  : int svr
	// 参数  : S_DREB_ROUTE &rt
	// 描述  : 根据服务查找路由
	// 按服务主号选择目录提供者，允许不同节点/私有实例；输出仅为节点路由字段。
	bool SelectRouteBySvr(int svr, S_DREB_ROUTE &rt);

	// 函数名: SelectRouteByFuncSvr
	// 编程  : 王明松 2010-7-27 15:22:41
	// 返回  : bool
	// 参数  : int func 交易码
	// 参数  : int svr
	// 参数  : S_DREB_ROUTE &rt
	// 描述  : 根据交易码服务查找路由
	// 功能号与服务主号必须同时匹配，不执行 ResolveService 的服务回退策略。
	bool SelectRouteByFuncSvr(int func, int svr, S_DREB_ROUTE &rt);

	// 函数名: SelectRouteByFuncSvr
	// 编程  : 王明松 2010-7-27 15:22:41
	// 返回  : bool
	// 参数  : int drebid 总线id
	// 参数  : int func 交易码
	// 参数  : int svr
	// 参数  : S_SERVICE_ROUTE &rt
	// 描述  : 根据交易码服务查找路由
	// 限定节点主号+功能号+服务主号并复制完整行；未限定节点私有号，不保证属于本机。
	bool SelectRouteByDrebFuncSvr(int drebid, int func, int svr, S_SERVICE_ROUTE &rt);

	// 函数名: GetAllService
	// 编程  : 王明松 2010-7-27 11:44:18
	// 返回  : bool
	// 参数  : vector<S_SERVICE_ROUTE *> &rtlist
	// 描述  : 获取所有的功能，按index dreb服务排序
	// 按服务表索引顺序追加功能行指针，范围含本地、远端与 V2 投影，不仅是本地功能。
	bool GetAllServiceOrder(std::vector<S_SERVICE_ROUTE *> &rtlist);

	// 函数名: RegisterFunc
	// 编程  : 王明松 2010-7-27 15:14:33
	// 返回  : bool
	// 参数  : S_SERVICE_ROUTE rt
	// 描述  : 注册交易，此时不用根据dreb索引删除服务路由
	// Upsert 一行服务功能目录，相关服务查询缓存由表内部失效；身份/时间/入口由调用方填好。
	bool AddServiceRoute(S_SERVICE_ROUTE rt);

	// 函数名: GetAllDreb
	// 编程  : 王明松 2010-2-25 15:28:23
	// 返回  : bool
	// 参数  : vector<S_DREB_ROUTE> &dp
	// 参数  : bool inclocal=false   false不包括本Dreb  true包括
	// 描述  : 获取所有连接的通讯平台，包不包括本DREB看参数
	// 只取直连表；inclocal=false 追加有效索引行，true 还包括索引为零的本机/关闭节点。
	// 输出为表内借用指针，不含间接路由和 V2 全网记录。
	bool GetAllDreb(std::vector<S_DREB_ROUTE *> &dp, bool inclocal = false);

	// 函数名: GetRouteList
	// 编程  : 王明松 2010-2-25 15:27:57
	// 返回  : bool
	// 参数  : vector<S_ROUTE_TBL> &rt
	// 描述  : 获取路由过来和总线信息，不包括本地及直连接的总线
	// 追加间接节点表指针，不包括本机及直连行；返回值检查输出容器是否非空。
	bool GetRouteList(std::vector<S_DREB_ROUTE *> &rt);

	// 函数名: GetAllRoute
	// 编程  : 王明松 2010-2-25 15:27:57
	// 返回  : bool
	// 参数  : vector<S_ROUTE_TBL> &rt
	// 描述  : 获取所有的路由，包括连接的通讯平台
	// 合并有效索引直连行与间接行，追加借用指针；不去重，也不是 V2 完整拓扑遍历。
	bool GetAllRoute(std::vector<S_DREB_ROUTE *> &rt);

	// 函数名: GetAllSvr
	// 编程  : 王明松 2009-12-4 16:53:26
	// 返回  : bool
	// 参数  : vector<S_SVR_ROUTE> &svrlist
	// 描述  : 获取注册的所有服务
	// 追加本地服务记录副本，淘汰过期关闭实例，保留尚在断线窗口内的实例；空表也成功。
	bool GetAllSvr(std::vector<S_SVR_ROUTE> &svrlist);

	// 函数名: AddRoute
	// 编程  : 王明松 2009-10-30 10:46:20
	// 返回  : bool
	// 参数  : int index
	// 参数  : vector<S_ROUTE_TBL>rtlist
	// 描述  : 更新index连接过来的路由，先删除再增加
	// 替换从 index 邻居学习到的完整间接节点快照，按目的节点身份归并最优条目。
	// 空快照表示撤销；身份/距离/带宽不变时不重建，变化后清缓存并标记节点目录待发布。
	bool AddRoute(int index, std::vector<S_DREB_ROUTE> rtlist);

	// 函数名: GetRouteByIndex
	// 编程  : 王明松 2009-10-29 16:56:14
	// 返回  : bool
	// 参数  : int index
	// 参数  : vector<S_ROUTE_TBL> &rt
	// 描述  : 获取通讯平台连接index上要发送的路由(即在路由表中除index外的路由都是要发送的)
	// 准备向 index 邻居通告的节点目录：排除该出口，过滤关闭/达到跳数上限的行，再按目的去重。
	// 追加表内指针，取最短且同距离带宽最大的一行；不是查询从 index 学到的记录。
	bool GetRouteByIndex(int index, std::vector<S_DREB_ROUTE *> &rt);

	// 函数名: SelectRoute
	// 编程  : 王明松 2009-10-29 10:28:56
	// 返回  : bool
	// 参数  : int nodeid
	// 参数  : int privateid
	// 参数  : S_DREB_ROUTE *dreb
	// 描述  : 根据通讯平台私有ID查找路由
	// SelectForwardRoute 的便捷包装：不排除入口，privateid=0 仍表示节点组查询。
	bool SelectRoute(int nodeid, int privateid, S_DREB_ROUTE &dreb);

	// 函数名: SelectRoute
	// 编程  : 王明松 2009-10-29 10:28:37
	// 返回  : bool
	// 参数  : int nodeid
	// 参数  : S_DREB_ROUTE &dreb
	// 描述  : 根据通讯平台ID查找路由
	// SelectForwardRoute(nodeid, 0, -1, dreb) 的便捷包装，未固定具体私有实例。
	bool SelectRoute(int nodeid, S_DREB_ROUTE &dreb);

	// 函数名: UnRegisterDreb
	// 编程  : 王明松 2009-10-29 9:44:09
	// 返回  : bool
	// 参数  : int nodeid
	// 参数  : int privateid
	// 参数  : int index
	// 描述  : 注销通讯平台连接 ，删除路由及通讯平台连接表
	// 移除直连身份与其入口间接路由，清缓存并标记目录变化；服务、订阅、socket 由外部处理。
	bool UnRegisterDreb(int nodeid, int privateid, int index);

	// 函数名: CloseDreb
	// 编程  : 王明松 2009-10-29 9:43:55
	// 返回  : bool
	// 参数  : int nodeid
	// 参数  : int privateid
	// 参数  : int index
	// 描述  : 关闭通讯平台连接,删除路由并置通讯平台连接表的通讯平台状态为半闭
	// 标记直连断线并清除该入口间接路由；直连行暂留、索引清零，不在这里关闭 socket。
	bool CloseDreb(int nodeid, int privateid, int index);

	// 函数名: RegisterDreb
	// 编程  : 王明松 2009-10-29 9:42:41
	// 返回  : bool
	// 参数  : int nodeid
	// 参数  : int privateid
	// 参数  : int index
	// 参数  : int bdrate
	// 参数  : CSendQueue **psque  返回的发送队列
	// 描述  : 注册连接的通讯平台
	// 登记 nodeid+privateid 直连身份，距离为 1，bdrate 参与旧式同距离选路。
	// 新建或复用暂存队列，经 psque 输出；在线重名拒绝，断线保留期内复用原队列。
	bool RegisterDreb(int nodeid, int privateid, int index, int bdrate, CSendQueue **psque);

	/// 函数名: SelectSvr
	/// 编程  : 王明松 2009-10-27 15:20:15
	/// 返回  : bool
	/// 参数  : int svrid
	/// 参数  : int privateid
	/// 参数  : S_SVR_ROUTE &svr
	/// 描述  : 根据服务ID,私有ID查找本节点注册的服务
	// 精确查本地实例；过期关闭行会被注销，保留中的关闭行仍可返回，须检查其连接状态。
	bool SelectSvr(int svrid, int privateid, S_SVR_ROUTE &svr);

	/// 函数名: SelectASvr
	/// 编程  : 王明松 2009-10-27 15:01:11
	/// 返回  : bool
	/// 参数  : int svrid
	/// 参数  : S_SVR_ROUTE &svr
	/// 描述  : 根据服务号从本地登记实例中选择一个，允许返回保留中的关闭实例
	// 多实例时优先在线、同等实例轮询，无在线实例时可返回保留中的关闭实例。
	// 单实例快路径直接返回，不执行关闭/超时检查；不能把 true 当成“当前在线”。
	bool SelectASvr(int svrid, S_SVR_ROUTE &svr);

	/// 函数名: UnRegisterSvr
	/// 编程  : 王明松 2009-10-27 14:57:43
	/// 返回  : bool
	/// 参数  : int svrid
	/// 参数  : int privateid
	/// 描述  : 取消服务的注册
	// 从本地服务实例表注销并释放其队列；功能目录撤销是另一项操作。
	bool UnRegisterSvr(int svrid, int privateid);

	/// 函数名: CloseSvr
	/// 编程  : 王明松 2009-10-27 14:56:46
	/// 返回  : bool
	/// 参数  : int svrid
	/// 参数  : int privateid
	/// 描述  : 关闭服务
	// 仅将本地服务实例标记为关闭并保留队列；不撤销功能目录，不关闭 socket。
	bool CloseSvr(int svrid, int privateid);

	/// 函数名: RegisterSvr
	/// 编程  : 王明松 2009-10-27 14:41:21
	/// 返回  : bool
	/// 参数  : int svrid      服务ID
	/// 参数  : int privateid  私有ID
	/// 参数  : int index  连接索引
	/// 参数  : CSendQueue **pque  成功注册返回的发送队列
	/// 描述  : 注册服务
	// 登记本地服务身份并经 pque 返回队列；保留期内重连复用队列，在线重复身份返回 false。
	bool RegisterSvr(int svrid, int privateid, int index, CSendQueue **pque);

	// 默认断线保留 300 秒、远端服务有效期 60 秒；共享资源指针等待外部注入。
	CMemDB();
	// 不释放借用的日志/全局配置；各成员表按自己的资源管理规则析构。
	virtual ~CMemDB();

	// 本节点与直连节点表：本节点索引/距离为零；断线直连行也可能暂以零索引保留。
	CDrebTbl m_drebTbl; //连接的通讯平台列表 包括本节点，但index及step为0
	// 仅本机业务服务连接实例及其队列，服务主号+私有号区分实例，不存远端服务连接。
	CSvrTbl m_svrTbl; //注册的服务列表  本节点上注册的服务

	// 从邻居学习的间接节点目录；每行入口索引用于第一跳转发和邻居快照替换。
	CRouteTbl m_routeTbl; //路由表  不是直连的dreb存放于此  即总线路由表

	// 历史值类型成员，虽名含 p 但不是指针；构造时清零，SetLocalDrebInfo 实际写入 m_drebTbl。
	S_DREB_ROUTE m_pLocalDreb; //当前dreb信息

	// 本地/远端服务功能目录，含旧式路由和 V2 投影；拥有独立的服务查询缓存。
	CServiceTbl m_serviceTbl; //交易列表  所有的交易列表，包括本地注册的交易

	// 广播订阅索引，供消息处理模块维护及分发使用；与节点广播目标集合用途不同。
	CSubscribeTbl m_subscribe; //广播订阅表
	// 借用外部日志对象，不在本类删除；SetPara 将该指针同步给各成员表。
	CIErrlog *m_pLog;

	// 借用全局资源，读取队列容量、最大跳数、级联模式及 V2 Engine；登记前须完成注入。
	CGlobalVar *m_pRes;
	// 多个节点/本地实例查询共用的轮询游标，不是各目标独立计数，也未提供原子并发保护。
	unsigned int m_routeCursor;
	// 旧式节点选路缓存：键为 {目的主号, 私有号约束, 排除连接}，值为同等最优记录副本。
	// 空向量缓存未命中，最多容纳约 4096 个查询键；依赖连接/节点目录变更主动清空，无独立 TTL。
	// 服务查询缓存与 V2 路径缓存由各自对象维护，不存放在这里。
	std::map<std::array<int, 3>, std::vector<S_DREB_ROUTE>> m_forwardCache;

protected:
	// 秒：本地服务及直连节点断线后的重连保留窗口；相关查询在需要时延迟淘汰。
	int m_nDeleteTime; //服务过期时间
	// 秒：保存服务目录有效期配置，SetPara 同步给 m_serviceTbl.m_nDeleteTime 执行远端过期判断。
	int m_nServiceDeleteTime; //服务功能过期时间

	// 函数名: AddRoute
	// 编程  : 王明松 2009-10-29 10:13:32
	// 返回  : bool
	// 参数  : S_ROUTE_TBL rt
	// 描述  : 增加一条路由
	// 单条间接路由写入辅助函数，要求已登记直连入口；更新前清转发缓存，不单独标记待发布。
	bool AddRoute(S_DREB_ROUTE rt);

	// 函数名: GetARoute
	// 编程  : 王明松 2009-10-29 11:26:52
	// 返回  : bool
	// 参数  : vector<S_ROUTE_TBL *> rt   无需预先排序，函数自行筛选最优等级
	// 参数  : S_DREB_ROUTE &dreb
	// 描述  : 从路由列表中取出最适合条件的一条路由
	// 无须预排序：过滤关闭行，选最小步数/最大带宽，同等条目轮询，复制整条节点记录。
	bool GetARoute(const std::vector<S_DREB_ROUTE *> &rt, S_DREB_ROUTE &dreb);

	//	bool GetARoute(vector<S_SERVICE_QUERY_RESULT> rt,S_DREB_ROUTE &dreb,S_SVR_ROUTE &svr);
	// 函数名: GetARoute
	// 编程  : 王明松 2009-10-29 11:26:52
	// 返回  : bool
	// 参数  : vector<S_DREB_ROUTE> rt  当前使用两遍扫描选最优，无需依赖排序
	// 参数  : S_DREB_ROUTE &dreb
	// 描述  : 从路由列表中取出最适合条件的一条路由
	//	bool GetARoute(vector<S_DREB_ROUTE *>& rt,S_DREB_ROUTE &dreb);

	// 从服务行选一个并清零/填写节点路由字段，不提供队列及完整服务身份，索引可能为 V2 投影键。
	bool GetARoute(const std::vector<S_SERVICE_ROUTE *> &rt, S_DREB_ROUTE &dreb);
	// 同一最优/轮询规则，复制完整服务记录；输入指针只在本次调用内使用。
	bool GetARoute(const std::vector<S_SERVICE_ROUTE *> &rt, S_SERVICE_ROUTE &dreb);
};

#endif // !defined(AFX_MEMDB_H__8CF47224_C394_4279_858C_0ED49F03E2A5__INCLUDED_)
