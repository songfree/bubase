// 【接口与状态说明】
// 实现详见 MsgProcThread.cpp 的模块说明；本类把内部事件分发、协议命令处理和转发策略组织在一起。
// 消息从 PoolModule 进入 Run(msg)，可能由独立线程 Run() 取队列，也可能在收发事件循环内直接处理。
// 共享对象由 SetGlobalVar 注入，本类借用它们；消息由处理分支、发送接口或队列接管/释放。
// 启用 V2 时必须由同一事件循环串行使用，不能因继承 CBF_Thread 就假设 Engine 支持并发访问。
// 快照组装状态按连接保存，V2 投影状态按源节点保存；连接重建时不能复用旧快照身份。

// MsgProcThread.h: interface for the CMsgProcThread class.
//
//////////////////////////////////////////////////////////////////////

#if !defined(AFX_MSGPROCTHREAD_H__56614FBC_0A67_43E7_A8B2_51D6CBB36441__INCLUDED_)
#define AFX_MSGPROCTHREAD_H__56614FBC_0A67_43E7_A8B2_51D6CBB36441__INCLUDED_

#if _MSC_VER > 1000
#pragma once
#endif // _MSC_VER > 1000

//消息处理线程
#include "public.h"
#include "IErrLog.h"
#include "DrebPubDefine.h"
#include "BF_SocketTcp.h"
#include "DrebEndian.h"
#include "MemDB.h"
#include "GlobalVar.h"
#include "SocketMgr.h"
#include "BF_BufferPool.h"
#include "BF_Thread.h"
#include "PoolData.h"
#include "BF_Xml.h"
#include <map>
#include <array>

// 成员函数中的 index 通常表示真实 socket 下标；只有明确说明的 V2 投影键使用高位标识。
class CMsgProcThread : public CBF_Thread
{
public:
	// 推进 V2 周期工作：源状态发布、邻居同步、到期清理和服务目录投影。
	void CascadeTick();
	// 向一个直连 V2 邻居发送记录；compact=true 仅发送版本/时间/摘要。
	void CascadeSend(int index, const drebv2::Record &record, bool compact = false);
	// 向所有 V2 邻居发送同一记录；excluded=-1 表示不排除来路。
	void CascadeFlood(const drebv2::Record &record, int excluded = -1, bool compact = false);
	// 把可达远端源的服务投影进 ServiceTbl，按拓扑/内容/租约变化区别更新。
	void CascadeProject();
	// 消费 STATE 类型的源记录通知及全量回拉请求，结束后释放输入消息。
	void CascadeReceive(S_DREB_RSMSG *msg);
	// true=消息已消费；false=到达本机，应继续普通命令处理。
	bool CascadeTransit(S_DREB_RSMSG *msg);
	// 发送 V2 应答；已知断链或当前发送失败时只重选未走后缀，成功后转移消息所有权。
	void ForwardV2Response(S_DREB_RSMSG *msg, int nextIndex);
	void FlushResponseFailover();
	// true=已接管原广播；false=继续普通广播分发；配置目标转发由 TransDestBc 单独处理。
	bool CascadeBroadcast(S_DREB_RSMSG *msg, bool isaffirm);
	// 秒级调度时间与最近一次周期补同步时间，均为本处理器的本地状态。
	uint32_t m_cascadeTick = 0, m_cascadeSync = 0;
	// 上轮观察到的连接索引 -> 对端身份，用来检测新邻居或同索引换对端。
	std::map<int, drebv2::Node> m_cascadePeers;
	// 上次已完成服务投影的 Engine.m_nGeneration；初值全 1，使首次检查进入投影。
	uint64_t m_cascadeProjection = ~uint64_t(0);
	// 已经写入 ServiceTbl 的远端源集合；源消失后仍需据此删除旧投影。
	std::set<drebv2::Node> m_cascadeProjected;
	void PrintServiceRoute();
	void PrintRoute();

	// 函数名: OnCmdUnReqTx
	// 编程  : 王明松 2016-1-13 8:42:19
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 取消服务的交易注册
	void OnCmdUnReqTx(S_DREB_RSMSG *msg);

	void OnMsgMonitor(S_DREB_RSMSG *msg);

	void LogDrebHead(int loglevel, DREB_HEAD head, const char *msg, const char *filename, int fileline);

	// 函数名: Monitor_ReportStop
	// 编程  : 王明松 2013-3-6 16:44:17
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 停止监控报告
	void Monitor_ReportStop(S_DREB_RSMSG *msg);

	// 函数名: Monitor_ReportStart
	// 编程  : 王明松 2013-3-6 16:44:12
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 启动监控报告
	void Monitor_ReportStart(S_DREB_RSMSG *msg);

	// 函数名: Monitor_ConnInfo
	// 编程  : 王明松 2013-3-6 16:44:08
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 报告dreb连接信息
	void Monitor_ConnInfo(S_DREB_RSMSG *msg);

	// 函数名: Monitor_Report
	// 编程  : 王明松 2013-3-6 16:44:04
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 报告DREB数据转发信息
	void Monitor_Report(S_DREB_RSMSG *msg);

	// 函数名: Monitor_RouteService
	// 编程  : 王明松 2013-3-6 16:44:00
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 交易路由列表
	void Monitor_RouteService(S_DREB_RSMSG *msg);

	// 函数名: Monitor_RouteDreb
	// 编程  : 王明松 2013-3-6 16:43:56
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 节点路由表
	void Monitor_RouteDreb(S_DREB_RSMSG *msg);

	// 函数名: Monitor_CurTxList
	// 编程  : 王明松 2013-3-6 16:43:48
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 当前节点交易列表
	void Monitor_CurTxList(S_DREB_RSMSG *msg);

	// 函数名: Monitor_Host
	// 编程  : 王明松 2013-3-6 16:43:45
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 主机资源信息
	void Monitor_Host(S_DREB_RSMSG *msg);

	// 函数名: Monitor_info
	// 编程  : 王明松 2013-3-6 16:43:41
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : DREB信息
	void Monitor_info(S_DREB_RSMSG *msg);

	// 函数名: OnCmdMonitorBpc
	// 编程  : 王明松 2013-3-4 15:20:41
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : bpc监控交易
	void OnCmdMonitorBpc(S_DREB_RSMSG *msg);

	// 函数名: OnCmdMonitor
	// 编程  : 王明松 2013-3-4 15:20:14
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : dreb监控交易
	void OnCmdMonitorDreb(S_DREB_RSMSG *msg);

	// 函数名: SetGlobalVar
	// 编程  : 王明松 2010-7-22 14:36:50
	// 返回  : bool
	// 参数  : CGlobalVar *pVar
	// 参数  : CSocketMgr *sockmgr
	// 参数  : CMemDB *pMemDb
	// 参数  : CPoolBuffer *pool
	// 描述  : 设置全局参数
	// 只保存资源指针，不转移所有权；配置和共享模块应在处理消息前完成初始化。
	bool SetGlobalVar(CGlobalVar *pVar, CSocketMgr *sockmgr, CMemDB *pMemDb, CBF_BufferPool *pool, CPoolData *msgqueue);

	/// 函数名: Run
	/// 编程  : 王明松 2009-8-3 10:44:00
	/// 返回  : int
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 消息处理方法
	// 内部事件总入口；返回值不是业务返回码，调用后输入消息由下游分支接管。
	int Run(S_DREB_RSMSG *msg);

	CMsgProcThread();
	virtual ~CMsgProcThread();

	char m_errMsg[256];

	// 消息处理线程编号，用于日志；不是本次请求的连接索引。
	int m_nIndex;

	std::string GetDrebCmdType(int cmdtype);
	std::string GetDrebSockType(int socktype);
	std::string GetIndexFlag(int index);

	// 这组计数当前在普通 DPABC 分发结束处累加，不能直接当作全部 V2 广播的统计。
	UINT64_ m_nTotalAbc; //总共发送广播数
	UINT64_ m_nTotalUs; //转发广播总共耗时

	UINT64_ t_nBeginUs; //开始us
	UINT64_ t_nEndUs; //结束us
	// 最终发送出口；必须先保存上下文，再 SendMsg，最后用新池块构造必要的确认或错误。
	void ForwardRequest(S_DREB_RSMSG *msg, int index, bool isaffirm);

protected:
	// 函数名: TransBroadCast
	// 编程  : 王明松 2010-9-7 14:25:23
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 参数  : bool isaffirm=true
	// 描述  : 广播信息
	// 负责范围展开及本地订阅/服务分发，接管原消息；配置目标复制由 TransDestBc 事先执行。
	void TransBroadCast(S_DREB_RSMSG *msg, bool isaffirm = true);

	// 将收到的本节点广播复制转发到配置的总线节点，与级联协议模式无关。
	// 仅发送新副本，原 msg 继续由广播命令入口交给后续分发，不在此处释放。
	void TransDestBc(S_DREB_RSMSG *msg);

	// 函数名: TransMsgAns
	// 编程  : 王明松 2010-9-7 14:25:19
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 转发应答,通讯转发应答数据
	// 依据原请求的 s_Sinfo 返回源连接；本地连接还需校验时间戳，防止复用下标串线。
	void TransMsgAns(S_DREB_RSMSG *msg);

	// 函数名: TransMsgRequest
	// 编程  : 王明松 2010-9-7 14:26:20
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 参数  : bool isaffirm
	// 描述  : 转发请求,通讯转发请求数据
	void TransMsgRequest(S_DREB_RSMSG *msg, bool isaffirm);

	// 函数名: RouteMsgRequest
	// 编程  : 王明松 2016-1-13 8:43:09
	// 返回  : int 0 SUCCESS 非0出错码
	// 参数  : S_DREB_RSMSG *msg
	// 参数  : bool isaffirm 是否确认应答
	// 描述  : 请求消息的路由转发
	// 当前签名返回 void，具体错误由下游错误应答处理；isaffirm 是转发确认开关。
	void RouteMsgRequest(S_DREB_RSMSG *msg, bool isaffirm);

	// 函数名: AnsMsg
	// 编程  : 王明松 2010-9-7 14:27:03
	// 返回  : bool
	// 参数  : S_DREB_RSMSG *msg
	// 参数  : unsigned short errcode  出错代码
	// 参数  : char *errmsg   出错信息
	// 描述  : 应答数据给请求方
	// 原地构造总线应答并消费消息；PUSH/ABC 等无应答命令走释放分支。
	bool AnsMsg(S_DREB_RSMSG *msg, unsigned short errcode, const char *errmsg);

	// 函数名: OnCmdServiceReg
	// 编程  : 王明松 2010-9-7 14:24:19
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 本地的服务注册
	// 先校验注册实例属于发送连接，分片完整后才加入功能表；未完成时保留原有效目录。
	void OnCmdServiceReg(S_DREB_RSMSG *msg);

	// 函数名: OnCmdUnServiceReg
	// 编程  : 王明松 2014-12-12 9:56:02
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 取消交易注册
	// 取消功能并补回功能号 0 的实例占位项，服务连接本身继续存在。
	void OnCmdUnServiceReg(S_DREB_RSMSG *msg);

	// 函数名: OnCmdService
	// 编程  : 王明松 2010-9-7 14:27:30
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 其它dreb上的服务路由
	// 旧协议邻居目录按连接组装；V2 STATE 同步走 CascadeReceive，不复用本函数解析格式。
	void OnCmdService(S_DREB_RSMSG *msg);

	// 函数名: OnCmdDpPost
	// 编程  : 王明松 2010-9-7 14:28:09
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 处理DPPOST可靠推送消息
	void OnCmdDpPost(S_DREB_RSMSG *msg);

	// 函数名: OnCmdDpPush
	// 编程  : 王明松 2010-9-7 14:28:28
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 处理DPPUSH不可靠推送消息
	void OnCmdDpPush(S_DREB_RSMSG *msg);

	// 函数名: OnCmdDpABc
	// 编程  : 王明松 2010-9-7 14:28:49
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 处理DPABC无回应广播
	void OnCmdDpABc(S_DREB_RSMSG *msg);

	// 函数名: OnCmdDpBc
	// 编程  : 王明松 2010-9-7 14:29:39
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 处理DPBC有回应广播
	void OnCmdDpBc(S_DREB_RSMSG *msg);

	// 函数名: OnCmdDpACall
	// 编程  : 王明松 2010-9-7 14:29:53
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 处理DPACALL无回应调用消息
	// 当前实现传入 isaffirm=true，表示异步调用需要总线确认，不等待最终业务执行结果。
	void OnCmdDpACall(S_DREB_RSMSG *msg);

	// 函数名: OnCmdDpCall
	// 编程  : 王明松 2010-9-7 14:30:24
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 处理DPCALL有回应调用消息
	void OnCmdDpCall(S_DREB_RSMSG *msg);

	// 函数名: AnsConnect
	// 编程  : 王明松 2010-7-22 15:35:38
	// 返回  : bool
	// 参数  : S_DREB_RSMSG *msg
	// 参数  : unsigned short errcode
	// 参数  : char *errmsg
	// 描述  : 应答给连接方
	// V2 协商成功标识放在应答载荷中；CMD_CONNECT 请求和应答均保持原总线帧格式。
	bool AnsConnect(S_DREB_RSMSG *msg, unsigned short errcode, const char *errmsg);

	/// 函数名: OnCmdDelNode
	/// 编程  : 王明松 2009-8-3 10:45:39
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 注销数据总线节点节点
	void OnCmdDelNode(S_DREB_RSMSG *msg);

	/// 函数名: OnCmdDelSvr
	/// 编程  : 王明松 2009-8-3 10:44:58
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 注销服务
	void OnCmdDelSvr(S_DREB_RSMSG *msg);

	/// 函数名: OnCmdRoute
	/// 编程  : 王明松 2009-8-3 10:44:40
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 路由通知
	void OnCmdRoute(S_DREB_RSMSG *msg);

	/// 函数名: AcceptDreb
	/// 编程  : 王明松 2009-8-3 10:44:29
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 接受数据总线节点的级连
	void AcceptDreb(S_DREB_RSMSG *msg);

	/// 函数名: AcceptSvr
	/// 编程  : 王明松 2009-8-3 10:44:20
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 接受服务的连接
	void AcceptSvr(S_DREB_RSMSG *msg);

	/// 函数名: AcceptClient
	/// 编程  : 王明松 2009-8-3 10:44:09
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 接受客户端的连接
	void AcceptClient(S_DREB_RSMSG *msg);

	// 函数名: OnCmdConnect
	// 编程  : 王明松 2009-11-26 10:07:51
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 接收对端的连接注册，根据连接类型分别调用AcceptSvr、AcceptClient、AcceptDreb
	void OnCmdConnect(S_DREB_RSMSG *msg);

	// 函数名: SendService
	// 编程  : 王明松 2010-7-29 10:07:32
	// 返回  : void
	// 参数  : int index dreb连接序号
	// 参数  : vector<S_SERVICE_ROUTE> rtlist
	// 描述  : 发送服务路由
	// 旧格式服务目录发送；总片数、零起算片号和统一 serial 用于接收端判断完整性。
	void SendService(int index, std::vector<S_SERVICE_ROUTE *> rtlist);

	// 函数名: OnMsgService
	// 编程  : 王明松 2010-7-26 15:40:13
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 发送服务列表通知
	void OnMsgServiceRoute(S_DREB_RSMSG *msg);

	// 函数名: OnMsgRoute
	// 编程  : 王明松 2009-10-30 9:16:23
	// 返回  : void
	// 参数  : S_DREB_RSMSG *msg
	// 描述  : 处理发送路由消息
	void OnMsgRoute(S_DREB_RSMSG *msg);

	/// 函数名: OnMsgClose
	/// 编程  : 王明松 2009-5-25 14:47:12
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 处理关闭连接消息
	void OnMsgClose(S_DREB_RSMSG *msg);

	/// 函数名: OnMsgRead
	/// 编程  : 王明松 2009-5-25 14:47:27
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 处理接收到的数据，并根据数据类型进行处理
	// 此处接到的是去掉 V2 外层前缀的内层报文；V2 路径仍保存在消息扩展 Meta 中。
	void OnMsgRead(S_DREB_RSMSG *msg);

	/// 函数名: OnMsgRead
	/// 编程  : 王明松 2022-6-14 11:30:10
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 处理服务订阅广播
	void OnCmdSubscribe(S_DREB_RSMSG *msg);

	/// 函数名: OnMsgRead
	/// 编程  : 王明松 2022-6-14 11:30:10
	/// 返回  : void
	/// 参数  : S_DREB_RSMSG *msg
	/// 描述  : 处理服务取消订阅广播
	void OnCmdUnSubscribe(S_DREB_RSMSG *msg);

	// 无参 Run 是线程消费循环，有参 Run(msg) 是事件分派；V2 使用后一入口在事件循环内串行处理。
	virtual int Run();
	virtual bool InitThreadInstance();
	virtual void ExitThreadInstance();

protected:
	// 函数名: RouteMsgRequestByFunc
	// 编程  : 王明松 2016-1-13 8:48:37
	// 返回  : int
	// 参数  : S_DREB_RSMSG *msg
	// 参数  : bool isaffirm  是否发送确认应答
	// 描述  : 通过交易路由
	// 当前签名返回 void，并复用按服务解析的流程固定具体目标；不返回整数错误码。
	void RouteMsgRequestByFunc(S_DREB_RSMSG *msg, bool isaffirm);

	// 函数名: RouteMsgRequestBySvr
	// 编程  : 王明松 2016-1-13 8:48:34
	// 返回  : int
	// 参数  : S_DREB_RSMSG *msg
	// 参数  : bool isaffirm 是否发送确认应答
	// 描述  : 通过服务路由
	// 先解析具体服务/总线身份，再交给节点选路或本地服务连接发送；当前返回类型为 void。
	void RouteMsgRequestBySvr(S_DREB_RSMSG *msg, bool isaffirm);

	// 函数名: RouteMsgRequestByDreb
	// 编程  : 王明松 2016-1-13 8:48:30
	// 返回  : int
	// 参数  : S_DREB_RSMSG *msg
	// 参数  : bool isaffirm 是否发送确认应答
	// 描述  : 通过总线节点路由
	// 本地目标只查本地服务，远端选择真实下一跳并限制请求跳数；当前返回类型为 void。
	void RouteMsgRequestByDreb(S_DREB_RSMSG *msg, bool isaffirm);

	//	DREB_HEAD m_pRsMsgHead;

	// 用于连接/服务等载荷字段转换；原 DREB 头的线格式转换由 SocketInfo 完成。
	CDrebEndian m_pDrebEndian;

	// 共享日志接口，SetGlobalVar 从公共配置对象中取得。
	CIErrlog *m_log;

	//CBF_SimpleLog m_pLogRoute;

	CBF_Date_Time m_datetime;

	CBF_SocketTcp m_tcpSocket;
	// 以下配置、路由库、连接管理器、消息池与事件队列都是外部持有的共享对象。
	CGlobalVar *m_pRes;
	CMemDB *m_pMemDb;
	CSocketMgr *m_pSocketMgr;
	// 消息池实际块包含 drebv2::Message 扩展；消息分配使用 drebv2::Alloc，释放仍回到同一池。
	CBF_BufferPool *m_pMemPool;
	CPoolData *m_pMsgQueue;

	// 旧服务目录与本地注册的分片组装状态，按真实连接索引存储。
	// 不要与 Engine.m_mapPending 混淆：后者按源节点身份组装 V2 记录，可从不同邻居收到相同源内容。
	struct ServiceSnapshot
	{
		// 当前快照所属的连接时间戳，防止连接下标复用后继续拼接旧片。
		int connecttime;
		// 旧总线服务快照的统一流水；本地注册组装路径不使用这个字段比较版本。
		unsigned int serial;
		// total 是声明的总片数，next 是下一片期待的零起算片号。
		unsigned short total, next;
		// 本轮组装开始时刻，用于收到后续片时执行 60 秒超时检查。
		time_t started;
		// 已解析且连续收到的临时行，收齐后才转入有效表；尚未完成时不是可用路由。
		std::vector<S_SERVICE_ROUTE> routes;
	};
	// 其他总线发布的旧协议服务快照，身份还包含 serial。
	std::map<int, ServiceSnapshot> m_serviceSnapshots;
	// 本地服务功能注册的分片，需验证实例绑定和连接时间，不与远端快照共用状态。
	std::map<int, ServiceSnapshot> m_registrationSnapshots;

	// LogDrebHead 的可复用格式化缓冲；日志辅助状态，不承载实际网络消息。
	char m_headMsg[8192];
};

#endif // !defined(AFX_MSGPROCTHREAD_H__56614FBC_0A67_43E7_A8B2_51D6CBB36441__INCLUDED_)
