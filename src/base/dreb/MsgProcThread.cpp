// 【消息处理模块阅读说明】
// 本模块承接 PoolModule 投递的内部事件，负责连接身份登记、路由/服务目录维护、
// 业务请求与应答转发、广播/订阅分发以及监控命令；实际 socket 收发在 SocketInfo 中完成。
//
// 两层分发入口：
//   Run(msg) 按 msghead.msgtype 分派内部事件；OnMsgRead 再按 message.head.cCmd 分派协议命令。
//   MSG_ROUTE/MSG_SERVICE 是本机触发“向外发布目录”的事件，CMD_ROUTER/CMD_SERVICE 是线上命令。
//   两组名称相近，但一组用于内部调度，另一组用于解释网络报文，不要混用。
//
// 线程与报文边界：
//   普通模式可由 Run() 从消息队列取事件；muthread=0 时由 PoolModule 直接调用 Run(msg)。
//   启用 V2 要求 muthread=0，Engine 的目录、路径缓存和服务投影由同一事件循环串行维护。
//   到达本模块前，GetRecvData 已完成拆包、去除 V2 外层前缀以及原 DREB 头的字节序转换。
//   msg->message 只有原 DREB 头和载荷，V2 路径单独放在 drebv2::Ext(msg) 中。
//   原总线与 V2 的线上多字节字段均使用固定小端；此处访问的整数按宿主字节序使用。
//
// 消息所有权约定：
//   msg 来自共享消息池；处理分支应转交发送接口、交给另一个处理函数，或 PoolFree。
//   SendMsg 接管消息块，失败时也可能已释放；调用之后不能再读取或再次释放同一指针。
//   广播需要多个独立副本；drebv2::Alloc 同时重置副本的 V2 元数据，不能只复制原指针。
//   TransDestBc 只转发副本并保留原消息；CascadeTransit/CascadeBroadcast 返回 true 表示已处理。
//
// 业务语义与建议阅读顺序：
//   cRaflag=0 为请求、1 为应答；isaffirm 表示总线转发确认，不等于最终服务执行成功。
//   请求：OnCmdDp* -> RouteMsgRequest -> 按节点/服务/功能选路 -> ForwardRequest。
//   应答：TransMsgAns 根据原 s_Sinfo 找到请求源；V2 中继优先沿报文中的既定路径转发。
//   广播：先 TransDestBc 执行配置规则，再由 CascadeBroadcast/TransBroadCast 展开与本地分发。
//   服务同步：旧协议 SendService/OnCmdService；V2 则由 CascadeTick/Receive/Project 配合 Engine 完成。
// 级连控制消息更新目录，业务消息沿已确定的简单路径转发。
// 发送接口接管消息池缓冲；调用返回后如需构造应答，必须使用事先保存的上下文。

// MsgProcThread.cpp: implementation of the CMsgProcThread class.
//
//////////////////////////////////////////////////////////////////////

#include "MsgProcThread.h"
#include "GlobalVar.h"
#include "SocketMgr.h"
#include "BF_BufferPool.h"
#include "MemDB.h"
#include "dreberrcode.h"
#include "Dreb_Timer.h"

extern char g_VERSION[20];
extern CDreb_Timer g_pDrebTimer;

#ifdef _WINDOWS
#define INT64PFM "%I64d"
#else
#define INT64PFM "%lld"
#endif
//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

// 构造消息处理器，只初始化本对象的指针与统计计数；实际公共资源稍后由 SetGlobalVar 注入。
// 级联计数及快照容器的默认状态在头文件成员初始化中定义。
CMsgProcThread::CMsgProcThread()
{
	memset(m_errMsg, 0, sizeof(m_errMsg));
	m_pRes = NULL;
	m_pMemDb = NULL;
	m_pSocketMgr = NULL;
	m_pMemPool = NULL;
	m_pMsgQueue = NULL;
	//	memset(&m_pRsMsgHead,0,sizeof(DREB_HEAD));
	m_nIndex = 0;
	m_nTotalAbc = 0; //总共发送广播数
	m_nTotalUs = 0; //转发广播总共耗时
}

// 清空借用的公共资源指针；本类不拥有共享配置、路由库、SocketMgr 或消息池的生命周期。
// 线程停止/等待和全局资源销毁由外部启动模块负责，此处不执行 delete。
CMsgProcThread::~CMsgProcThread()
{
	m_pRes = NULL;
	m_pMemDb = NULL;
	m_pSocketMgr = NULL;
	m_pMemPool = NULL;
	m_pMsgQueue = NULL;
}
// 线程结束钩子，当前没有额外清理；实际关闭顺序由外部模块和事件处理分支负责。
void CMsgProcThread::ExitThreadInstance()
{
	return;
}
// 线程初始化钩子，当前直接成功；调用 Run 前仍须完成 SetGlobalVar。
bool CMsgProcThread::InitThreadInstance()
{
	return true;
}
// 独立消息处理线程的消费循环：取一条内部消息，再交给 Run(msg) 完成分派。
// Run(msg) 的下游负责接管或释放消息；此循环不在处理后统一 PoolFree，以免重复释放。
// V2 使用单线程事件循环，这个无参重载主要对应旧模式的处理线程配置。
int CMsgProcThread::Run()
{
	S_DREB_RSMSG *data = NULL;
	m_log->LogMp(LOG_INFO, __FILE__, __LINE__, "启动消息处理线程 index[%d] g_bIsExit[%d]", m_nIndex, m_pRes->g_bIsExit);
	while (!m_pRes->g_bIsExit)
	{
		data = m_pMsgQueue->GetData();
		if (data != NULL)
		{
			Run(data);
		}
	}
	m_log->LogMp(LOG_INFO, __FILE__, __LINE__, "停止消息处理线程 index[%d] g_bIsExit[%d]", m_nIndex, m_pRes->g_bIsExit);
	return 0;
}
// 将已识别的命令字转为日志名称；未知命令返回空字符串，不负责验证或分发报文。
std::string CMsgProcThread::GetDrebCmdType(int cmdtype)
{
	switch (cmdtype)
	{

	case CMD_ROUTER: //1  //数据总线节点发送路由通知的命令字
		return "CMD_ROUTER";
	case CMD_DEL_NODE: //2  //数据总线节点之间取消数据总线节点的命令字,只发送至主动连接的数据总线节点
		return "CMD_DEL_NODE";
	case CMD_DEL_SVR: //3  //服务端取消注册服务的命令字
		return "CMD_DEL_SVR";
	case CMD_PING: //4  //心跳请求的命令字
		return "CMD_PING";
	case CMD_CONNECT: //5  //连接注册
		return "CMD_CONNECT";
	case CMD_SERVICE: //6  //服务路由
		return "CMD_SERVICE";
	case CMD_REGSERVICE: //7  //注册服务
		return "CMD_REGSERVICE";
	case CMD_DPCALL: //8  //数据总线节点同步调用 要求最终处理完成后应答
		return "CMD_DPCALL";
	case CMD_DPACALL: //9  //数据总线节点异步调用 要求接收到的数据总线节点发送至服务后确认应答
		return "CMD_DPACALL";
	case CMD_DPBC: //10  //数据总线节点广播，即将信息发给指定数据总线节点上所有注册的服务,要求数据总线节点应答
		return "CMD_DPBC";
	case CMD_DPABC: //11  //数据总线节点广播，即将信息发给指定数据总线节点上所有注册的服务,不要求数据总线节点应答
		return "CMD_DPABC";
	case CMD_DPPUSH: //12 //数据总线节点推送，无须应答
		return "CMD_DPPUSH";
	case CMD_DPPOST: //13 //数据总线节点投递，要求接收到的数据总线节点应答
		return "CMD_DPPOST";
	case CMD_UNREGSERVICE: //14 //取消交易注册
		return "CMD_UNREGSERVICE";
	case CMD_MONITOR_DREB: //15 //数据总线节点监控
		return "CMD_MONITOR_DREB";
	case CMD_MONITOR_BPC: //16 //BPC节点监控
		return "CMD_MONITOR_BPC";
	case CMD_DPBC_UNREGTX: //17 //取消服务的交易注册广播
		return "CMD_DPBC_UNREGTX";
	default:
		return "";
	}
}
// 将 socket 角色转为日志名称；SOCK_DREB 表示对端主动连入，SOCK_TODREB 表示本机主动连出。
// 两者均属于总线连接，存储对端身份的成员分别是 m_s_conn 和 m_s_center。
std::string CMsgProcThread::GetDrebSockType(int socktype)
{
	switch (socktype)
	{
	case SOCK_CLI: //2  //客户端
		return "SOCK_CLI";
	case SOCK_DREB: //3      //其它数据总线节点到本数据总线节点的连接
		return "SOCK_DREB";
	case SOCK_SRV: //4      //注册的服务端
		return "SOCK_SRV";
	case SOCK_TODREB: //5      //和其它数据总线节点节点的连接
		return "SOCK_TODREB";
	case SOCK_SLOT: //6      //注册的通讯槽
		return "SOCK_SLOT";
	case SOCK_LISTEN: //7      //侦听端口
		return "SOCK_LISTEN";
	default:
		return "";
	}
}

// 为有效连接生成服务或对端总线身份文本；仅供日志使用，不选择下一跳，也不改变连接。
std::string CMsgProcThread::GetIndexFlag(int index)
{
	if (!m_pSocketMgr->AffirmIndex(index))
	{
		return "";
	}
	char tmpchar[40];
	switch (m_pSocketMgr->at(index)->m_nType)
	{
	case SOCK_SRV:
		sprintf(tmpchar,
		        "SVR=%d,%d",
		        m_pSocketMgr->at(index)->m_s_srv.nSvrMainId,
		        m_pSocketMgr->at(index)->m_s_srv.cSvrPrivateId);
		return tmpchar;
	case SOCK_TODREB:
		sprintf(tmpchar,
		        "DREB=%d,%d",
		        m_pSocketMgr->at(index)->m_s_center.nNodeId,
		        m_pSocketMgr->at(index)->m_s_center.cNodePrivateId);
		return tmpchar;
	case SOCK_DREB:
		sprintf(tmpchar,
		        "DREB=%d,%d",
		        m_pSocketMgr->at(index)->m_s_conn.nNodeId,
		        m_pSocketMgr->at(index)->m_s_conn.cNodePrivateId);
		return tmpchar;
	default:
		return "";
	}
}

// 内部事件总入口，参数 msghead 中的 msgtype 由 PoolModule 填写。
// 每个 case 将消息所有权交给对应处理函数；未知事件在本函数释放。
// 返回 0 只是调度函数的结束状态，不表示报文已经发送或业务处理成功。
int CMsgProcThread::Run(S_DREB_RSMSG *msg)
{
	//处理消息
	switch (msg->msghead.msgtype)
	{
	case MSG_READ: //从socket收到的数据，根据命令字分别进行处理
		m_log->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "处理一条MSG_READ消息");
		OnMsgRead(msg);
		break;
	case MSG_CLOSE: //连接断开的消息
		m_log->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "处理一条MSG_CLOSE消息");
		OnMsgClose(msg);
		break;
	case MSG_ROUTE: //发送dreb节点路由的消息
		m_log->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "处理一条MSG_ROUTE消息");
		OnMsgRoute(msg);
		break;
	case MSG_SERVICE: //发送交易路由的消息
		m_log->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "处理一条MSG_SERVICE消息");
		OnMsgServiceRoute(msg);
		break;
	case MSG_MONITOR: //发送监控信息的消息
		m_log->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "处理一条MSG_MONITOR消息");
		OnMsgMonitor(msg);
		break;
	default:
		m_log->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "消息命令字不符 %d", msg->msghead.msgtype);
		m_pMemPool->PoolFree(msg);
		break;
	}
	return 0;
}

// 处理异步关闭事件，先用 connecttime 判断事件是否仍属于当前这一次连接。
// 同一个 index 可被断线重连复用，旧事件不能删除新连接的服务、订阅或半成品快照。
// 服务断开撤销本地功能和订阅；总线断开撤销来路目录并触发路由发布。
// 总线分支将原消息交给 OnMsgRoute 继续消费，其他分支在本函数结束消息生命周期。
void CMsgProcThread::OnMsgClose(S_DREB_RSMSG *msg)
{
	// 连接索引只是槽位；时间戳才区分同一槽位先后承载的两次连接，先校验再清表。
	if (m_pSocketMgr->at(msg->msghead.index)->m_nConntime != msg->msghead.connecttime)
	{
		m_log->LogMp(LOG_WARNNING,
		             __FILE__,
		             __LINE__,
		             "关闭连接标识不符 index=%d %d!=%d",
		             msg->msghead.index,
		             msg->msghead.connecttime,
		             m_pSocketMgr->at(msg->msghead.index)->m_nConntime);
		m_pMemPool->PoolFree(msg);
		return;
	}
	// 丢弃该次连接尚未完成的两类快照，避免后续重连片段与旧连接拼接。
	m_serviceSnapshots.erase(msg->msghead.index);
	m_registrationSnapshots.erase(msg->msghead.index);
	m_pRes->g_bServiceRouteDirty = true;
	switch (m_pSocketMgr->at(msg->msghead.index)->m_nType)
	{
	case SOCK_SRV:
		//关闭服务
		if (!m_pMemDb->CloseSvr(m_pSocketMgr->at(msg->msghead.index)->m_s_srv.nSvrMainId,
		                        m_pSocketMgr->at(msg->msghead.index)->m_s_srv.cSvrPrivateId))
		{
			m_log->LogMp(LOG_WARNNING,
			             __FILE__,
			             __LINE__,
			             "关闭时服务[%d %d]不存在",
			             m_pSocketMgr->at(msg->msghead.index)->m_s_srv.nSvrMainId,
			             m_pSocketMgr->at(msg->msghead.index)->m_s_srv.cSvrPrivateId);
		}
		//取消本地服务功能表
		m_pMemDb->UnRegisterService(m_pRes->g_nDrebId,
		                            m_pRes->g_nDrebPrivateId,
		                            m_pSocketMgr->at(msg->msghead.index)->m_s_srv.nSvrMainId,
		                            m_pSocketMgr->at(msg->msghead.index)->m_s_srv.cSvrPrivateId);
		//取消广播订阅
		m_pMemDb->m_subscribe.UnSubscribe(msg->msghead.index);
		m_pSocketMgr->at(msg->msghead.index)->OnClose("断开连接", __FILE__, __LINE__);
		if (m_pRes->g_nRegOtherDreb == 1) //向其它总线注册
		{
			m_pRes->g_bServiceRouteDirty = true;
		}
		m_pMemPool->PoolFree(msg);
		return;
	case SOCK_TODREB:
		if (!m_pMemDb->CloseDreb(m_pSocketMgr->at(msg->msghead.index)->m_s_center.nNodeId,
		                         m_pSocketMgr->at(msg->msghead.index)->m_s_center.cNodePrivateId,
		                         msg->msghead.index))
		{
			m_log->LogMp(LOG_WARNNING,
			             __FILE__,
			             __LINE__,
			             "关闭本端主动连接的数据总线节点[%d %d]不存在",
			             m_pSocketMgr->at(msg->msghead.index)->m_s_center.nNodeId,
			             m_pSocketMgr->at(msg->msghead.index)->m_s_center.cNodePrivateId);
		}
		//删除此连接过来的交易路由
		m_pMemDb->DeleteServiceByIndex(msg->msghead.index);
		m_pSocketMgr->at(msg->msghead.index)->OnClose("断开连接", __FILE__, __LINE__);
		// OnMsgRoute 会消费这个关闭事件消息；转交后直接 return，不在此处再次释放。
		OnMsgRoute(msg);
		return;
	case SOCK_DREB:
		if (!m_pMemDb->CloseDreb(m_pSocketMgr->at(msg->msghead.index)->m_s_conn.nNodeId,
		                         m_pSocketMgr->at(msg->msghead.index)->m_s_conn.cNodePrivateId,
		                         msg->msghead.index))
		{
			m_log->LogMp(LOG_WARNNING,
			             __FILE__,
			             __LINE__,
			             "关闭对端主动连接的数据总线节点[%d %d]不存在",
			             m_pSocketMgr->at(msg->msghead.index)->m_s_center.nNodeId,
			             m_pSocketMgr->at(msg->msghead.index)->m_s_center.cNodePrivateId);
		}
		//删除此连接过来的交易路由
		m_pMemDb->DeleteServiceByIndex(msg->msghead.index);
		m_pSocketMgr->at(msg->msghead.index)->OnClose("断开连接", __FILE__, __LINE__);
		OnMsgRoute(msg);
		return;
	case SOCK_LISTEN:
		break;
	default:
		m_pSocketMgr->at(msg->msghead.index)->OnClose("断开连接", __FILE__, __LINE__);
		break;
	}
	m_pMemPool->PoolFree(msg);
	return;
}

// 响应本机 MSG_ROUTE，向邻居发布节点可达性目录；它不是处理收到的 CMD_ROUTER。
// 启用级联时先推进 CascadeTick；模式 2 完全交由 V2 发布，模式 1 仍向旧协议邻居发送旧格式。
// 旧格式按目标连接过滤来路信息，序列化节点号/跳数/带宽；空列表也须发送以撤销旧目录。
// 无论是否实际发出新报文，输入的内部事件 msg 都由本函数消费。
void CMsgProcThread::OnMsgRoute(S_DREB_RSMSG *msg)
{
	// 级联模式 0=仅旧协议，1=协商兼容，2=仅 V2；模式决定发布路径而非改变内部事件类型。
	if (m_pRes->g_nCascadeMode)
	{
		CascadeTick();
		if (m_pRes->g_nCascadeMode == 2)
		{
			m_pMemPool->PoolFree(msg);
			return;
		}
	}

	S_DREB_ROUTE *data = NULL;
	std::vector<S_DREB_ROUTE *> rtlist;
	std::vector<S_DREB_ROUTE *> dp;

	std::string msginfo;
	char tmpchar[500];
	char msghead[500];
	//取所有的连接的DREB信息，不含本节点
	m_pMemDb->GetAllDreb(dp);
	if (dp.size() < 1)
	{
		m_pMemPool->PoolFree(msg);
		m_log->LogMp(LOG_PROMPT, __FILE__, __LINE__, "无额外的总线连接");
		return;
	}
	m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, "主动发送ROUTE");
	S_DREB_RSMSG *rsmsg = NULL;
	for (unsigned int i = 0; i < dp.size(); i++)
	{
		data = dp[i];
		// V2 邻居从源记录同步获取拓扑，不再接收旧 S_ROUTE_MSG 节点通告。
		if (m_pSocketMgr->at(data->nIndex)->m_bCascadeV2)
			continue;
		if (!data->bIsClose) //连接未关闭
		{
			rtlist.clear();
			//根据dreb连接的索引取得要到这个连接上发送的路由信息
			// GetRouteByIndex 按目标连接排除来路；兼容模式还过滤经 V2 链路学到的旧表条目。
			m_pMemDb->GetRouteByIndex(data->nIndex, rtlist);
			if (m_pRes->g_nCascadeMode)
				rtlist.erase(std::remove_if(rtlist.begin(),
				                            rtlist.end(),
				                            [this](S_DREB_ROUTE *row)
				                            {
					                            CSocketInfo *via = m_pSocketMgr->at(row->nIndex);
					                            return via && via->m_bCascadeV2;
				                            }),
				             rtlist.end());
			if (m_pRes->g_nPrintRoute == 1)
			{
				unsigned short nodeid;
				int privateid;
				if (m_pSocketMgr->at(dp[i]->nIndex)->m_nType == SOCK_TODREB) //本dreb主动连接的
				{
					nodeid = m_pSocketMgr->at(dp[i]->nIndex)->m_s_center.nNodeId;
					privateid = m_pSocketMgr->at(dp[i]->nIndex)->m_s_center.cNodePrivateId;
				}
				else //对方dreb连接过来的
				{
					nodeid = m_pSocketMgr->at(dp[i]->nIndex)->m_s_conn.nNodeId;
					privateid = m_pSocketMgr->at(dp[i]->nIndex)->m_s_conn.cNodePrivateId;
				}
				msginfo = "";

				bzero(tmpchar, sizeof(tmpchar));

				bzero(msghead, sizeof(msghead));
				sprintf(msghead, "发给index[%d] dreb[%d %d]的节点路由信息", dp[i]->nIndex, nodeid, privateid);
				for (unsigned int j = 0; j < rtlist.size(); j++)
				{
					sprintf(tmpchar,
					        "\n   DREB[%d %d] STEP[%d] ",
					        rtlist[j]->nNodeId,
					        rtlist[j]->cNodePrivateId,
					        rtlist[j]->nStep);
					msginfo = msginfo + tmpchar;
				}
				msginfo = msginfo + "\n";
				m_pRes->g_pRouteLog.LogBin(
				    LOG_INFO, __FILE__, __LINE__, msghead, (char *)msginfo.c_str(), msginfo.length());
			}

			if (rtlist.size() > 0)
			{
				//处理路由发送
				rsmsg = drebv2::Alloc(m_pMemPool);
				if (rsmsg == NULL)
				{
					m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
					m_pMemPool->PoolFree(msg);
					return;
				}
				rsmsg->msghead.connecttime = m_pSocketMgr->at(data->nIndex)->m_nConntime;
				rsmsg->msghead.index = data->nIndex;
				bzero(&(rsmsg->message.head), sizeof(DREB_HEAD));
				rsmsg->message.head.cRaflag = 0;
				rsmsg->message.head.cNextFlag = 0;
				rsmsg->message.head.cZip = 0;
				rsmsg->message.head.nLen = 0;
				rsmsg->message.head.cCmd = CMD_ROUTER;
				rsmsg->message.head.s_Sinfo.s_nIndex = data->nIndex;
				rsmsg->message.head.s_Sinfo.s_cNodePrivateId = m_pRes->g_nDrebPrivateId;
				rsmsg->message.head.s_Sinfo.s_nNodeId = m_pRes->g_nDrebId;
				rsmsg->message.head.s_Sinfo.s_nTimestamp = m_pSocketMgr->at(data->nIndex)->m_nConntime;
				// 旧节点快照在此处只编码一个载荷，超出 DREBDATASIZE 就失败；不要与 V2 多片记录混淆。
				if (rtlist.size() * sizeof(S_ROUTE_MSG) > DREBDATASIZE)
				{
					m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "路由表太大，程序出错");
					m_pMemPool->PoolFree(rsmsg);
					m_pMemPool->PoolFree(msg);
					return;
				}
				rsmsg->message.head.nLen = rtlist.size() * sizeof(S_ROUTE_MSG);
				for (unsigned k = 0; k < rtlist.size(); k++)
				{
					S_ROUTE_MSG *tbl = (S_ROUTE_MSG *)(rsmsg->message.buffer + k * sizeof(S_ROUTE_MSG));
					tbl->nNodeId = rtlist[k]->nNodeId;
					m_pDrebEndian.Endian2Comm((unsigned char *)&(tbl->nNodeId), sizeof(tbl->nNodeId));
					tbl->cNodePrivateId = rtlist[k]->cNodePrivateId;
					tbl->nStep = rtlist[k]->nStep;
					tbl->nBandWidth = rtlist[k]->nbandwidth;
					m_pDrebEndian.Endian2Comm((unsigned char *)&(tbl->nBandWidth), sizeof(tbl->nBandWidth));
					m_log->LogMp(
					    LOG_DEBUG + 2,
					    __FILE__,
					    __LINE__,
					    "发送给index=%d nNodeId=%d cNodePrivateId=%d的路由nNodeId=%d cNodePrivateId=%d nStep=%d",
					    data->nIndex,
					    data->nNodeId,
					    data->cNodePrivateId,
					    tbl->nNodeId,
					    tbl->cNodePrivateId,
					    tbl->nStep);
				}
				if (m_pSocketMgr->at(data->nIndex)->SendMsg(rsmsg) == 100)
				{
					m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送CMD_ROUTER出错 %d", data->nIndex);
				}
			}
			// 空目录同样是有效快照，通知邻居删除此前从这条连接学到的间接路由。
			else //没有数据也要发送一个空的
			{
				//处理路由发送
				rsmsg = drebv2::Alloc(m_pMemPool);
				if (rsmsg == NULL)
				{
					m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
					m_pMemPool->PoolFree(msg);
					return;
				}
				bzero(&rsmsg->msghead, sizeof(rsmsg->msghead));
				rsmsg->msghead.index = data->nIndex;
				rsmsg->msghead.connecttime = m_pSocketMgr->at(data->nIndex)->m_nConntime;
				bzero(&(rsmsg->message.head), sizeof(DREB_HEAD));
				rsmsg->message.head.cRaflag = 0;
				rsmsg->message.head.cZip = 0;
				rsmsg->message.head.cNextFlag = 0;
				rsmsg->message.head.nLen = 0;
				rsmsg->message.head.cCmd = CMD_ROUTER;
				rsmsg->message.head.s_Sinfo.s_nIndex = data->nIndex;
				rsmsg->message.head.s_Sinfo.s_cNodePrivateId = m_pRes->g_nDrebPrivateId;
				rsmsg->message.head.s_Sinfo.s_nNodeId = m_pRes->g_nDrebId;
				rsmsg->message.head.s_Sinfo.s_nTimestamp = m_pSocketMgr->at(data->nIndex)->m_nConntime;
				if (m_pSocketMgr->at(data->nIndex)->SendMsg(rsmsg) == 100)
				{
					m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送CMD_ROUTER出错 %d", data->nIndex);
				}
			}
		} //end if (!data.bIsClose)
	}
	m_pMemPool->PoolFree(msg);
	return;
}

// 响应本机 MSG_SERVICE，收集可发布的服务功能并向旧协议邻居发送完整快照。
// V2 使用独立的源记录同步；模式 2 提前结束，兼容模式过滤 V2 投影行及从目标连接学到的行。
// SendService 负责去重、分组和拆分载荷；输入 msg 是通知事件，不直接作为服务快照发送。
void CMsgProcThread::OnMsgServiceRoute(S_DREB_RSMSG *msg)
{
	if (m_pRes->g_nCascadeMode)
	{
		CascadeTick();
		if (m_pRes->g_nCascadeMode == 2)
		{
			m_pMemPool->PoolFree(msg);
			return;
		}
	}

	std::vector<S_SERVICE_ROUTE *> allRoutes;
	m_pMemDb->GetRouteServiceByIndex(-1, -1, -1, allRoutes);
	std::vector<S_SERVICE_ROUTE *> rtlist;
	std::vector<S_DREB_ROUTE *> dp;
	//取所有的DREB信息，包括本端
	m_pMemDb->GetAllDreb(dp);
	if (dp.size() < 1)
	{
		m_pMemPool->PoolFree(msg);
		m_log->LogMp(LOG_PROMPT, __FILE__, __LINE__, "无额外的总线连接");
		return;
	}

	unsigned short nodeid;
	int privateid;
	std::string msginfo;
	char tmpchar[500];
	char msghead[500];

	int index;
	unsigned short wnodeid;
	int wpid;
	unsigned int wsvr;
	int wpsvr;
	for (unsigned int i = 0; i < dp.size(); i++)
	{
		if (!dp[i]->bIsClose && !m_pSocketMgr->at(dp[i]->nIndex)->m_bCascadeV2)
		{
			rtlist.clear();
			//为了减少数据量，把连接对应的dreb从列表中去掉
			if (m_pSocketMgr->at(dp[i]->nIndex)->m_nType == SOCK_TODREB) //本dreb主动连接的
			{
				nodeid = m_pSocketMgr->at(dp[i]->nIndex)->m_s_center.nNodeId;
				privateid = m_pSocketMgr->at(dp[i]->nIndex)->m_s_center.cNodePrivateId;
			}
			else //对方dreb连接过来的
			{
				nodeid = m_pSocketMgr->at(dp[i]->nIndex)->m_s_conn.nNodeId;
				privateid = m_pSocketMgr->at(dp[i]->nIndex)->m_s_conn.cNodePrivateId;
			}
			// 高位投影键只在本地服务表使用，不向旧协议邻居当作普通来路再次发布。
			for (auto route : allRoutes)
			{
				if (!(route->nIndex & 0x80000000u) && route->nIndex != dp[i]->nIndex &&
				    !(route->nNodeId == nodeid && route->cNodePrivateId == privateid))
					rtlist.push_back(route);
			}
			if (m_pRes->g_nPrintRoute == 1)
			{
				msginfo = "";
				bzero(tmpchar, sizeof(tmpchar));
				bzero(msghead, sizeof(msghead));
				sprintf(msghead, "发给index[%d] dreb[%d %d]的交易路由信息", dp[i]->nIndex, nodeid, privateid);
				index = -1;
				wnodeid = 0;
				wpid = -1;
				wsvr = 0;
				wpsvr = -1;
				for (unsigned int j = 0; j < rtlist.size(); j++)
				{
					if (index != rtlist[j]->nIndex || wnodeid != rtlist[j]->nNodeId ||
					    wpid != rtlist[j]->cNodePrivateId || wsvr != rtlist[j]->nSvrMainId ||
					    wpsvr != rtlist[j]->cSvrPrivateId)
					{
						index = rtlist[j]->nIndex;
						wnodeid = rtlist[j]->nNodeId;
						wpid = rtlist[j]->cNodePrivateId;
						wsvr = rtlist[j]->nSvrMainId;
						wpsvr = rtlist[j]->cSvrPrivateId;
						sprintf(tmpchar,
						        "\n   INDEX[%d] DREB[%d %d] SVR[%d %d] STEP[%d] FUNCNO=",
						        index,
						        rtlist[j]->nNodeId,
						        rtlist[j]->cNodePrivateId,
						        rtlist[j]->nSvrMainId,
						        rtlist[j]->cSvrPrivateId,
						        rtlist[j]->nStep);
						msginfo = msginfo + tmpchar;
					}
					sprintf(tmpchar, " %d", rtlist[j]->nFuncNo);
					msginfo = msginfo + tmpchar;
				}
				msginfo = msginfo + "\n";
				m_pRes->g_pRouteLog.LogBin(
				    LOG_INFO, __FILE__, __LINE__, msghead, (char *)msginfo.c_str(), msginfo.length());
			}
			m_log->LogMp(LOG_DEBUG,
			             __FILE__,
			             __LINE__,
			             "主动发送SERVICE ROUTE index[%d] 交易数[%d]",
			             dp[i]->nIndex,
			             rtlist.size());
			SendService(dp[i]->nIndex, rtlist);
		}
	}
	m_pMemPool->PoolFree(msg);
	return;
}
// 已拆包报文的协议分发入口；先验证消息的连接时间戳，丢弃已被复用连接上的旧消息。
// V2 先按 STATE/DATA/LINK 分流：状态进目录处理，业务先判断是否中继，链路帧仅放行心跳。
// 只有到达源路由末节点的业务报文才继续进入普通 cCmd 分派，避免中继误做本地业务处理。
// 各命令处理函数负责最终发送/释放，分派返回后本函数不再统一释放 msg。
void CMsgProcThread::OnMsgRead(S_DREB_RSMSG *msg)
{

	// 这里处理的已经是拆出的内层报文；V2 头校验及上一跳身份验证已在 GetRecvData 完成。
	CSocketInfo *incoming = m_pSocketMgr->at(msg->msghead.index);
	if (!incoming || incoming->m_nConntime != msg->msghead.connecttime)
	{
		m_pMemPool->PoolFree(msg);
		return;
	}

	if (incoming->m_bCascadeV2)
	{
		// STATE 控制流先于普通命令分派，防止 V2 快照被旧 OnCmdRoute/OnCmdService 误解析。
		if (drebv2::Ext(msg).cKind == drebv2::STATE)
		{
			CascadeReceive(msg);
			return;
		}
		if (drebv2::Ext(msg).cKind == drebv2::DATA)
		{
			if (msg->message.head.cCmd < CMD_DPCALL)
			{
				m_pMemPool->PoolFree(msg);
				return;
			}
			// true 表示中继分支已接管消息，只有 false 才能继续在本机解释业务命令。
			if (CascadeTransit(msg))
				return;
		}
		// 当前协议仅允许 LINK 类型承载心跳；握手发生在切换 V2 收包格式之前。
		if (drebv2::Ext(msg).cKind == drebv2::LINK && msg->message.head.cCmd != CMD_PING)
		{
			m_pMemPool->PoolFree(msg);
			return;
		}
	}
	char cmd = msg->message.head.cCmd;
	int index = msg->msghead.index;
	unsigned short s_nNodeId;
	char s_cNodePrivateId;
	if (m_log->isWrite(LOG_DEBUG))
	{
		index = msg->msghead.index;
		s_nNodeId = msg->message.head.s_Sinfo.s_nNodeId;
		s_cNodePrivateId = msg->message.head.s_Sinfo.s_cNodePrivateId;
		m_log->LogMp(LOG_DEBUG,
		             __FILE__,
		             __LINE__,
		             "数据总线节点命令[%s] index[%d] 来自DREB[%d %d]",
		             GetDrebCmdType(msg->message.head.cCmd).c_str(),
		             index,
		             s_nNodeId,
		             s_cNodePrivateId);
	}

	// 以下 switch 解释内层命令；cRaflag 的请求/应答区分由具体 OnCmd* 处理。
	switch (msg->message.head.cCmd)
	{
	case CMD_PING: //心跳
		AnsMsg(msg, SUCCESS, "应答心跳");
		break;
	case CMD_CONNECT: //连接
		OnCmdConnect(msg); //处理连接的认证等
		break;
	case CMD_ROUTER: //路由通知
		OnCmdRoute(msg);
		break;
	case CMD_SERVICE: //服务功能通知
		OnCmdService(msg);
		break;
	case CMD_REGSERVICE:
		OnCmdServiceReg(msg); //服务功能号注册
		break;
	case CMD_UNREGSERVICE:
		OnCmdUnServiceReg(msg); //服务功能号取消注册
		break;
	case CMD_DEL_NODE: //通讯节点取消
		OnCmdDelNode(msg);
		break;
	case CMD_DEL_SVR: //服务注销
		OnCmdDelSvr(msg);
		break;
	case CMD_DPCALL: //同步调用 最终服务应答
		OnCmdDpCall(msg);
		break;
	case CMD_DPACALL: //异步调用，数据总线节点应答
		OnCmdDpACall(msg);
		break;
	case CMD_DPBC: //广播有应答
		OnCmdDpBc(msg);
		break;
	case CMD_DPABC: //广播无应答
		OnCmdDpABc(msg);
		break;
	case CMD_DPPOST: //投递，数据总线节点应答
		OnCmdDpPost(msg);
		break;
	case CMD_DPPUSH: //推送，无应答
		OnCmdDpPush(msg);
		break;
	case CMD_MONITOR_DREB: //DREB监控功能
		OnCmdMonitorDreb(msg);
		break;
	case CMD_MONITOR_BPC: //BPC监控功能
		OnCmdMonitorBpc(msg);
		break;
	case CMD_DPBC_UNREGTX: //广播取消服务的交易注册
		OnCmdUnReqTx(msg);
		break;
	case CMD_SUBSCRIBE: //服务订阅广播
		OnCmdSubscribe(msg);
		break;
	case CMD_UNSUBSCRIBE: //服务取消订阅广播
		OnCmdUnSubscribe(msg);
		break;
	default:
		m_log->LogMp(LOG_WARNNING,
		             __FILE__,
		             __LINE__,
		             "数据总线节点命令字不符 %d index[%d] 来自DREB[%d %d]",
		             msg->message.head.cCmd,
		             msg->msghead.index,
		             msg->message.head.s_Sinfo.s_nNodeId,
		             msg->message.head.s_Sinfo.s_cNodePrivateId);
		m_pMemPool->PoolFree(msg);
		return;
	}
	if (m_log->isWrite(LOG_DEBUG))
	{
		m_log->LogMp(LOG_DEBUG,
		             __FILE__,
		             __LINE__,
		             "数据总线节点命令[%s] 处理完成 index[%d] 来自DREB[%d %d ]",
		             GetDrebCmdType(cmd).c_str(),
		             index,
		             s_nNodeId,
		             s_cNodePrivateId);
	}
	return;
}

// 登记普通客户端身份，不建立服务功能或总线邻接关系。
// 握手应答交给 AnsConnect 构造并发送，发送接口接管原消息。
void CMsgProcThread::AcceptClient(S_DREB_RSMSG *msg)
{
	m_pSocketMgr->at(msg->msghead.index)->SetClient();
	//应答回去
	m_pRes->g_bServiceRouteDirty = true;
	AnsConnect(msg, SUCCESS, "客户端连接");
}

// 接收服务进程的握手，校验服务主号/私有号后登记实例及其发送队列。
// 连接成功先插入 nStep=0、nFuncNo=0 的服务占位行，让该实例在正式注册功能前也能按服务号定位。
// 随后由 CMD_REGSERVICE 发布具体功能列表；连接建立本身不等于功能注册完成。
void CMsgProcThread::AcceptSvr(S_DREB_RSMSG *msg)
{
	int index = msg->msghead.index;
	S_CONNECT_DATA *conData = (S_CONNECT_DATA *)msg->message.buffer;

	if (conData->nSvrMainId < 1)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "index[%d] 服务号%d不符", msg->msghead.index, conData->nSvrMainId);
		AnsConnect(msg, ERR_SVRID, "服务号不符");
		m_pSocketMgr->at(index)->OnClose("服务号不符", __FILE__, __LINE__);
		return;
	}
	if (conData->cSvrPrivateId < 1)
	{
		m_log->LogMp(
		    LOG_ERROR, __FILE__, __LINE__, "index[%d] 服务私有号%d不符", msg->msghead.index, conData->cSvrPrivateId);
		AnsConnect(msg, ERR_PRIVATEID, "服务私有号不符");
		m_pSocketMgr->at(index)->OnClose("服务私有号不符", __FILE__, __LINE__);
		return;
	}
	CSendQueue *psque = NULL;
	//注册服务
	if (!m_pMemDb->RegisterSvr(conData->nSvrMainId, conData->cSvrPrivateId, msg->msghead.index, &psque))
	{
		sprintf(
		    m_errMsg, "index[%d] 服务[%d %d]已注册", msg->msghead.index, conData->nSvrMainId, conData->cSvrPrivateId);
		AnsConnect(msg, ERR_REGISTER, m_errMsg);
		m_pSocketMgr->at(index)->OnClose(m_errMsg, __FILE__, __LINE__);
		return;
	}
	m_log->LogMp(LOG_DEBUG + 1,
	             __FILE__,
	             __LINE__,
	             "index[%d] 服务[%d %d]对应的队列地址[%d]",
	             msg->msghead.index,
	             conData->nSvrMainId,
	             conData->cSvrPrivateId,
	             psque);

	m_pSocketMgr->at(msg->msghead.index)->SetSvr(conData->nSvrMainId, conData->cSvrPrivateId, psque);
	//20130304 songfree add 服务连接时，将服务加入到交易路由表，供按服务路由，交易码默认为0
	// 服务连接已存在但尚无功能注册时，用功能号 0 表示“实例可按服务身份寻址”。
	S_SERVICE_ROUTE rt;
	bzero(&rt, sizeof(S_SERVICE_ROUTE));
	rt.cNodePrivateId = m_pRes->g_nDrebPrivateId;
	rt.cSvrPrivateId = conData->cSvrPrivateId;
	rt.nFuncNo = 0;
	//nIndex为服务在总线上连接的index
	rt.nIndex = msg->msghead.index;
	rt.nNodeId = m_pRes->g_nDrebId;
	rt.nStep = 0;
	rt.nSvrMainId = conData->nSvrMainId;
	rt.nUpdateTime = time(NULL);
	m_pMemDb->AddServiceRoute(rt);
	//ADD END

	m_log->LogMp(LOG_INFO,
	             __FILE__,
	             __LINE__,
	             "index[%d] 接受服务节点[%d %d]连接成功",
	             msg->msghead.index,
	             conData->nSvrMainId,
	             conData->cSvrPrivateId);
	m_pRes->g_bServiceRouteDirty = true;
	AnsConnect(msg, SUCCESS, "服务端连接");
	return;
}

// 处理对端主动连入的总线握手，校验总线身份并登记真实直连连接。
// 根据版本标识协商 V2；模式 2 拒绝旧对端，协商成功后登记 Engine.m_mapPeers。
// 最后仍以原格式 CMD_CONNECT 应答；SocketInfo 的封装逻辑对握手命令跳过 V2 头。
void CMsgProcThread::AcceptDreb(S_DREB_RSMSG *msg)
{
	int index = msg->msghead.index;
	S_CONNECT_DATA *conData = (S_CONNECT_DATA *)msg->message.buffer;
	// 版本标识是能力协商，不是密码学认证；总线身份是否合法由后续字段检查决定。
	const bool v2 = m_pRes->g_nCascadeMode && !memcmp(conData->sVersion, "DREB-CASCADE-V2", 15);
	if (m_pRes->g_nCascadeMode == 2 && !v2)
	{
		AnsConnect(msg, ERR_VERSION, "Cascade V2 required");
		m_pSocketMgr->at(index)->OnClose("Cascade V2 required", __FILE__, __LINE__);
		return;
	}

	if (conData->nNodeId < 1 || conData->nNodeId >= 65535)
	{
		m_log->LogMp(
		    LOG_ERROR, __FILE__, __LINE__, "index[%d] 数据总线节点ID[%d]不符", msg->msghead.index, conData->nNodeId);
		AnsConnect(msg, ERR_DREBID, "数据总线节点ID不符");
		m_pSocketMgr->at(index)->OnClose("数据总线节点ID不符", __FILE__, __LINE__);
		return;
	}
	if ((unsigned char)conData->cNodePrivateId < 1 || (unsigned char)conData->cNodePrivateId >= 255)
	{
		m_log->LogMp(LOG_ERROR,
		             __FILE__,
		             __LINE__,
		             "index[%d] 数据总线节点私有ID[%d]不符",
		             msg->msghead.index,
		             conData->cNodePrivateId);
		AnsConnect(msg, ERR_DREBPRIVATEID, "数据总线节点ID不符");
		m_pSocketMgr->at(index)->OnClose("数据总线节点私有ID不符", __FILE__, __LINE__);
		return;
	}
	if (m_pRes->g_nDrebId == conData->nNodeId && m_pRes->g_nDrebPrivateId == conData->cNodePrivateId)
	{
		m_log->LogMp(LOG_ERROR,
		             __FILE__,
		             __LINE__,
		             "index[%d] 要注册的DREB节点和本节点相同[%d %d]",
		             msg->msghead.index,
		             conData->nNodeId,
		             conData->cNodePrivateId);
		AnsConnect(msg, ERR_DREBNODE, "要注册的DREB节点和本节点相同");
		m_pSocketMgr->at(index)->OnClose("要注册的DREB节点和本节点相同", __FILE__, __LINE__);
		return;
	}
	CSendQueue *psque;
	if (!m_pMemDb->RegisterDreb(conData->nNodeId, conData->cNodePrivateId, index, conData->nBandWidth, &psque))
	{
		sprintf(m_errMsg,
		        "index[%d] 数据总线节点[%d %d]已注册",
		        msg->msghead.index,
		        conData->nNodeId,
		        conData->cNodePrivateId);
		AnsConnect(msg, ERR_DREBREGISTER, m_errMsg);
		m_pSocketMgr->at(index)->OnClose(m_errMsg, __FILE__, __LINE__);
		return;
	}

	m_pSocketMgr->at(index)->SetDreb(conData->nNodeId, conData->cNodePrivateId, conData->nBandWidth, psque);
	m_log->LogMp(LOG_DEBUG,
	             __FILE__,
	             __LINE__,
	             "index[%d] 接受数据总线节点nodeid=%d privateid=%d index=%d 连接成功",
	             msg->msghead.index,
	             conData->nNodeId,
	             conData->cNodePrivateId,
	             index);
	// 先记录协商结果与真实邻居，再发握手应答；CMD_CONNECT 在发送层仍使用原帧格式。
	m_pSocketMgr->at(index)->SetCascadeV2(v2);
	if (v2)
		m_pRes->g_cascade.Peer(index, m_pSocketMgr->at(index)->PeerNode());
	m_pRes->g_bServiceRouteDirty = true;
	AnsConnect(msg, SUCCESS, "数据总线节点连接成功");
	return;
}

// 处理连接请求及本机主动连出后的连接应答，两条路径都在握手成功后设置连接身份。
// 请求路径先转换连接载荷，再按 cConnectType 分为客户端、服务端、其他总线。
// 应答路径只接受 SOCK_TODREB，成功后绑定发送队列并按应答标记确认 V2 能力。
// 已完成身份登记的连接不再重复处理握手；错误分支释放消息或发送拒绝应答后关闭连接。
void CMsgProcThread::OnCmdConnect(S_DREB_RSMSG *msg)
{
	int index = msg->msghead.index;
	if (m_pSocketMgr->at(index)->m_bChecked)
	{
		m_log->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "连接已确认");
		m_pMemPool->PoolFree(msg);
		return;
	}

	if (msg->message.head.cRaflag == 0) //客户端、服务端、通讯节点发来连接请求
	{
		if (msg->message.head.nLen < sizeof(S_CONNECT_DATA))
		{
			m_pSocketMgr->at(index)->OnClose("连接消息长度不符", __FILE__, __LINE__);
			m_pMemPool->PoolFree(msg);
			return;
		}
		// GetRecvData 只转换 DREB 头；连接载荷中的多字节字段还需在这里转换。
		S_CONNECT_DATA *conData = (S_CONNECT_DATA *)(msg->message.buffer);
		m_pDrebEndian.Endian2Comm((unsigned char *)&(conData->nNodeId), sizeof(conData->nNodeId));
		m_pDrebEndian.Endian2Comm((unsigned char *)&(conData->nSvrMainId), sizeof(conData->nSvrMainId));
		m_pDrebEndian.Endian2Comm((unsigned char *)&conData->nBandWidth, sizeof(conData->nBandWidth));
		switch (conData->cConnectType)
		{
		case 0: //客户端
			AcceptClient(msg);
			break;
		case 1: //服务端
			AcceptSvr(msg);
			break;
		case 2: //数据总线节点
			AcceptDreb(msg);
			break;
		default:
			m_log->LogMp(LOG_ERROR_FAULT,
			             __FILE__,
			             __LINE__,
			             "index[%d] 连接类型错误 %d",
			             msg->msghead.index,
			             conData->cConnectType);
			AnsConnect(msg, ERR_VERSION, "连接类型错误");
			m_pSocketMgr->at(index)->OnClose("连接类型错误", __FILE__, __LINE__);
			break;
		}
		return;
	}
	else //应答,主动连接的
	{
		if (m_pSocketMgr->at(index)->m_nType != SOCK_TODREB)
		{
			m_log->LogMp(LOG_PROMPT,
			             __FILE__,
			             __LINE__,
			             "index[%d] 对端[%d]的应答，丢弃",
			             msg->msghead.index,
			             m_pSocketMgr->at(index)->m_nType);
			m_pMemPool->PoolFree(msg);
			return;
		}
		if (msg->message.head.a_Ainfo.a_nRetCode != SUCCESS)
		{
			m_log->LogMp(LOG_ERROR_FAULT,
			             __FILE__,
			             __LINE__,
			             "index[%d] 对端dreb返回 %d",
			             msg->msghead.index,
			             msg->message.head.a_Ainfo.a_nRetCode);
			m_pSocketMgr->at(index)->OnClose("对端DREB拒绝连接", __FILE__, __LINE__);
			m_pMemPool->PoolFree(msg);
			return;
		}
		// 主动连接方以成功应答中的完整标识确认 V2，不能仅凭本机配置假定对端已支持。
		const bool v2 = m_pRes->g_nCascadeMode && msg->message.head.nLen == 16 &&
		                !memcmp(msg->message.buffer, "DREB-CASCADE-V2", 16);
		if (m_pRes->g_nCascadeMode == 2 && !v2)
		{
			m_pSocketMgr->at(index)->OnClose("Peer did not negotiate V2", __FILE__, __LINE__);
			m_pMemPool->PoolFree(msg);
			return;
		}
		CSendQueue *psque;
		if (!m_pMemDb->RegisterDreb(msg->message.head.a_Ainfo.a_nNodeId,
		                            msg->message.head.a_Ainfo.a_cNodePrivateId,
		                            msg->msghead.index,
		                            m_pSocketMgr->at(msg->msghead.index)->m_s_center.nbandwidth,
		                            &psque))
		{
			m_log->LogMp(LOG_ERROR_FAULT,
			             __FILE__,
			             __LINE__,
			             "index[%d] 注册数据总线节点失败[%d %d]",
			             msg->msghead.index,
			             msg->message.head.a_Ainfo.a_nNodeId,
			             msg->message.head.a_Ainfo.a_cNodePrivateId);
			m_pSocketMgr->at(index)->OnClose("注册数据总线节点失败", __FILE__, __LINE__);
			m_pMemPool->PoolFree(msg);
			return;
		}
		m_pSocketMgr->at(index)->m_s_center.cNodePrivateId = msg->message.head.a_Ainfo.a_cNodePrivateId;
		m_pSocketMgr->at(index)->m_s_center.nNodeId = msg->message.head.a_Ainfo.a_nNodeId;
		m_pSocketMgr->at(index)->SetConnectDreb(msg->msghead.socket, msg->msghead.connecttime, psque);
		m_pSocketMgr->at(index)->SetCascadeV2(v2);
		if (v2)
			m_pRes->g_cascade.Peer(index, m_pSocketMgr->at(index)->PeerNode());

		m_pRes->g_bServiceRouteDirty = true;
		m_pMemPool->PoolFree(msg);
		return;
	}
}
// 解析旧协议节点路由快照，只接受总线连接且载荷长度必须是 S_ROUTE_MSG 的整数倍。
// 收到的距离加一；路径带宽按本跳连接与通告带宽的较小值计算；过滤自身及超跳数条目。
// 全部条目解析完成后调用 AddRoute 按来路连接替换目录，避免解析中途先破坏旧记录。
// V2 的 STATE/CMD_ROUTER 已在 OnMsgRead 中提前交给 CascadeReceive，不走这里。
void CMsgProcThread::OnCmdRoute(S_DREB_RSMSG *msg)
{
	if ((msg->msghead.sockettype != SOCK_DREB && msg->msghead.sockettype != SOCK_TODREB) ||
	    msg->message.head.nLen % sizeof(S_ROUTE_MSG) != 0)
	{
		m_pMemPool->PoolFree(msg);
		return;
	}

	std::vector<S_DREB_ROUTE> rtlist;
	S_DREB_ROUTE data;
	bzero(&data, sizeof(S_DREB_ROUTE));
	int rtnum = msg->message.head.nLen / sizeof(S_ROUTE_MSG);

	unsigned short nodeid;
	int privateid;
	if (m_pSocketMgr->at(msg->msghead.index)->m_nType == SOCK_TODREB)
	{
		nodeid = m_pSocketMgr->at(msg->msghead.index)->m_s_center.nNodeId;
		privateid = m_pSocketMgr->at(msg->msghead.index)->m_s_center.cNodePrivateId;
	}
	else
	{
		nodeid = m_pSocketMgr->at(msg->msghead.index)->m_s_conn.nNodeId;
		privateid = m_pSocketMgr->at(msg->msghead.index)->m_s_conn.cNodePrivateId;
	}
	std::string msginfo;
	char tmpchar[400];
	bzero(tmpchar, sizeof(tmpchar));
	//先删除此连接序号上的所有总线路由
	// Replace only after the complete node snapshot has been parsed.

	for (int i = 0; i < rtnum; i++)
	{
		S_ROUTE_MSG *rt = (S_ROUTE_MSG *)(msg->message.buffer + i * sizeof(S_ROUTE_MSG));
		data.cNodePrivateId = rt->cNodePrivateId;
		m_pDrebEndian.Endian2Comm((unsigned char *)&(rt->nNodeId), sizeof(rt->nNodeId));
		data.nNodeId = rt->nNodeId;
		// 远端通告表示它到目标的距离，本节点还需加上经过该邻居的这一跳。
		data.nStep = rt->nStep + 1;
		data.nIndex = msg->msghead.index;
		m_pDrebEndian.Endian2Comm((unsigned char *)&(rt->nBandWidth), sizeof(rt->nBandWidth));
		// 路径带宽按瓶颈计算，不能把远端更高的带宽直接当作经过本连接的可用带宽。
		if (m_pSocketMgr->at(msg->msghead.index)->m_nType == SOCK_TODREB &&
		    m_pSocketMgr->at(msg->msghead.index)->m_s_center.nbandwidth < rt->nBandWidth)
		{
			data.nbandwidth = m_pSocketMgr->at(msg->msghead.index)->m_s_center.nbandwidth;
		}
		else if (m_pSocketMgr->at(msg->msghead.index)->m_nType == SOCK_DREB &&
		         m_pSocketMgr->at(msg->msghead.index)->m_s_conn.nbandwidth < rt->nBandWidth)
		{
			data.nbandwidth = m_pSocketMgr->at(msg->msghead.index)->m_s_conn.nbandwidth;
		}
		else
		{
			data.nbandwidth = rt->nBandWidth;
		}
		if (m_pRes->g_nPrintRoute == 1)
		{
			sprintf(tmpchar, "\n   DREB[%d %d] STEP[%d]", data.nNodeId, data.cNodePrivateId, data.nStep);
			msginfo = msginfo + tmpchar;
		}

		//songfree 20210126 修改最大步进为配置
		if (data.nStep <= m_pRes->g_nMaxRouteStep) //步进大于16的认为是循环路由，去掉
		{
			if (data.nNodeId == m_pRes->g_nDrebId && data.cNodePrivateId == m_pRes->g_nDrebPrivateId)
			{
				//是本节点的路由，去掉
			}
			else
			{
				rtlist.push_back(data);
			}
		}
	}
	m_log->LogMp(
	    LOG_DEBUG + 2, __FILE__, __LINE__, "收到index=%d 过来的路由总数[%d]", msg->msghead.index, rtlist.size());
	//增加路由,如果在直连的dreb中则不用加入路由表
	if (m_pRes->g_nPrintRoute == 1)
	{
		msginfo = msginfo + "\n";
		sprintf(tmpchar, "收到index[%d] DREB[%d %d] 的节点路由", msg->msghead.index, nodeid, privateid);
		m_pRes->g_pRouteLog.LogBin(LOG_INFO, __FILE__, __LINE__, tmpchar, (char *)msginfo.c_str(), msginfo.length());
	}
	// 提交的是该连接的整份节点目录；空列表也必须提交，用于撤销此前的条目。
	m_pMemDb->AddRoute(msg->msghead.index, rtlist);
	PrintRoute();
	m_pMemPool->PoolFree(msg);
}

// 处理服务主动注销，只允许已登记的服务连接执行。
// 撤销服务实例和它的功能目录，再关闭 socket 并停止该连接的后续使用，最后释放请求。
void CMsgProcThread::OnCmdDelSvr(S_DREB_RSMSG *msg)
{
	if (m_pSocketMgr->at(msg->msghead.index)->m_nType != SOCK_SRV)
	{
		m_log->LogMp(LOG_ERROR,
		             __FILE__,
		             __LINE__,
		             "OnCmdDelSvr 连接类型不符 %d",
		             m_pSocketMgr->at(msg->msghead.index)->m_nType);
		m_pMemPool->PoolFree(msg);
		return;
	}
	//取消本地服务表
	m_pMemDb->UnRegisterSvr(m_pSocketMgr->at(msg->msghead.index)->m_s_srv.nSvrMainId,
	                        m_pSocketMgr->at(msg->msghead.index)->m_s_srv.cSvrPrivateId);
	//取消本地服务功能表
	m_pMemDb->UnRegisterService(m_pRes->g_nDrebId,
	                            m_pRes->g_nDrebPrivateId,
	                            m_pSocketMgr->at(msg->msghead.index)->m_s_srv.nSvrMainId,
	                            m_pSocketMgr->at(msg->msghead.index)->m_s_srv.cSvrPrivateId);
	m_pSocketMgr->at(msg->msghead.index)->OnClose("注销服务", __FILE__, __LINE__);
	m_pSocketMgr->at(msg->msghead.index)->OnShutdown();
	m_pMemPool->PoolFree(msg);
}

// 处理对端连入的总线主动注销；根据该连接登记的节点身份撤销直连及相关目录。
// 仅允许 SOCK_DREB 发来此命令，处理完关闭连接并释放报文。
void CMsgProcThread::OnCmdDelNode(S_DREB_RSMSG *msg)
{
	if (m_pSocketMgr->at(msg->msghead.index)->m_nType != SOCK_DREB)
	{
		m_log->LogMp(LOG_ERROR,
		             __FILE__,
		             __LINE__,
		             "OnCmdDelNode 连接类型不符 %d",
		             m_pSocketMgr->at(msg->msghead.index)->m_nType);
		m_pMemPool->PoolFree(msg);
		return;
	}
	m_pMemDb->UnRegisterDreb(m_pSocketMgr->at(msg->msghead.index)->m_s_conn.nNodeId,
	                         m_pSocketMgr->at(msg->msghead.index)->m_s_conn.cNodePrivateId,
	                         msg->msghead.index);

	m_pSocketMgr->at(msg->msghead.index)->OnShutdown();
	m_pMemPool->PoolFree(msg);
}

// 将原请求消息改成总线确认/错误应答，并通过该请求的来路连接发送。
// 不携带业务处理结果载荷：nLen 清零，a_Ainfo 填本总线身份和返回码，s_Sinfo 保留请求源身份。
// MSG_MONITOR、DPPUSH、DPABC 的相应分支只回收消息；V2 应答还需反转已经走过的路径前缀。
// 返回值反映本函数的处理分支，不能据此推断服务已执行成功或客户端已收到报文。
bool CMsgProcThread::AnsMsg(S_DREB_RSMSG *msg, unsigned short errcode, const char *errmsg)
{
	if (errcode != SUCCESS)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, errmsg);
	}
	else
	{
		m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, errmsg);
	}
	if (msg->msghead.msgtype == MSG_MONITOR)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送监控通知出错 %d", msg->message.head.cCmd);
		m_pMemPool->PoolFree(msg);
		return true;
	}
	// 这些命令不要求响应，错误也不应产生额外应答；先释放再结束。
	if (msg->message.head.cCmd == CMD_DPPUSH || msg->message.head.cCmd == CMD_DPABC)
	{
		m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, "DPPUSH和DPABC无需应答 %d", msg->message.head.cCmd);
		m_pMemPool->PoolFree(msg);
		return true;
	}
	if (drebv2::Ext(msg).cKind == drebv2::DATA && drebv2::Ext(msg).cNodeCount)
	{
		drebv2::Meta &m = drebv2::Ext(msg);
		unsigned end = m.cNodePos;
		if (end == 0)
		{
			m_pMemPool->PoolFree(msg);
			return false;
		}
		// 本机生成应答只反转已经走过的 [0,pos]，未访问的路径后缀不属于回程。
		std::reverse(m.nPath, m.nPath + end + 1);
		m.cNodeCount = (unsigned char)(end + 1);
		m.cNodePos = 0;
		m.nPrefixLen = 0;
	}
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 1;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = errcode;

	m_log->LogMp(LOG_DEBUG + 1, __FILE__, __LINE__, "应答 %d", msg->msghead.index);

	if (m_pRes->g_nCascadeMode && drebv2::Ext(msg).cKind == drebv2::DATA &&
	    drebv2::Ext(msg).cNodeCount && msg->message.head.cCmd >= CMD_DPCALL)
	{
		ForwardV2Response(msg, msg->msghead.index);
		return true;
	}
	// 非 V2 业务应答仍由原发送流程处理。
	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}
	return true;
}

// DPCALL 请求要求最终服务给出业务应答，因此转发时 isaffirm=false，不由入口先发成功确认。
// 收到 cRaflag=1 的结果时进入 TransMsgAns；请求和应答共用同一命令字。
void CMsgProcThread::OnCmdDpCall(S_DREB_RSMSG *msg)
{
	if (msg->message.head.cRaflag == 0)
	{
		// #ifdef _WINDOWS
		// 		m_log->LogMp(LOG_INFO,__FILE__,__LINE__,"开始转发 %I64d",CBF_Date_Time::GetTickUS());
		// #else
		// 		m_log->LogMp(LOG_INFO,__FILE__,__LINE__,"开始转发 %lld",CBF_Date_Time::GetTickUS());
		// #endif
		TransMsgRequest(msg, false);
		// #ifdef _WINDOWS
		// 		m_log->LogMp(LOG_INFO,__FILE__,__LINE__,"转发完成 %I64d",CBF_Date_Time::GetTickUS());
		// #else
		// 		m_log->LogMp(LOG_INFO,__FILE__,__LINE__,"转发完成 %lld",CBF_Date_Time::GetTickUS());
		// #endif
	}
	else
	{
		// #ifdef _WINDOWS
		// 		m_log->LogMp(LOG_INFO,__FILE__,__LINE__,"开始应答 %I64d",CBF_Date_Time::GetTickUS());
		// #else
		// 		m_log->LogMp(LOG_INFO,__FILE__,__LINE__,"开始应答 %lld",CBF_Date_Time::GetTickUS());
		// #endif
		TransMsgAns(msg);
		// #ifdef _WINDOWS
		// 		m_log->LogMp(LOG_INFO,__FILE__,__LINE__,"应答完成 %I64d",CBF_Date_Time::GetTickUS());
		// #else
		// 		m_log->LogMp(LOG_INFO,__FILE__,__LINE__,"应答完成 %lld",CBF_Date_Time::GetTickUS());
		// #endif
	}
	return;
}

// DPACALL 请求转发时 isaffirm=true，入口可在发送被接受后给出总线确认。
// 这是异步调用的接收确认，不是服务处理结果；收到应答时仍走 TransMsgAns。
void CMsgProcThread::OnCmdDpACall(S_DREB_RSMSG *msg)
{
	if (msg->message.head.cRaflag == 0)
	{
		TransMsgRequest(msg, true);
	}
	else
	{
		TransMsgAns(msg);
	}
}
// DPPUSH 请求不要求确认，直接走请求路由；异常分支是否产生应答还受 AnsMsg 的命令规则约束。
// 本函数保留统一的请求/应答分派结构，正常协议使用以无应答推送为主。
void CMsgProcThread::OnCmdDpPush(S_DREB_RSMSG *msg)
{
	if (msg->message.head.cRaflag == 0)
	{
		TransMsgRequest(msg, false);
	}
	else
	{
		TransMsgAns(msg);
	}
}

// DPPOST 投递请求要求总线确认，转发时传入 isaffirm=true。
// 确认说明报文已发送或进入发送队列，不承诺最终服务完成处理。
void CMsgProcThread::OnCmdDpPost(S_DREB_RSMSG *msg)
{
	if (msg->message.head.cRaflag == 0)
	{
		TransMsgRequest(msg, true);
	}
	else
	{
		TransMsgAns(msg);
	}
}
// 有确认广播入口：先执行配置指定的总线转发，再尝试 V2 广播展开，最后进入普通广播分发。
// TransDestBc 保留原消息；后两个函数会接管原消息，CascadeBroadcast 返回 true 后必须立即结束。
// 广播应答只按请求源回传，不再执行配置转发或广播展开。
void CMsgProcThread::OnCmdDpBc(S_DREB_RSMSG *msg)
{
	if (msg->message.head.cRaflag == 0)
	{
		// 配置广播转发独立执行，不能被级联广播处理的提前返回跳过。
		// 配置转发复制消息且保留原包，因此它必须发生在可能消费原包的广播处理之前。
		TransDestBc(msg);
		if (CascadeBroadcast(msg, true))
			return;
		TransBroadCast(msg, true);
	}
	else
	{
		TransMsgAns(msg);
	}
}

// 无确认广播入口，转发顺序与 DPBC 一致，但 isaffirm=false。
// 当前耗时/次数累加位于普通广播调用之后；V2 提前返回的路径不进入该段统计。
void CMsgProcThread::OnCmdDpABc(S_DREB_RSMSG *msg)
{
	if (msg->message.head.cRaflag == 0)
	{
		t_nBeginUs = CBF_Date_Time::GetTickUS();
		// 配置广播转发独立执行，不能被级联广播处理的提前返回跳过。
		TransDestBc(msg);
		if (CascadeBroadcast(msg, false))
			return;
		TransBroadCast(msg, false);
		// 注意本段只覆盖执行到此处的普通广播路径；前面的 V2 分支可能已经提前返回。
		m_nTotalUs += (CBF_Date_Time::GetTickUS() - t_nBeginUs);
		m_nTotalAbc++;
	}
	else
	{
		TransMsgAns(msg);
	}
}

// 注入共享资源引用：配置/日志、SocketMgr、路由数据库、消息池和内部消息队列。
// 这些对象由外部模块创建并管理；本函数只保存指针，调用方应保证它们覆盖处理器使用周期。
bool CMsgProcThread::SetGlobalVar(
    CGlobalVar *pVar, CSocketMgr *sockmgr, CMemDB *pMemDb, CBF_BufferPool *pool, CPoolData *msgqueue)
{
	m_pRes = pVar;
	m_log = &(m_pRes->g_pLog);
	m_pMemDb = pMemDb;
	m_pSocketMgr = sockmgr;
	m_pMemPool = pool;
	m_pMsgQueue = msgqueue;

	//	m_pLogRoute.SetLogPara(m_pRes->g_nLogLevel+1,m_pRes->g_sLogFilePath.c_str(),"drebroute.log");
	return true;
}
// 构造握手应答，填写本机节点身份、返回码和连接上下文，并在当前 socket 上立即发送。
// V2 协商成功时附带 16 字节版本标识，供主动连接方确认；握手命令本身仍不加 V2 前缀。
// 该应答会改写源/目标字段，与保留原请求源身份的普通业务应答有所区别。
bool CMsgProcThread::AnsConnect(S_DREB_RSMSG *msg, unsigned short errcode, const char *errmsg)
{
	if (errcode != SUCCESS)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, errmsg);
	}
	else
	{
		m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, errmsg);
	}
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 1;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = errcode;

	msg->message.head.d_Dinfo.d_cNodePrivateId = msg->message.head.s_Sinfo.s_cNodePrivateId;
	msg->message.head.d_Dinfo.d_cSvrPrivateId = msg->message.head.s_Sinfo.s_cSvrPrivateId;
	msg->message.head.d_Dinfo.d_nNodeId = msg->message.head.s_Sinfo.s_nNodeId;
	msg->message.head.d_Dinfo.d_nSvrMainId = msg->message.head.s_Sinfo.s_nSvrMainId;

	msg->message.head.s_Sinfo.s_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.s_Sinfo.s_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.s_Sinfo.s_nIndex = msg->msghead.index;
	msg->message.head.s_Sinfo.s_nTimestamp = msg->msghead.connecttime;
	msg->message.head.s_Sinfo.s_nSvrMainId = 0;
	msg->message.head.s_Sinfo.s_cSvrPrivateId = 0;

	// 版本标识放在握手应答载荷中，长度包含末尾零字节，供主动连接方精确识别。
	if (errcode == SUCCESS && m_pSocketMgr->at(msg->msghead.index)->m_bCascadeV2)
	{
		memcpy(msg->message.buffer, "DREB-CASCADE-V2", 16);
		msg->message.head.nLen = 16;
	}
	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg, true) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
		return false;
	}
	return true;
}

// 将待发布服务行编码为旧协议 CMD_SERVICE 完整快照，index 是要发送到的邻居连接。
// 先按总线/实例/功能五元组去重，选择较短且同长度带宽较大的行，再按实例和跳数组合分组。
// 组内首功能放在 S_ROUTESVR_MSG，后续功能只追加整数；单帧容量不足时结束当前组并开启下一帧。
// 同一快照共用 serial，并写入总片数和零起算片号；空快照也发送，表示撤销该来路的服务。
// rtlist 中是路由表借用指针，只在本轮编码期间使用；生成的消息逐个交给 SendMsg。
void CMsgProcThread::SendService(int index, std::vector<S_SERVICE_ROUTE *> rtlist)
{
	// 五元组身份不包含来路 index；同一服务功能经多个来路获知时只编码最优的一项。
	typedef std::array<unsigned int, 5> Identity;
	std::map<Identity, S_SERVICE_ROUTE *> best;
	for (size_t i = 0; i < rtlist.size(); ++i)
	{
		S_SERVICE_ROUTE *row = rtlist[i];
		if (row->nStep >= (unsigned int)m_pRes->g_nMaxRouteStep)
			continue;
		const Identity key = {{row->nNodeId,
		                       (unsigned char)row->cNodePrivateId,
		                       row->nSvrMainId,
		                       (unsigned char)row->cSvrPrivateId,
		                       row->nFuncNo}};
		std::map<Identity, S_SERVICE_ROUTE *>::iterator old = best.find(key);
		if (old == best.end() || row->nStep < old->second->nStep ||
		    (row->nStep == old->second->nStep && row->nbandwidth > old->second->nbandwidth))
			best[key] = row;
	}
	std::vector<std::vector<char>> packets;
	std::vector<char> packet;
	packet.reserve(DREBDATASIZE);
	S_SERVICE_ROUTE *previous = NULL;
	size_t groupOffset = 0;
	unsigned short count = 0;
	// 组头中的功能数量要等一组编码完才知道，结束一组时按原总线字节序回填。
	const auto finishGroup = [&]()
	{
		if (!count)
			return;
		unsigned short wireCount = count;
		m_pDrebEndian.Endian2Comm((unsigned char *)&wireCount, sizeof(wireCount));
		memcpy(&packet[groupOffset + offsetof(S_ROUTESVR_MSG, nFuncNum)], &wireCount, sizeof(wireCount));
	};
	for (std::map<Identity, S_SERVICE_ROUTE *>::iterator it = best.begin(); it != best.end(); ++it)
	{
		S_SERVICE_ROUTE *row = it->second;
		bool newGroup = !previous || row->nNodeId != previous->nNodeId ||
		                row->cNodePrivateId != previous->cNodePrivateId || row->nSvrMainId != previous->nSvrMainId ||
		                row->cSvrPrivateId != previous->cSvrPrivateId || row->nStep != previous->nStep;
		size_t needed = newGroup ? sizeof(S_ROUTESVR_MSG) : sizeof(unsigned int);
		// 切帧时必须先结束旧组；下一帧重新带完整组头，接收端不能依赖上一帧的组上下文。
		if (packet.size() + needed > DREBDATASIZE)
		{
			finishGroup();
			packets.push_back(std::vector<char>());
			packets.back().swap(packet);
			packet.reserve(DREBDATASIZE);
			count = 0;
			newGroup = true;
		}
		if (newGroup)
		{
			finishGroup();
			S_ROUTESVR_MSG header = {};
			header.nNodeId = row->nNodeId;
			header.cNodePrivateId = row->cNodePrivateId;
			header.nSvrMainId = row->nSvrMainId;
			header.cSvrPrivateId = row->cSvrPrivateId;
			header.cStep = (char)row->nStep;
			header.nFuncNo = row->nFuncNo;
			m_pDrebEndian.Endian2Comm((unsigned char *)&header.nNodeId, sizeof(header.nNodeId));
			m_pDrebEndian.Endian2Comm((unsigned char *)&header.nSvrMainId, sizeof(header.nSvrMainId));
			m_pDrebEndian.Endian2Comm((unsigned char *)&header.nFuncNo, sizeof(header.nFuncNo));
			groupOffset = packet.size();
			packet.resize(packet.size() + sizeof(header));
			memcpy(&packet[groupOffset], &header, sizeof(header));
			count = 1;
		}
		else
		{
			unsigned int func = row->nFuncNo;
			m_pDrebEndian.Endian2Comm((unsigned char *)&func, sizeof(func));
			const size_t offset = packet.size();
			packet.resize(offset + sizeof(func));
			memcpy(&packet[offset], &func, sizeof(func));
			++count;
		}
		previous = row;
	}
	finishGroup();
	// An empty snapshot is also authoritative.
	// 空载荷仍算一片完整目录，否则对端无法知道当前已经没有可发布的服务。
	if (!packet.empty() || packets.empty())
		packets.push_back(packet);
	if (packets.size() > 65535)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "Service snapshot has too many fragments");
		return;
	}
	// 同一轮全部片共用这个 serial；接收方结合连接时间和片号防止不同快照混组。
	const unsigned int serial = m_pRes->getTick();
	for (size_t i = 0; i < packets.size(); ++i)
	{
		S_DREB_RSMSG *out = drebv2::Alloc(m_pMemPool);
		if (!out)
			return;
		bzero(&out->msghead, sizeof(out->msghead));
		bzero(&out->message.head, sizeof(out->message.head));
		out->msghead.index = index;
		out->msghead.connecttime = m_pSocketMgr->at(index)->m_nConntime;
		out->message.head.cCmd = CMD_SERVICE;
		out->message.head.cNextFlag = i ? 1 : 0;
		out->message.head.s_Sinfo.s_nNodeId = m_pRes->g_nDrebId;
		out->message.head.s_Sinfo.s_cNodePrivateId = m_pRes->g_nDrebPrivateId;
		out->message.head.s_Sinfo.s_nIndex = index;
		out->message.head.s_Sinfo.s_nTimestamp = out->msghead.connecttime;
		out->message.head.s_Sinfo.s_nDrebSerial = serial;
		// Existing headers carry framing metadata; legacy m_mapPeers ignore it.
		// n_nNextNo 表示总片数，n_nNextOffset 表示当前片号，cNextFlag=0 只标记首片。
		out->message.head.n_Ninfo.n_nNextNo = (unsigned short)packets.size();
		out->message.head.n_Ninfo.n_nNextOffset = (unsigned short)i;
		out->message.head.nLen = (unsigned short)packets[i].size();
		if (!packets[i].empty())
			memcpy(out->message.buffer, &packets[i][0], packets[i].size());
		const int result = m_pSocketMgr->at(index)->SendMsg(out);
		if (result < 0 || result == 100)
		{
			m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "Service snapshot send failed, index=%d", index);
			return;
		}
	}
}

// 函数名: CMsgProcThread::OnCmdService
// 编程  : 王明松 2013-6-24 16:21:33
// 返回  : void
// 参数  : S_DREB_RSMSG *msg
// 描述  : 接收到的服务路由，更新路由表
// 先验证本帧所有变长功能组，再按连接身份、序号和分片号拼接。
// 新格式完整快照收齐后替换；无结束标记的旧格式续片仍按软状态兼容处理。
// 接收旧协议邻居服务目录：逐组检查变长边界，展开为临时 S_SERVICE_ROUTE 列表。
// 带总片数的新式快照按连接、连接时间、serial、顺序片号组装，收齐后才 ReplaceByIndex。
// 不带总片数的首包按单包快照替换；无法识别结束位置的旧式续包按软状态追加兼容。
// 因此本函数的“完整提交”只适用于可确定完整性的快照，不能把所有旧格式续包当事务看待。
void CMsgProcThread::OnCmdService(S_DREB_RSMSG *msg)
{
	const int index = msg->msghead.index;
	CSocketInfo *peer = m_pSocketMgr->at(index);
	if (!peer || (peer->m_nType != SOCK_DREB && peer->m_nType != SOCK_TODREB))
	{
		m_pMemPool->PoolFree(msg);
		return;
	}
	std::vector<S_SERVICE_ROUTE> rows;
	size_t offset = 0;
	// nFuncNo 是变长功能数组的起点；使用 offsetof 计算前缀，避免把首功能重复计算。
	const size_t prefix = offsetof(S_ROUTESVR_MSG, nFuncNo);
	bool valid = true;
	while (offset < msg->message.head.nLen)
	{
		const size_t remaining = msg->message.head.nLen - offset;
		if (remaining < sizeof(S_ROUTESVR_MSG))
		{
			valid = false;
			break;
		}
		S_ROUTESVR_MSG header;
		memcpy(&header, msg->message.buffer + offset, sizeof(header));
		m_pDrebEndian.Endian2LocalHost((unsigned char *)&header.nNodeId, sizeof(header.nNodeId));
		m_pDrebEndian.Endian2LocalHost((unsigned char *)&header.nSvrMainId, sizeof(header.nSvrMainId));
		m_pDrebEndian.Endian2LocalHost((unsigned char *)&header.nFuncNum, sizeof(header.nFuncNum));
		// 先验证剩余空间能容纳声明的功能数，再逐项展开；不信任对端提供的变长计数。
		if (!header.nFuncNum || header.nFuncNum > (remaining - prefix) / sizeof(unsigned int))
		{
			valid = false;
			break;
		}
		const size_t length = prefix + header.nFuncNum * sizeof(unsigned int);
		S_SERVICE_ROUTE row = {};
		row.nNodeId = header.nNodeId;
		row.cNodePrivateId = header.cNodePrivateId;
		row.nSvrMainId = header.nSvrMainId;
		row.cSvrPrivateId = header.cSvrPrivateId;
		// 旧目录以真实来路连接为归属，时间按本机接收时刻记录；V2 则保留源 issued。
		row.nIndex = index;
		row.nStep = (unsigned char)header.cStep + 1;
		row.nbandwidth = peer->m_nType == SOCK_TODREB ? peer->m_s_center.nbandwidth : peer->m_s_conn.nbandwidth;
		row.nUpdateTime = (unsigned int)time(NULL);
		const bool accept = row.nNodeId != 0 && row.nSvrMainId != 0 &&
		                    row.nStep <= (unsigned int)m_pRes->g_nMaxRouteStep &&
		                    !(row.nNodeId == m_pRes->g_nDrebId && row.cNodePrivateId == m_pRes->g_nDrebPrivateId);
		if (accept)
			for (unsigned int i = 0; i < header.nFuncNum; ++i)
			{
				memcpy(&row.nFuncNo,
				       msg->message.buffer + offset + prefix + i * sizeof(unsigned int),
				       sizeof(row.nFuncNo));
				m_pDrebEndian.Endian2LocalHost((unsigned char *)&row.nFuncNo, sizeof(row.nFuncNo));
				rows.push_back(row);
			}
		offset += length;
	}
	// 读取整份快照的分片元数据；当前报文格式合法还不代表整份目录已经完整。
	const unsigned short total = msg->message.head.n_Ninfo.n_nNextNo;
	const unsigned short part = msg->message.head.n_Ninfo.n_nNextOffset;
	if (!valid || (total && (part >= total || (part == 0) != (msg->message.head.cNextFlag == 0))))
	{
		m_serviceSnapshots.erase(index);
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "Invalid service snapshot, index=%d", index);
		m_pMemPool->PoolFree(msg);
		return;
	}
	bool changed = false;
	if (total)
	{
		if (part == 0)
		{
			ServiceSnapshot state = {};
			state.connecttime = msg->msghead.connecttime;
			state.serial = msg->message.head.s_Sinfo.s_nDrebSerial;
			state.total = total;
			state.started = time(NULL);
			m_serviceSnapshots[index] = state;
		}
		std::map<int, ServiceSnapshot>::iterator it = m_serviceSnapshots.find(index);
		// 必须同一连接代次、同一快照序号、连续片号，且不超过 60 秒或一百万条组装上限。
		if (it == m_serviceSnapshots.end() || it->second.connecttime != msg->msghead.connecttime ||
		    it->second.serial != msg->message.head.s_Sinfo.s_nDrebSerial || it->second.total != total ||
		    it->second.next != part || time(NULL) - it->second.started > 60 ||
		    it->second.routes.size() + rows.size() > 1024 * 1024)
		{
			m_serviceSnapshots.erase(index);
			m_pMemPool->PoolFree(msg);
			return;
		}
		it->second.routes.insert(it->second.routes.end(), rows.begin(), rows.end());
		// 仅最后一片使 next 达到 total 时才替换有效表；此前旧目录仍供选路使用。
		if (++it->second.next == total)
		{
			m_pMemDb->m_serviceTbl.ReplaceByIndex(index, it->second.routes, &changed);
			m_serviceSnapshots.erase(it);
		}
	}
	else if (msg->message.head.cNextFlag == 0)
	{
		m_serviceSnapshots.erase(index);
		m_pMemDb->m_serviceTbl.ReplaceByIndex(index, rows, &changed);
	}
	// 缺少总片数的旧式续包无法证明完整性，只能按软状态逐条合并，不能删除未出现的其他行。
	else
	{
		// Legacy fragmented snapshots have no final marker: retain soft-state semantics.
		for (size_t i = 0; i < rows.size(); ++i)
			m_pMemDb->AddServiceRoute(rows[i]);
	}
	if (changed && m_pRes->g_nRegOtherDreb == 1)
		m_pRes->g_bServiceRouteDirty = true;
	m_pMemPool->PoolFree(msg);
}

// 按应答中保留的 s_Sinfo 定位原请求方，而不是使用请求的目标服务字段。
// 源在本节点时验证连接下标、时间戳、角色，服务源还需验证实例仍绑定该连接，防止应答串线。
// 源在远端时选择通向源节点的下一跳，并排除应答来路；无法定位时释放应答，不生成应答的应答。
void CMsgProcThread::TransMsgAns(S_DREB_RSMSG *msg)
{
	// s_Sinfo 从请求阶段保存至今，包含请求源总线、连接下标与时间戳，是回包定位依据。
	const auto &source = msg->message.head.s_Sinfo;
	if (!source.s_nNodeId || !source.s_cNodePrivateId)
	{
		m_pMemPool->PoolFree(msg);
		return;
	}
	int nextIndex;
	if (source.s_nNodeId == m_pRes->g_nDrebId && (unsigned char)source.s_cNodePrivateId == m_pRes->g_nDrebPrivateId)
	{
		// 时间戳及角色均需匹配，防止旧请求的应答被发送到 index 复用后的无关连接。
		CSocketInfo *socket = m_pSocketMgr->at(source.s_nIndex);
		if (!socket || socket->m_nConntime != source.s_nTimestamp ||
		    (socket->m_nType != SOCK_CLI && socket->m_nType != SOCK_SRV))
		{
			m_pMemPool->PoolFree(msg);
			return;
		}
		if (socket->m_nType == SOCK_SRV)
		{
			S_SVR_ROUTE server;
			if (!m_pMemDb->SelectSvr(source.s_nSvrMainId, source.s_cSvrPrivateId, server) || server.bIsClose ||
			    server.nIndex != source.s_nIndex)
			{
				m_pMemPool->PoolFree(msg);
				return;
			}
		}
		nextIndex = source.s_nIndex;
		msg->msghead.connecttime = source.s_nTimestamp;
	}
	else
	{
		// 远端应答按原请求源节点选路；当前 socket 是应答来路，排除它以避免立即折返。
		S_DREB_ROUTE route = {};
		const int excluded =
		    (msg->msghead.sockettype == SOCK_DREB || msg->msghead.sockettype == SOCK_TODREB) ? msg->msghead.index : -1;
		if (!m_pMemDb->SelectForwardRoute(source.s_nNodeId, source.s_cNodePrivateId, excluded, route))
		{
			m_pMemPool->PoolFree(msg);
			return;
		}
		nextIndex = route.nIndex;
	}
	if (m_pRes->g_nCascadeMode && source.s_nNodeId != 0 &&
	    !(source.s_nNodeId == m_pRes->g_nDrebId && (unsigned char)source.s_cNodePrivateId == m_pRes->g_nDrebPrivateId) &&
	    m_pSocketMgr->at(nextIndex)->m_bCascadeV2)
	{
		ForwardV2Response(msg, nextIndex);
		return;
	}
	const int result = m_pSocketMgr->at(nextIndex)->SendMsg(msg);
	if (result < 0 || result == 100)
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "Response forwarding failed");
}

// 接收本地服务功能注册，先验证报文中的服务实例确实属于发报连接。
// 把功能展开为 nStep=0 的临时服务行；若声明分片，则按连接身份和顺序收齐后再更新功能表。
// 成功提交时删除连接建立时 nFuncNo=0 的占位行，加入本次功能并标脏，让邻居重新获知目录。
// 功能数量为零转入 OnCmdUnServiceReg；未完成片或非法片只影响组装状态，不提前提交临时功能。
void CMsgProcThread::OnCmdServiceReg(S_DREB_RSMSG *msg)
{
	const int index = msg->msghead.index;
	const size_t prefix = offsetof(S_SERVICEREG_MSG, nFuncNo);
	if (msg->message.head.nLen < sizeof(S_SERVICEREG_MSG) || m_pSocketMgr->at(index)->m_nType != SOCK_SRV)
	{
		m_pMemPool->PoolFree(msg);
		return;
	}
	// 用 memcpy 取固定头再转换字段，临时结构用于校验和构造，不直接提交网络内存。
	S_SERVICEREG_MSG registration;
	memcpy(&registration, msg->message.buffer, sizeof(registration));
	m_pDrebEndian.Endian2LocalHost((unsigned char *)&registration.nSvrMainId, sizeof(registration.nSvrMainId));
	m_pDrebEndian.Endian2LocalHost((unsigned char *)&registration.nFuncNum, sizeof(registration.nFuncNum));
	S_SVR_ROUTE server;
	// 服务号存在还不够，必须确认它当前绑定本 index，避免一个连接改写另一个实例的功能。
	if (!m_pMemDb->SelectSvr(registration.nSvrMainId, registration.cSvrPrivateId, server) || server.bIsClose ||
	    server.nIndex != index ||
	    msg->message.head.nLen < prefix + size_t(registration.nFuncNum) * sizeof(unsigned int))
	{
		m_registrationSnapshots.erase(index);
		m_pMemPool->PoolFree(msg);
		return;
	}
	if (!registration.nFuncNum)
	{
		OnCmdUnServiceReg(msg);
		return;
	}
	std::vector<S_SERVICE_ROUTE> routes;
	routes.reserve(registration.nFuncNum);
	for (unsigned int i = 0; i < registration.nFuncNum; ++i)
	{
		S_SERVICE_ROUTE route = {};
		route.nNodeId = m_pRes->g_nDrebId;
		route.cNodePrivateId = m_pRes->g_nDrebPrivateId;
		route.nSvrMainId = registration.nSvrMainId;
		route.cSvrPrivateId = registration.cSvrPrivateId;
		route.nIndex = index;
		route.nbandwidth = 10240000;
		route.nUpdateTime = time(NULL);
		memcpy(&route.nFuncNo, msg->message.buffer + prefix + i * sizeof(unsigned int), sizeof(unsigned int));
		m_pDrebEndian.Endian2LocalHost((unsigned char *)&route.nFuncNo, sizeof(route.nFuncNo));
		routes.push_back(route);
	}
	// 本地注册的分片缓存与总线服务目录缓存分开；这里按连接代次、总片数和片号检查。
	const unsigned short total = msg->message.head.n_Ninfo.n_nNextNo;
	const unsigned short part = msg->message.head.n_Ninfo.n_nNextOffset;
	if (total)
	{
		if (part >= total || (part == 0) != (msg->message.head.cNextFlag == 0))
		{
			m_registrationSnapshots.erase(index);
			m_pMemPool->PoolFree(msg);
			return;
		}
		if (part == 0)
		{
			ServiceSnapshot snapshot = {};
			snapshot.connecttime = msg->msghead.connecttime;
			snapshot.total = total;
			snapshot.started = time(NULL);
			m_registrationSnapshots[index] = snapshot;
		}
		auto pending = m_registrationSnapshots.find(index);
		if (pending == m_registrationSnapshots.end() || pending->second.connecttime != msg->msghead.connecttime ||
		    pending->second.total != total || pending->second.next != part ||
		    time(NULL) - pending->second.started > 60 || pending->second.routes.size() + routes.size() > 1048576)
		{
			m_registrationSnapshots.erase(index);
			m_pMemPool->PoolFree(msg);
			return;
		}
		pending->second.routes.insert(pending->second.routes.end(), routes.begin(), routes.end());
		// 还有后续片时释放当前报文并等待，不把半份注册列表暴露给路由查询。
		if (++pending->second.next < total)
		{
			m_pMemPool->PoolFree(msg);
			return;
		}
		routes.swap(pending->second.routes);
		m_registrationSnapshots.erase(pending);
	}
	else
	{
		m_registrationSnapshots.erase(index);
	}
	// Keep the existing additive RegisterDreb contract; publish completed batches only.
	// 这里删除的是功能号 0 的占位项；随后 AddServiceRoute 合并这次提交的具体功能。
	m_pMemDb->m_serviceTbl.Delete(
	    index, m_pRes->g_nDrebId, m_pRes->g_nDrebPrivateId, registration.nSvrMainId, registration.cSvrPrivateId, 0);
	for (const auto &route : routes)
		m_pMemDb->AddServiceRoute(route);
	m_pRes->g_bServiceRouteDirty = true;
	m_pMemPool->PoolFree(msg);
}

// 撤销当前服务实例的全部功能注册，要求实例仍由发送连接拥有。
// 清理未完成注册快照后删除功能目录，再补回功能号 0 的实例占位行；服务 TCP 连接继续存在。
// 与 OnCmdDelSvr 不同，这里取消功能，不注销服务连接。
void CMsgProcThread::OnCmdUnServiceReg(S_DREB_RSMSG *msg)
{
	const int index = msg->msghead.index;
	if (msg->message.head.nLen < sizeof(S_SERVICEREG_MSG) || m_pSocketMgr->at(index)->m_nType != SOCK_SRV)
	{
		m_pMemPool->PoolFree(msg);
		return;
	}
	S_SERVICEREG_MSG registration;
	memcpy(&registration, msg->message.buffer, sizeof(registration));
	m_pDrebEndian.Endian2LocalHost((unsigned char *)&registration.nSvrMainId, sizeof(registration.nSvrMainId));
	S_SVR_ROUTE server;
	if (!m_pMemDb->SelectSvr(registration.nSvrMainId, registration.cSvrPrivateId, server) || server.bIsClose ||
	    server.nIndex != index)
	{
		m_pMemPool->PoolFree(msg);
		return;
	}
	m_registrationSnapshots.erase(index);
	m_pMemDb->UnRegisterService(
	    m_pRes->g_nDrebId, m_pRes->g_nDrebPrivateId, registration.nSvrMainId, registration.cSvrPrivateId);
	// 取消功能后保留服务身份占位，后续仍可按服务号投递；与注销服务连接区分。
	S_SERVICE_ROUTE route = {};
	route.nNodeId = m_pRes->g_nDrebId;
	route.cNodePrivateId = m_pRes->g_nDrebPrivateId;
	route.nSvrMainId = registration.nSvrMainId;
	route.cSvrPrivateId = registration.cSvrPrivateId;
	route.nIndex = index;
	route.nbandwidth = 10240000;
	route.nUpdateTime = time(NULL);
	m_pMemDb->AddServiceRoute(route);
	m_pRes->g_bServiceRouteDirty = true;
	m_pMemPool->PoolFree(msg);
}
// 总线监控请求入口；应答交给 TransMsgAns，目标为远端时先按节点路由转发。
// 目标由本节点处理时，以 d_nServiceNo 选择节点信息、主机、功能/路由表、统计或定时器控制。
// 具体 Monitor_* 函数原地构造 XML/文本应答并接管原消息，未知监控功能返回错误。
void CMsgProcThread::OnCmdMonitorDreb(S_DREB_RSMSG *msg)
{
	if (msg->message.head.cRaflag == 1) //应答
	{
		TransMsgAns(msg);
		return;
	}
	if (msg->message.head.d_Dinfo.d_nNodeId > 0) // 发给指定的dreb节点的，判断是否通过路由转发
	{
		if (msg->message.head.d_Dinfo.d_nNodeId == m_pRes->g_nDrebId &&
		    (unsigned char)msg->message.head.d_Dinfo.d_cNodePrivateId == m_pRes->g_nDrebPrivateId)
		{
		}
		else //不是本节点的请球，路由转发
		{
			S_DREB_ROUTE dreb;
			if (!m_pMemDb->SelectRoute(
			        msg->message.head.d_Dinfo.d_nNodeId, msg->message.head.d_Dinfo.d_cNodePrivateId, dreb))
			{
				m_log->LogMp(LOG_ERROR,
				             __FILE__,
				             __LINE__,
				             "路由[%d %d]不存在，可能是数据总线节点未注册",
				             msg->message.head.d_Dinfo.d_nNodeId,
				             msg->message.head.d_Dinfo.d_cNodePrivateId);
				AnsMsg(msg, ERR_DREBROUTE, "路由不存在，可能是数据总线节点未注册");
				//WriteErrLog(8,msg->message);
				return;
			}

			if (dreb.nIndex < 1)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "怎么会出现路由指向本身呢");
				m_pMemPool->PoolFree(msg);
				return;
			}
			if (m_log->isWrite(LOG_DEBUG))
			{
				m_log->LogMp(
				    LOG_DEBUG,
				    __FILE__,
				    __LINE__,
				    "将数据发给路由处理nIndex=%d %s nCmd=%d %s cRaFlag=%d cZip=%d s_nHook=%d s_nSerial=%d nLen=%d ",
				    dreb.nIndex,
				    GetIndexFlag(dreb.nIndex).c_str(),
				    msg->message.head.cCmd,
				    GetDrebCmdType(msg->message.head.cCmd).c_str(),
				    msg->message.head.cRaflag,
				    msg->message.head.cZip,
				    msg->message.head.s_Sinfo.s_nHook,
				    msg->message.head.s_Sinfo.s_nSerial,
				    msg->message.head.nLen);
			}

			if (!dreb.bIsClose)
			{
				m_pSocketMgr->at(dreb.nIndex)->SendMsg(msg);
			}
			else if (dreb.pSendQueue->PutSendMsg(msg) != 0)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "入发送队列失败");
				return;
			}
			return;
		}
	}
	// #define  DREBMONI_INFO          1     //dreb信息 当前节点、当前节点服务
	// #define  DREBMONI_HOST          2     //主机信息 CPU 碰盘 内存
	// #define  DREBMONI_CURTXLIST     3     //dreb信息 当前节点交易列表
	// #define  DREBMONI_ROUTEDREB     4     //dreb路由信息 节点路由表
	// #define  DREBMONI_ROUTESERVICE  5     //dreb路由信息 服务交易路由表
	// #define  DREBMONI_REPORT        6     //dreb运行统计信息
	// #define  DREBMONI_CONNINFO      7     //dreb连接信息
	// #define  DREBMONI_REPORTSTART   8     //dreb开始统计信息 pack/s byte/s
	// #define  DREBMONI_REPORTSTOP    9     //dreb停止统计信息
	// 监控子功能使用 d_nServiceNo，不能与普通业务功能注册或 V2 STATE 载荷混为一谈。
	switch (msg->message.head.d_Dinfo.d_nServiceNo)
	{
	case DREBMONI_INFO:
		Monitor_info(msg);
		break;
	case DREBMONI_HOST:
		Monitor_Host(msg);
		break;
	case DREBMONI_CURTXLIST:
		Monitor_CurTxList(msg);
		break;
	case DREBMONI_ROUTEDREB:
		Monitor_RouteDreb(msg);
		break;
	case DREBMONI_ROUTESERVICE:
		Monitor_RouteService(msg);
		break;
	case DREBMONI_REPORT:
		Monitor_Report(msg);
		break;
	case DREBMONI_CONNINFO:
		Monitor_ConnInfo(msg);
		break;
	case DREBMONI_REPORTSTART:
		Monitor_ReportStart(msg);
		break;
	case DREBMONI_REPORTSTOP:
		Monitor_ReportStop(msg);
		break;
	default:
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "无此监控交易类型 %d", msg->message.head.d_Dinfo.d_nServiceNo);
		AnsMsg(msg, ERR_FUNCNOTFUND, "无此监控交易类型");
		//WriteErrLog(8,msg->message);
		break;
	}
	return;
}

// 将 BPC 监控命令转发到被监控的服务进程，必须指定服务主号。
// 已指定目标总线时先决定本地服务还是远端节点；未指定总线时复用服务选路定位实例。
// 该命令不在本模块解释 BPC 监控内容，应答通过原请求源上下文返回。
void CMsgProcThread::OnCmdMonitorBpc(S_DREB_RSMSG *msg)
{
	if (msg->message.head.cRaflag == 1) //应答
	{
		TransMsgAns(msg);
		return;
	}
	if (msg->message.head.d_Dinfo.d_nSvrMainId < 1)
	{
		//服务未填写
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "未指定公共服务号[%d]", msg->message.head.d_Dinfo.d_nSvrMainId);
		AnsMsg(msg, ERR_SVRNOTREGISTER, "未指定公共服务号");
		return;
	}
	bool bRet;
	// 指定节点时先定位总线；没有节点限制的监控请求最后转入通用服务解析。
	if (msg->message.head.d_Dinfo.d_nNodeId > 0)
	{
		//首先判断是否本总线节点
		if (msg->message.head.d_Dinfo.d_nNodeId == m_pRes->g_nDrebId)
		{
			//公共节点相同
			if (0 == msg->message.head.d_Dinfo.d_cNodePrivateId ||
			    (unsigned char)msg->message.head.d_Dinfo.d_cNodePrivateId == m_pRes->g_nDrebPrivateId)
			{
				S_SERVICE_ROUTE rt;
				//公共节点相同，私有节点为0或就是本节点
				//本地连接的服务
				if (0 == msg->message.head.d_Dinfo.d_cNodePrivateId)
				{
					bRet = m_pMemDb->SelectLocalBySvr(msg->message.head.d_Dinfo.d_nSvrMainId, rt);
				}
				else
				{
					bRet = m_pMemDb->SelectLocalBySvr(
					    msg->message.head.d_Dinfo.d_nSvrMainId, msg->message.head.d_Dinfo.d_cNodePrivateId, rt);
				}
				if (!bRet)
				{
					m_log->LogMp(
					    LOG_ERROR,
					    __FILE__,
					    __LINE__,
					    "路由错误 根据总线节点-服务路由，找不到服务 [%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d]  业务数据长度[%d]",
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    GetDrebCmdType(msg->message.head.cCmd).c_str(),
					    msg->message.head.cNextFlag,
					    msg->message.head.cRaflag,
					    msg->message.head.d_Dinfo.d_nServiceNo,
					    msg->message.head.s_Sinfo.s_nNodeId,
					    msg->message.head.s_Sinfo.s_cNodePrivateId,
					    msg->message.head.s_Sinfo.s_nDrebSerial,
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    msg->message.head.nLen);
					AnsMsg(msg, ERR_SVRNOTREGISTER, "根据总线节点-服务路由，找不到服务");
					return;
				}
				//发给指定服务
				//转发至服务
				if (m_log->isWrite(LOG_DEBUG))
				{
					m_log->LogMp(
					    LOG_DEBUG,
					    __FILE__,
					    __LINE__,
					    "将数据发给本地服务处理 [%d %s] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d]  业务数据长度[%d]",
					    rt.nIndex,
					    GetIndexFlag(rt.nIndex).c_str(),
					    GetDrebCmdType(msg->message.head.cCmd).c_str(),
					    msg->message.head.cNextFlag,
					    msg->message.head.cRaflag,
					    msg->message.head.d_Dinfo.d_nServiceNo,
					    msg->message.head.s_Sinfo.s_nNodeId,
					    msg->message.head.s_Sinfo.s_cNodePrivateId,
					    msg->message.head.s_Sinfo.s_nDrebSerial,
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    msg->message.head.nLen);
				}

				m_pSocketMgr->at(rt.nIndex)->SendMsg(msg);

				return;
			}
			//公共节点相同但私有节点不相同，所以通过下面的路由方式
		}

		S_DREB_ROUTE dreb;
		//不是本节点，要通过路由转发
		if (0 == msg->message.head.d_Dinfo.d_cNodePrivateId)
		{
			bRet = m_pMemDb->SelectRoute(msg->message.head.d_Dinfo.d_nNodeId, dreb);
		}
		else
		{
			bRet = m_pMemDb->SelectRoute(
			    msg->message.head.d_Dinfo.d_nNodeId, msg->message.head.d_Dinfo.d_cNodePrivateId, dreb);
		}
		if (!bRet)
		{
			m_log->LogMp(LOG_ERROR,
			             __FILE__,
			             __LINE__,
			             "路由错误 找不到总线节点[%d %d]的路由",
			             msg->message.head.d_Dinfo.d_nNodeId,
			             msg->message.head.d_Dinfo.d_cNodePrivateId);
			AnsMsg(msg, ERR_DREBROUTE, "路由错误");
			return;
		}
		if (0 == dreb.nStep)
		{
			//怎么可能呢，若是本节点应该在上面才对
			m_log->LogMp(
			    LOG_ERROR,
			    __FILE__,
			    __LINE__,
			    "路由错误 [%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d]  业务数据长度[%d]",
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    GetDrebCmdType(msg->message.head.cCmd).c_str(),
			    msg->message.head.cNextFlag,
			    msg->message.head.cRaflag,
			    msg->message.head.d_Dinfo.d_nServiceNo,
			    msg->message.head.s_Sinfo.s_nNodeId,
			    msg->message.head.s_Sinfo.s_cNodePrivateId,
			    msg->message.head.s_Sinfo.s_nDrebSerial,
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    msg->message.head.nLen);
			m_log->LogMp(LOG_ERROR,
			             __FILE__,
			             __LINE__,
			             "路由错误 总线节点路由出错 当前节点[%d %d] 路由目标节点[%d %d] nStep[%d]",
			             m_pRes->g_nDrebId,
			             m_pRes->g_nDrebPrivateId,
			             dreb.nNodeId,
			             dreb.cNodePrivateId,
			             dreb.nStep);
			AnsMsg(msg, ERR_DREBROUTE, "路由错误");
			return;
		}
		if (m_log->isWrite(LOG_DEBUG))
		{
			m_log->LogMp(
			    LOG_DEBUG,
			    __FILE__,
			    __LINE__,
			    "将数据发给路由处理 [%d %s] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d]  业务数据长度[%d]",
			    dreb.nIndex,
			    GetIndexFlag(dreb.nIndex).c_str(),
			    GetDrebCmdType(msg->message.head.cCmd).c_str(),
			    msg->message.head.cNextFlag,
			    msg->message.head.cRaflag,
			    msg->message.head.d_Dinfo.d_nServiceNo,
			    msg->message.head.s_Sinfo.s_nNodeId,
			    msg->message.head.s_Sinfo.s_cNodePrivateId,
			    msg->message.head.s_Sinfo.s_nDrebSerial,
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    msg->message.head.nLen);
		}

		if (!dreb.bIsClose)
		{
			m_pSocketMgr->at(dreb.nIndex)->SendMsg(msg);
		}
		else
		{
			if (m_log->isWrite(LOG_WARNNING))
			{
				m_log->LogMp(
				    LOG_WARNNING,
				    __FILE__,
				    __LINE__,
				    "路由连接已断开，暂缓发送[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d]  业务数据长度[%d]",
				    msg->message.head.d_Dinfo.d_nNodeId,
				    msg->message.head.d_Dinfo.d_cNodePrivateId,
				    msg->message.head.d_Dinfo.d_nSvrMainId,
				    msg->message.head.d_Dinfo.d_cSvrPrivateId,
				    GetDrebCmdType(msg->message.head.cCmd).c_str(),
				    msg->message.head.cNextFlag,
				    msg->message.head.cRaflag,
				    msg->message.head.d_Dinfo.d_nServiceNo,
				    msg->message.head.s_Sinfo.s_nNodeId,
				    msg->message.head.s_Sinfo.s_cNodePrivateId,
				    msg->message.head.s_Sinfo.s_nDrebSerial,
				    msg->message.head.d_Dinfo.d_nNodeId,
				    msg->message.head.d_Dinfo.d_cNodePrivateId,
				    msg->message.head.d_Dinfo.d_nSvrMainId,
				    msg->message.head.d_Dinfo.d_cSvrPrivateId,
				    msg->message.head.nLen);
			}

			if (dreb.pSendQueue->PutSendMsg(msg) != 0)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "入发送队列失败");
			}
		}
		return;
	}
	else
	{
		RouteMsgRequestBySvr(msg, false);
	}
}

//DREBMONI_INFO
// 返回本节点标识、启动时间和登记的服务实例列表，结果编码为单帧 XML。
// 直接在请求消息上构造 cRaflag=1、cDrebAffirm=0 的监控应答，然后交给来路 socket 发送。
void CMsgProcThread::Monitor_info(S_DREB_RSMSG *msg)
{
	// 监控查询返回实际查询内容，cDrebAffirm=0；区别于仅表示转发被接受的总线确认。
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = SUCCESS;

	CBF_Xml xmlpack;
	xmlpack.SetNodeValueByPath("Monitor/公共节点", false, m_pRes->g_nDrebId);
	xmlpack.SetNodeValueByPath("Monitor/私有节点", false, m_pRes->g_nDrebPrivateId);
	xmlpack.SetNodeValueByPath("Monitor/启动时间", false, m_pRes->g_pDrebStatInfo.m_sStartDate, false);
	//取所有注册的服务，在本dreb上注册的
	std::vector<S_SVR_ROUTE> svrlist;
	m_pMemDb->GetAllSvr(svrlist);
	for (unsigned int i = 0; i < svrlist.size(); i++)
	{
		CXmlNode *svrnode = xmlpack.AddNodeByPath("Monitor/服务列表", false, "服务", false, "");
		if (svrnode != NULL)
		{
			svrnode->SetAttribute("公共服务号", false, (int)svrlist[i].nSvrMainId);
			svrnode->SetAttribute("私有服务号", false, (int)svrlist[i].cSvrPrivateId);
			svrnode->SetAttribute("状态", false, (int)svrlist[i].bIsClose);
			svrnode->SetAttribute("连接", false, (int)svrlist[i].nIndex);
		}
	}
	// XML 按单帧载荷容量序列化；失败分支将完整 XML 另写诊断文件，不在此处做多包协议。
	int len = DREBDATASIZE;
	if (!xmlpack.ToBuffer(msg->message.buffer, len))
	{
		sprintf(msg->message.buffer, "缓冲不足，请下载dreb.txt查看");
		msg->message.head.nLen = strlen(msg->message.buffer);
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "缓冲不足");
		xmlpack.ToFile("dreb.txt");
	}
	else
	{
		msg->message.head.nLen = len;
	}

	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}
	return;
}
//DREBMONI_HOST
// 查询消息池状态及定时器缓存的 CPU、内存、磁盘采样，组织为主机监控 XML。
// GetHostInfo 读取已有采样，当前函数负责组包；结果受单个 DREB 载荷大小限制。
void CMsgProcThread::Monitor_Host(S_DREB_RSMSG *msg)
{
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = SUCCESS;

	CBF_Xml xmlpack;
	xmlpack.SetNodeValueByPath("Monitor/公共节点", false, m_pRes->g_nDrebId);
	xmlpack.SetNodeValueByPath("Monitor/私有节点", false, m_pRes->g_nDrebPrivateId);
	xmlpack.SetNodeValueByPath("Monitor/启动时间", false, m_pRes->g_pDrebStatInfo.m_sStartDate, false);

	// 池统计单位是消息块数量，不是字节；CPU/内存/磁盘数据取自定时器维护的采样缓存。
	int total;
	int unused;
	m_pMemPool->PoolInfo(total, unused);
	xmlpack.SetNodeAttribute("Monitor/内存缓冲池", false, "总分配", false, total);
	xmlpack.SetNodeAttribute("Monitor/内存缓冲池", false, "未使用", false, unused);
	xmlpack.SetNodeAttribute(
	    "Monitor/内存缓冲池", false, "每块大小", false, (int)(sizeof(DREBQUEUEMSG_HEAD) + DREBBUFSIZE + 1));
	//取主机信息
	S_MONITOR_HOST hf;
	V_MonitorDiskInfo di;
	g_pDrebTimer.GetHostInfo(hf, di);

	xmlpack.SetNodeValueByPath("Monitor/主机资源/CPU", false, (int)hf.nCpuRate);

	xmlpack.SetNodeValueByPath("Monitor/主机资源/内存", false, "", false);
	xmlpack.SetNodeAttribute("Monitor/主机资源/内存", false, "总大小M", false, (int)hf.nTotalMemory);
	xmlpack.SetNodeAttribute("Monitor/主机资源/内存", false, "使用M", false, (int)hf.nUsedMemory);

	for (unsigned int i = 0; i < di.size(); i++)
	{
		CXmlNode *disknode = xmlpack.AddNodeByPath("Monitor/主机资源/磁盘列表", false, "磁盘", false, "");
		if (disknode != NULL)
		{
			disknode->SetAttribute("名称", false, di[i].sDiskName);
			disknode->SetAttribute("总大小M", false, (int)di[i].nTotalSpace);
			disknode->SetAttribute("使用大小M", false, (int)di[i].nUsedSpace);
		}
	}
	int len = DREBDATASIZE;
	if (!xmlpack.ToBuffer(msg->message.buffer, len))
	{
		sprintf(msg->message.buffer, "缓冲不足，请下载host.txt查看");
		msg->message.head.nLen = strlen(msg->message.buffer);
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "缓冲不足");
		xmlpack.ToFile("host.txt");
	}
	else
	{
		msg->message.head.nLen = len;
	}

	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}

	return;
}
//DREBMONI_CURTXLIST
// 列出本节点已注册的服务功能，先按服务实例分组，再输出每组功能号。
// 只选择 nStep=0 的条目，远端服务功能不会被当成本机注册项列出。
void CMsgProcThread::Monitor_CurTxList(S_DREB_RSMSG *msg)
{
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = SUCCESS;

	//取所有交易
	std::vector<S_SERVICE_ROUTE *> slist;
	m_pMemDb->GetAllServiceOrder(slist);
	CBF_Xml monixml;
	monixml.SetNodeValueByPath("Monitor/公共节点", false, m_pRes->g_nDrebId);
	monixml.SetNodeValueByPath("Monitor/私有节点", false, m_pRes->g_nDrebPrivateId);
	monixml.SetNodeValueByPath("Monitor/启动时间", false, m_pRes->g_pDrebStatInfo.m_sStartDate, false);
	monixml.SetNodeValueByPath("Monitor/服务列表", false, "", false);
	char tmpchar[30];
	int nSvrMainId = 0;
	int cSvrPrivateId = 0;

	char svrname[40];
	char txnodename[100];
	bzero(svrname, sizeof(svrname));
	bzero(txnodename, sizeof(txnodename));
	for (unsigned int i = 0; i < slist.size(); i++)
	{
		// nStep=0 标识本节点拥有的注册，远端投影/路由条目不列入本机功能清单。
		if (slist[i]->nStep != 0) //去掉非本地的交易信息
		{
			continue;
		}
		if (nSvrMainId != slist[i]->nSvrMainId || cSvrPrivateId != slist[i]->cSvrPrivateId)
		{
			//一个新的服务
			sprintf(svrname, "%d_%d", slist[i]->nSvrMainId, slist[i]->cSvrPrivateId);
			monixml.AddNodeByPath("Monitor/服务列表", false, svrname, false, "", false);
			nSvrMainId = slist[i]->nSvrMainId;
			cSvrPrivateId = slist[i]->cSvrPrivateId;
		}
		sprintf(txnodename, "Monitor/服务列表/%s", svrname);
		sprintf(tmpchar, "%d", slist[i]->nFuncNo);
		monixml.AddNodeByPath(txnodename, false, tmpchar, false, "", false);
	}
	int ret = DREBDATASIZE;
	if (!monixml.ToBuffer(msg->message.buffer, ret))
	{
		sprintf(msg->message.buffer, "交易数%d太多，缓冲不足，请下载curtxlist.txt查看", slist.size());
		msg->message.head.nLen = strlen(msg->message.buffer);
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "交易数太多，缓冲不足");
		monixml.ToFile("curtxlist.txt");
	}
	else
	{
		msg->message.head.nLen = ret;
	}
	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}

	return;
}
//DREBMONI_ROUTEDREB
// 合并旧协议节点路由与 V2 有效源快照，返回当前已知节点的路由 XML。
// V2 每个远端节点显示一条最短路径；没有可用路径也保留条目并标记不可达。
// 保留原有 XML 节点和五个基础属性，另为 V2 补充协议、状态、完整路径及带宽口径。
void CMsgProcThread::Monitor_RouteDreb(S_DREB_RSMSG *msg)
{
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = SUCCESS;

	CBF_Xml xmlpack;
	xmlpack.SetNodeValueByPath("Monitor/公共节点", false, m_pRes->g_nDrebId);
	xmlpack.SetNodeValueByPath("Monitor/私有节点", false, m_pRes->g_nDrebPrivateId);
	xmlpack.SetNodeValueByPath("Monitor/启动时间", false, m_pRes->g_pDrebStatInfo.m_sStartDate, false);
	xmlpack.SetNodeValueByPath("Monitor/路由表", false, "", false);
	unsigned int i;
	std::vector<S_DREB_ROUTE *> dreblist;

	// 保留直连节点及旧协议学到的间接路由，兼容未启用 V2 和混合组网的监控。
	m_pMemDb->GetAllDreb(dreblist);
	m_pMemDb->GetRouteList(dreblist);

	drebv2::Engine *cascade = NULL;
	const uint32_t now = (uint32_t)time(NULL);
	if (m_pRes->g_nCascadeMode && m_pRes->g_cascade.m_nLocalNode)
	{
		cascade = &m_pRes->g_cascade;
		// BuildGraph 会删除过期快照，必须在遍历 m_mapRecords 前执行，避免迭代器失效。
		// 本次查询固定使用同一个 now，后续 Path 不会再次触发本秒的过期删除。
		cascade->BuildGraph(now);
	}

	for (i = 0; i < dreblist.size(); i++)
	{
		const drebv2::Node node = drebv2::Id(dreblist[i]->nNodeId, (unsigned char)dreblist[i]->cNodePrivateId);
		bool v2Peer = false;
		if (cascade)
		{
			auto peer = cascade->m_mapPeers.find((int)dreblist[i]->nIndex);
			v2Peer = peer != cascade->m_mapPeers.end() && peer->second == node;
			// 有快照的目标由图查询输出；历史 V2 目标过期后也不能退回旧表伪装成可达。
			// 尚在直连但缺快照的邻居仍显示待同步，保留握手后的诊断入口。
			if (cascade->m_mapRecords.count(node) || (cascade->m_mapWatermarks.count(node) && !v2Peer))
				continue;
		}
		CXmlNode *routenode = xmlpack.AddNodeByPath("Monitor/路由表", false, "路由", false, "");
		if (routenode != NULL)
		{
			routenode->SetAttribute("公共节点", false, (int)dreblist[i]->nNodeId);
			routenode->SetAttribute("私有节点", false, (int)dreblist[i]->cNodePrivateId);
			routenode->SetAttribute("连接", false, (int)dreblist[i]->nIndex);
			routenode->SetAttribute("步进", false, (int)dreblist[i]->nStep);
			routenode->SetAttribute("带宽", false, (int)dreblist[i]->nbandwidth);
			// 已协商成功但尚未收到快照的 V2 直连邻居仍显示，不能提前当作图路由可用。
			if (v2Peer)
			{
				routenode->SetAttribute("协议", false, "V2");
				routenode->SetAttribute("状态", false, "待同步");
			}
		}
	}

	if (cascade)
		for (const auto &entry : cascade->m_mapRecords)
		{
			const drebv2::Node node = entry.first;
			// 本机身份已经在 Monitor 根信息中给出；无服务的远端节点也必须显示。
			if (node == cascade->m_nLocalNode || !entry.second.Live(now))
				continue;
			drebv2::Route route;
			// Path 只查询并复制一条最短路径，不推进业务 SelectPath 的轮询游标。
			const bool reachable = cascade->Path(node, -1, route, now);
			int bandwidth = 0;
			std::string path;
			if (reachable)
			{
				// V2 快照不传播带宽；基础属性沿用首跳链路的配置值，未知时为 0。
				for (const auto *link : dreblist)
					if (!link->bIsClose && link->nStep == 1 && link->nIndex == (unsigned)route.nIndex)
					{
						bandwidth = (int)link->nbandwidth;
						break;
					}
				for (auto hop : route.vNodes)
				{
					char identity[32];
					sprintf(identity, "%u.%u", (unsigned)(hop >> 8), (unsigned)(hop & 255));
					if (!path.empty())
						path += " - ";
					path += identity;
				}
			}
			CXmlNode *routenode = xmlpack.AddNodeByPath("Monitor/路由表", false, "路由", false, "");
			if (routenode == NULL)
				continue;
			routenode->SetAttribute("公共节点", false, (int)(node >> 8));
			routenode->SetAttribute("私有节点", false, (int)(node & 255));
			routenode->SetAttribute("连接", false, reachable ? route.nIndex : 0);
			// 无路沿用旧表的步进 100，并通过状态明确区分，避免伪造可用的首跳连接。
			routenode->SetAttribute("步进", false, reachable ? (int)route.vNodes.size() - 1 : 100);
			routenode->SetAttribute("带宽", false, bandwidth);
			routenode->SetAttribute("协议", false, "V2");
			routenode->SetAttribute("状态", false, reachable ? "可达" : "不可达");
			routenode->SetAttribute("路径", false, path);
			routenode->SetAttribute("带宽口径", false, "首跳链路配置值，非端到端带宽");
		}

	int ret = DREBDATASIZE;
	if (!xmlpack.ToBuffer(msg->message.buffer, ret))
	{
		sprintf(msg->message.buffer, "缓冲不足，请下载drebroute.txt查看");
		msg->message.head.nLen = strlen(msg->message.buffer);
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "缓冲不足");
		xmlpack.ToFile("drebroute.txt");
	}
	else
	{
		msg->message.head.nLen = ret;
	}
	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}

	return;
}
//DREBMONI_ROUTESERVICE
// 读取按总线/服务排序的功能目录，以分组文本放入“交易路由表”XML 节点。
// 既包含本地行也包含远端行；nIndex、nStep 与功能列表用于排查目标绑定和可达距离。
void CMsgProcThread::Monitor_RouteService(S_DREB_RSMSG *msg)
{
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = SUCCESS;

	CBF_Xml xmlpack;
	xmlpack.SetNodeValueByPath("Monitor/公共节点", false, m_pRes->g_nDrebId);
	xmlpack.SetNodeValueByPath("Monitor/私有节点", false, m_pRes->g_nDrebPrivateId);
	xmlpack.SetNodeValueByPath("Monitor/启动时间", false, m_pRes->g_pDrebStatInfo.m_sStartDate, false);
	//	xmlpack.SetNodeValueByPath("Monitor/交易路由表",false,"",false);

	unsigned int i;
	std::string routemsg;
	char tmpchar[DREBBUFSIZE];
	//取所有交易
	std::vector<S_SERVICE_ROUTE *> slist;
	m_pMemDb->GetAllServiceOrder(slist);

	sprintf(tmpchar, "\n  DREB SERVICE LIST,  TOTAL SERVICE:%d \n", slist.size());
	routemsg = routemsg + tmpchar;
	int index;
	int nodeid;
	int nodeprivateid;
	int svrid;
	int svrprivateid;

	// 连续的连接/总线/服务身份只输出一次组头，同组所有功能号追加到同一行。
	for (i = 0; i < slist.size(); i++)
	{
		if (i == 0)
		{
			index = slist[i]->nIndex;
			nodeid = slist[i]->nNodeId;
			nodeprivateid = slist[i]->cNodePrivateId;
			svrid = slist[i]->nSvrMainId;
			svrprivateid = slist[i]->cSvrPrivateId;
			sprintf(tmpchar,
			        "    INDEX=%d DREB[%d %d] SVR[%d %d] STEP=%d FUNC=",
			        index,
			        nodeid,
			        nodeprivateid,
			        svrid,
			        svrprivateid,
			        slist[i]->nStep);
			routemsg = routemsg + tmpchar;
		}
		if (index != slist[i]->nIndex || nodeid != slist[i]->nNodeId || nodeprivateid != slist[i]->cNodePrivateId ||
		    svrid != slist[i]->nSvrMainId || svrprivateid != slist[i]->cSvrPrivateId)
		{
			index = slist[i]->nIndex;
			nodeid = slist[i]->nNodeId;
			nodeprivateid = slist[i]->cNodePrivateId;
			svrid = slist[i]->nSvrMainId;
			svrprivateid = slist[i]->cSvrPrivateId;
			sprintf(tmpchar,
			        "\n    INDEX=%d DREB[%d %d] SVR[%d %d] STEP=%d FUNC=",
			        index,
			        nodeid,
			        nodeprivateid,
			        svrid,
			        svrprivateid,
			        slist[i]->nStep);
			routemsg = routemsg + tmpchar;
		}
		//sprintf(tmpchar," %d-i%d",servicelist[i]->nFuncNo,servicelist[i]->nIndex);
		sprintf(tmpchar, " %d", slist[i]->nFuncNo);
		routemsg = routemsg + tmpchar;
	}
	routemsg = routemsg + "\n";

	xmlpack.AddNodeByPath("Monitor/", false, "交易路由表", false, routemsg.c_str(), false);

	int ret = DREBDATASIZE;
	if (!xmlpack.ToBuffer(msg->message.buffer, ret))
	{
		sprintf(msg->message.buffer, "缓冲不足,请下载txroute.txt文件查看");
		msg->message.head.nLen = strlen(msg->message.buffer);
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "缓冲不足");
		xmlpack.ToFile("txroute.txt");
	}
	else
	{
		msg->message.head.nLen = ret;
	}
	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}
	return;
}
//DREBMONI_REPORT
// 把 DrebStatInfo 中现有的每秒统计与累计收发计数编码成监控 XML。
// 本函数读取统计结果，不在此处重新计数；这些计数也不等同于服务业务执行次数。
void CMsgProcThread::Monitor_Report(S_DREB_RSMSG *msg)
{
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = SUCCESS;

	CBF_Xml xmlpack;
	xmlpack.SetNodeValueByPath("Monitor/公共节点", false, m_pRes->g_nDrebId);
	xmlpack.SetNodeValueByPath("Monitor/私有节点", false, m_pRes->g_nDrebPrivateId);
	xmlpack.SetNodeValueByPath("Monitor/启动时间", false, m_pRes->g_pDrebStatInfo.m_sStartDate, false);
	xmlpack.SetNodeValueByPath("Monitor/运行统计", false, "", false);

	// 以下数据分别表示统计模块维护的速率与累计量，本函数只读取它们并格式化。
	xmlpack.AddNodeByPath("Monitor/运行统计", false, "运行日期", false, m_pRes->g_pDrebStatInfo.m_sStartDate, false);
	char tmpchar[100];
	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nRcvPackClient);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "接收客户端数据包数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nRcvByteClient);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "接收客户端字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nAnsPackClient);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "应答客户端数据包数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nAnsByteClient);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "应答客户端字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nTransOutNum);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "转出数据包数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nTransOutByte);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "转出数据字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nTransInNum);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "转入数据包数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nTransInByte);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "转入数据字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nCallSrvNum);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "调用服务次数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nCallSrvByte);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "调用服务字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nSrvAnsNum);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "服务应答数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, g_pDrebTimer.m_sResultDrebInfo.m_nSrvAnsByte);
	xmlpack.AddNodeByPath("Monitor/运行统计/平均每秒", false, "服务应答字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nRcvPackClient);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "接收客户端数据包数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nRcvByteClient);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "接收客户端字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nAnsPackClient);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "应答客户端数据包数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nAnsByteClient);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "应答客户端字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nTransOutNum);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "转出数据包数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nTransOutByte);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "转出数据字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nTransInNum);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "转入数据包数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nTransInByte);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "转入数据字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nCallSrvNum);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "调用服务次数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nCallSrvByte);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "调用服务字节数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nSrvAnsNum);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "服务应答数", false, tmpchar, false);

	sprintf(tmpchar, INT64PFM, m_pRes->g_pDrebStatInfo.m_drebinfo.m_nSrvAnsByte);
	xmlpack.AddNodeByPath("Monitor/运行统计/累计", false, "服务应答字节数", false, tmpchar, false);

	int ret = DREBDATASIZE;
	if (!xmlpack.ToBuffer(msg->message.buffer, ret))
	{
		sprintf(msg->message.buffer, "缓冲不足,请下载drebstat.txt文件查看");
		msg->message.head.nLen = strlen(msg->message.buffer);
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "缓冲不足");
		xmlpack.ToFile("drebstat.txt");
	}
	else
	{
		msg->message.head.nLen = ret;
	}
	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}

	return;
}
//DREBMONI_CONNINFO
// 汇总有效且已完成身份登记的入站客户端、服务与总线连接数。
// 主动连接总线使用预留的前段索引单独列出，配置序号 i 对应 SocketMgr 下标 i+1。
void CMsgProcThread::Monitor_ConnInfo(S_DREB_RSMSG *msg)
{
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = SUCCESS;

	CBF_Xml xmlpack;
	xmlpack.SetNodeValueByPath("Monitor/公共节点", false, m_pRes->g_nDrebId);
	xmlpack.SetNodeValueByPath("Monitor/私有节点", false, m_pRes->g_nDrebPrivateId);
	xmlpack.SetNodeValueByPath("Monitor/启动时间", false, m_pRes->g_pDrebStatInfo.m_sStartDate, false);
	xmlpack.SetNodeValueByPath("Monitor/连接信息", false, "", false);
	unsigned int i;
	int svrconnnum = 0;
	int drebnum = 0;
	int cliconnnum = 0;
	// 前段索引预留给主动连出的中心节点，本循环只统计后段已经建立并通过握手的入站连接。
	for (i = m_pRes->g_pCenterList.size() + 1; i < m_pRes->g_nMaxConnCount; i++)
	{
		if (m_pSocketMgr->at(i)->m_sock != INVALID_SOCKET && m_pSocketMgr->at(i)->m_bChecked)
		{
			if (m_pSocketMgr->at(i)->m_nType == SOCK_DREB)
			{
				drebnum++;
			}
			if (m_pSocketMgr->at(i)->m_nType == SOCK_SRV)
			{
				svrconnnum++;
			}
			if (m_pSocketMgr->at(i)->m_nType == SOCK_CLI)
			{
				cliconnnum++;
			}
		}
	}
	xmlpack.SetNodeAttribute("Monitor/连接信息", false, "连接过来的DREB数", false, drebnum);
	xmlpack.SetNodeAttribute("Monitor/连接信息", false, "客户端数目", false, cliconnnum);
	xmlpack.SetNodeAttribute("Monitor/连接信息", false, "服务数目", false, svrconnnum);
	// 主动连接列表单独输出配置和状态；配置下标 i 在连接管理器中对应 i+1。
	for (i = 0; i < m_pRes->g_pCenterList.size(); i++)
	{
		CXmlNode *tmpnode = xmlpack.AddNodeByPath("Monitor/连接信息", false, "DREB连接", false, "", false);
		if (tmpnode != NULL)
		{
			tmpnode->SetAttribute("ip", false, m_pSocketMgr->at(i + 1)->m_s_center.sAddress, false);
			tmpnode->SetAttribute("port", false, (int)m_pSocketMgr->at(i + 1)->m_s_center.nPort);
			if (m_pSocketMgr->at(i + 1)->m_s_center.bNeedConnect)
			{
				tmpnode->SetAttribute("连接状态", false, "需要连接", false);
			}
			else
			{
				tmpnode->SetAttribute("连接状态", false, "正常", false);
			}
			tmpnode->SetAttribute("对端公共节点", false, (int)m_pSocketMgr->at(i + 1)->m_s_center.nNodeId);
			tmpnode->SetAttribute("对端私有节点", false, (int)m_pSocketMgr->at(i + 1)->m_s_center.cNodePrivateId);
			tmpnode->SetAttribute("带宽", false, m_pSocketMgr->at(i + 1)->m_s_center.nbandwidth);
		}
	}

	int ret = DREBDATASIZE;
	if (!xmlpack.ToBuffer(msg->message.buffer, ret))
	{
		sprintf(msg->message.buffer, "缓冲不足");
		msg->message.head.nLen = strlen(msg->message.buffer);
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "缓冲不足");
		xmlpack.ToFile("connstatus.txt");
	}
	else
	{
		msg->message.head.nLen = ret;
	}
	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}

	return;
}

// 通过监控命令尝试启动全局 g_pDrebTimer，区分已运行、启动失败和启动成功。
// 操作结果以 cDrebAffirm=0 的监控应答及文本载荷返回；它不是业务请求的转发确认。
void CMsgProcThread::Monitor_ReportStart(S_DREB_RSMSG *msg)
{
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = SUCCESS;

	if (g_pDrebTimer.IsStoped())
	{
		if (g_pDrebTimer.StartTimer())
		{
			//已启动DREB监控定时器
			sprintf(msg->message.buffer, "启动DREB监控定时器成功");
			msg->message.head.nLen = strlen(msg->message.buffer);
		}
		else
		{
			msg->message.head.a_Ainfo.a_nRetCode = ERR_START_DREBTIMER;
			sprintf(msg->message.buffer, "启动DREB监控定时器失败");
			msg->message.head.nLen = strlen(msg->message.buffer);
		}
	}
	else
	{
		msg->message.head.a_Ainfo.a_nRetCode = ERR_START_DREBTIMER;
		sprintf(msg->message.buffer, "DREB监控定时器已经运行,无法再启");
		msg->message.head.nLen = strlen(msg->message.buffer);
	}

	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}

	return;
}

// 通过监控命令尝试停止全局 g_pDrebTimer，已停止和停止失败均给出对应错误码。
// 本函数控制共享定时器状态，处理后将原消息改成监控结果应答并发送。
void CMsgProcThread::Monitor_ReportStop(S_DREB_RSMSG *msg)
{
	msg->message.head.cRaflag = 1;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.nLen = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.a_Ainfo.a_cNodePrivateId = m_pRes->g_nDrebPrivateId;
	msg->message.head.a_Ainfo.a_nNodeId = m_pRes->g_nDrebId;
	msg->message.head.a_Ainfo.a_nRetCode = SUCCESS;

	if (g_pDrebTimer.IsStoped())
	{
		msg->message.head.a_Ainfo.a_nRetCode = ERR_STOP_DREBTIMER;
		sprintf(msg->message.buffer, "DREB监控定时器已经停止,无法再停");
		msg->message.head.nLen = strlen(msg->message.buffer);
	}
	else
	{
		if (g_pDrebTimer.StopTimer())
		{
			//已启动DREB监控定时器
			sprintf(msg->message.buffer, "停止DREB监控定时器成功");
			msg->message.head.nLen = strlen(msg->message.buffer);
		}
		else
		{
			msg->message.head.a_Ainfo.a_nRetCode = ERR_STOP_DREBTIMER;
			sprintf(msg->message.buffer, "停止DREB监控定时器失败");
			msg->message.head.nLen = strlen(msg->message.buffer);
		}
	}

	if (m_pSocketMgr->at(msg->msghead.index)->SendMsg(msg) == 100)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "发送应答出错");
	}
	return;
}
// 把一个 DREB 头的关键标识格式化到成员缓冲区，再附带调用者指定的说明写日志。
// head 按值传入，因此打印不会改变原报文字段；filename/fileline 用于保留调用处位置。
void CMsgProcThread::LogDrebHead(int loglevel, DREB_HEAD head, const char *msg, const char *filename, int fileline)
{
	bzero(m_headMsg, sizeof(m_headMsg));
	sprintf(m_headMsg,
	        "%s DREBHEAD信息 cZip=%d cCmd=%s cRaflag=%d cNextFlag=%d cDrebAffirm=%d s_nNodeId=%d \
	   s_cNodePrivateId=%d s_nSvrMainId=%d s_cSvrPrivateId=%d s_nHook=%d s_nSerial=%d \
	   s_nDrebSerial=%d s_nIndex=%d d_nNodeId=%d d_cNodePrivateId=%d d_nSvrMainId=%d \
	   d_cSvrPrivateId=%d d_nServiceNo=%d a_nNodeId=%d a_cNodePrivateId=%d a_nRetCode=%d \
	   n_nNextNo=%d n_nNextOffset=%d b_nSerial=%d b_cIndex=%d nLen=%d",
	        "%s",
	        head.cZip,
	        GetDrebCmdType(head.cCmd).c_str(),
	        head.cRaflag,
	        head.cNextFlag,
	        head.cDrebAffirm,
	        head.s_Sinfo.s_nNodeId,
	        head.s_Sinfo.s_cNodePrivateId,
	        head.s_Sinfo.s_nSvrMainId,
	        head.s_Sinfo.s_cSvrPrivateId,
	        head.s_Sinfo.s_nHook,
	        head.s_Sinfo.s_nSerial,
	        head.s_Sinfo.s_nDrebSerial,
	        head.s_Sinfo.s_nIndex,
	        head.d_Dinfo.d_nNodeId,
	        head.d_Dinfo.d_cNodePrivateId,
	        head.d_Dinfo.d_nSvrMainId,
	        head.d_Dinfo.d_cSvrPrivateId,
	        head.d_Dinfo.d_nServiceNo,
	        head.a_Ainfo.a_nNodeId,
	        head.a_Ainfo.a_cNodePrivateId,
	        head.a_Ainfo.a_nRetCode,
	        head.n_Ninfo.n_nNextNo,
	        head.n_Ninfo.n_nNextOffset,
	        head.b_Cinfo.b_nSerial,
	        head.b_Cinfo.b_cIndex,
	        head.nLen);
	m_log->LogMp(loglevel, filename, fileline, m_headMsg, msg);
}
// 普通广播分发：先按目标节点范围展开远端副本，再判断是否需要本地交付。
// 目标节点号为空表示面向多个总线；节点匹配本机时再检查私有号，决定本机处理还是继续路由。
// 本地未指定服务时，根据 g_nSupportSubscribe 选择“仅订阅该功能的连接”或“所有登记服务”。
// 指定服务主号时定位一个实例或指定私有实例；关闭但仍保留队列的实例走其发送队列。
// 所有接收者使用独立消息副本，原 msg 留到最后用于入口确认或释放。
// 这里只负责普通广播；package/bcnode 的额外配置转发统一由调用方事先调用 TransDestBc 完成。
void CMsgProcThread::TransBroadCast(S_DREB_RSMSG *msg, bool isaffirm)
{
	bool issendaffirm = false; //是否已发送应答
	bool baffrim = false; //是否由本节发送应答
	// 只有请求源总线就是本机且要求确认时，才由本次广播入口发送成功确认，远端不重复确认。
	if (isaffirm && msg->message.head.s_Sinfo.s_nNodeId == m_pRes->g_nDrebId &&
	    (unsigned char)msg->message.head.s_Sinfo.s_cNodePrivateId == m_pRes->g_nDrebPrivateId)
	{
		baffrim = true;
	}
	S_DREB_RSMSG *data = NULL;
	// 第一阶段：未指定公共节点时，先给已知目标总线复制一份并填具体目标身份。
	if (msg->message.head.d_Dinfo.d_nNodeId < 1)
	{
		//发送给所有的通讯平台
		std::vector<S_DREB_ROUTE *> sendtlist;
		if (!m_pMemDb->GetAllRouteBc(sendtlist))
		{
			m_log->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "TransBroadCast 取所有要发广播的DREB节点信息出错");
			m_pMemPool->PoolFree(msg);
			return;
		}
		for (unsigned int i = 0; i < sendtlist.size(); i++)
		{
			data = drebv2::Alloc(m_pMemPool);
			if (data == NULL)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
				m_pMemPool->PoolFree(msg);
				return;
			}
			// 仅复制原有消息部分；扩展 Meta 保留 Alloc 初始化值，发送时按具体目标生成新路径。
			memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);
			data->message.head.d_Dinfo.d_nNodeId = sendtlist[i]->nNodeId;
			data->message.head.d_Dinfo.d_cNodePrivateId = sendtlist[i]->cNodePrivateId;
			if (m_log->isWrite(LOG_DEBUG + 1))
			{
				m_log->LogMp(
				    LOG_DEBUG + 1,
				    __FILE__,
				    __LINE__,
				    "发给总线 [%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
				    data->message.head.d_Dinfo.d_nNodeId,
				    data->message.head.d_Dinfo.d_cNodePrivateId,
				    data->message.head.d_Dinfo.d_nSvrMainId,
				    data->message.head.d_Dinfo.d_cSvrPrivateId,
				    GetDrebCmdType(data->message.head.cCmd).c_str(),
				    data->message.head.cNextFlag,
				    data->message.head.cRaflag,
				    data->message.head.d_Dinfo.d_nServiceNo,
				    data->message.head.s_Sinfo.s_nNodeId,
				    data->message.head.s_Sinfo.s_cNodePrivateId,
				    data->message.head.s_Sinfo.s_nDrebSerial,
				    data->message.head.d_Dinfo.d_nNodeId,
				    data->message.head.d_Dinfo.d_cNodePrivateId,
				    data->message.head.d_Dinfo.d_nSvrMainId,
				    msg->message.head.d_Dinfo.d_cSvrPrivateId,
				    data->message.head.nLen);
			}

			if (m_pSocketMgr->at(sendtlist[i]->nIndex)->SendMsg(data) == 100)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "TransBroadCast 发送失败");
				m_pMemPool->PoolFree(msg);
				return;
			}
		}
	}
	// 第二阶段 A：明确指定了本机公共节点号，再根据节点私有号决定是否本地交付。
	if (msg->message.head.d_Dinfo.d_nNodeId == m_pRes->g_nDrebId) //节点相同
	{
		if (msg->message.head.d_Dinfo.d_cNodePrivateId < 1 ||
		    (unsigned char)msg->message.head.d_Dinfo.d_cNodePrivateId ==
		        m_pRes->g_nDrebPrivateId) //就是本数据总线节点了
		{
			//发给私有节点相同或不指定私有节点
			if (msg->message.head.d_Dinfo.d_nSvrMainId < 1) //没有指定服务
			{
				// 开启订阅后，仅向订阅了 d_nServiceNo 的连接分发；没有订阅者时不会退回全服务广播。
				if (0 != m_pRes->g_nSupportSubscribe)
				{
					std::vector<S_SUBSCRIBE> subcribelist;
					if (m_pMemDb->m_subscribe.GetIndex(msg->message.head.d_Dinfo.d_nServiceNo, subcribelist))
					{
						S_DREB_RSMSG *data = NULL;
						for (unsigned int i = 0; i < subcribelist.size(); i++)
						{
							data = drebv2::Alloc(m_pMemPool);
							if (data == NULL)
							{
								m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
								m_pMemPool->PoolFree(msg);
								return;
							}
							memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);

							if (m_log->isWrite(LOG_DEBUG + 1))
							{
								m_log->LogMp(
								    LOG_DEBUG + 1,
								    __FILE__,
								    __LINE__,
								    "发给服务 [%d %d ] index[%d] 订阅的广播信息 DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
								    subcribelist[i].nSvrMainId,
								    subcribelist[i].cSvrPrivateId,
								    subcribelist[i].nIndex,
								    GetDrebCmdType(data->message.head.cCmd).c_str(),
								    data->message.head.cNextFlag,
								    data->message.head.cRaflag,
								    data->message.head.d_Dinfo.d_nServiceNo,
								    data->message.head.s_Sinfo.s_nNodeId,
								    data->message.head.s_Sinfo.s_cNodePrivateId,
								    data->message.head.s_Sinfo.s_nDrebSerial,
								    data->message.head.d_Dinfo.d_nNodeId,
								    data->message.head.d_Dinfo.d_cNodePrivateId,
								    data->message.head.d_Dinfo.d_nSvrMainId,
								    data->message.head.d_Dinfo.d_cSvrPrivateId,
								    data->message.head.nLen);
							}

							m_pSocketMgr->at(subcribelist[i].nIndex)->SendMsg(data);
						}
						//发给订阅了广播的服务
					}
				}
				else
				{
					//发送给所有的服务
					// 未启用订阅时，枚举登记服务；已关闭但保留待发队列的实例按现有队列逻辑处理。
					std::vector<S_SVR_ROUTE> svrlist;
					if (!m_pMemDb->GetAllSvr(svrlist))
					{
						m_pMemPool->PoolFree(msg);
						m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "TransBroadCast GetAllSvr失败");
						return;
					}
					S_DREB_RSMSG *data = NULL;
					for (unsigned int i = 0; i < svrlist.size(); i++)
					{
						data = drebv2::Alloc(m_pMemPool);
						if (data == NULL)
						{
							m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
							m_pMemPool->PoolFree(msg);
							return;
						}
						memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);
						if (!svrlist[i].bIsClose)
						{
							if (m_log->isWrite(LOG_DEBUG + 1))
							{
								m_log->LogMp(
								    LOG_DEBUG + 1,
								    __FILE__,
								    __LINE__,
								    "发给服务 [%d %d ] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
								    svrlist[i].nSvrMainId,
								    svrlist[i].cSvrPrivateId,
								    GetDrebCmdType(data->message.head.cCmd).c_str(),
								    data->message.head.cNextFlag,
								    data->message.head.cRaflag,
								    data->message.head.d_Dinfo.d_nServiceNo,
								    data->message.head.s_Sinfo.s_nNodeId,
								    data->message.head.s_Sinfo.s_cNodePrivateId,
								    data->message.head.s_Sinfo.s_nDrebSerial,
								    data->message.head.d_Dinfo.d_nNodeId,
								    data->message.head.d_Dinfo.d_cNodePrivateId,
								    data->message.head.d_Dinfo.d_nSvrMainId,
								    data->message.head.d_Dinfo.d_cSvrPrivateId,
								    data->message.head.nLen);
							}

							m_pSocketMgr->at(svrlist[i].nIndex)->SendMsg(data);
						}
						else
						{
							m_log->LogMp(
							    LOG_ERROR,
							    __FILE__,
							    __LINE__,
							    "服务连接已断开，暂缓发送[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 服务[%d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
							    data->message.head.d_Dinfo.d_nNodeId,
							    data->message.head.d_Dinfo.d_cNodePrivateId,
							    data->message.head.d_Dinfo.d_nSvrMainId,
							    data->message.head.d_Dinfo.d_cSvrPrivateId,
							    GetDrebCmdType(data->message.head.cCmd).c_str(),
							    data->message.head.cNextFlag,
							    data->message.head.cRaflag,
							    data->message.head.d_Dinfo.d_nServiceNo,
							    data->message.head.s_Sinfo.s_nNodeId,
							    data->message.head.s_Sinfo.s_cNodePrivateId,
							    msg->message.head.s_Sinfo.s_nDrebSerial,
							    svrlist[i].nSvrMainId,
							    svrlist[i].cSvrPrivateId,
							    data->message.head.d_Dinfo.d_nNodeId,
							    data->message.head.d_Dinfo.d_cNodePrivateId,
							    data->message.head.d_Dinfo.d_nSvrMainId,
							    data->message.head.d_Dinfo.d_cSvrPrivateId,
							    data->message.head.nLen);
							// 此处把副本交给服务实例的待发队列，后续发送由连接/队列模块推进。
							if (svrlist[i].pSendQueue->PutSendMsg(data) != 0)
							{
								m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "入发送队列失败");
								m_pMemPool->PoolFree(msg);
								return;
							}
						}
					}
					//发送给所有服务返回
				}

				// 副本已各自转交，原消息只用于入口确认；无需确认时直接回收原消息。
				if (baffrim && !issendaffirm)
				{
					AnsMsg(msg, SUCCESS, "SUCCESS");
					issendaffirm = true;
				}
				else
				{
					m_pMemPool->PoolFree(msg);
				}
				//发送给所有服务或订阅了此广播的返回
				return;
			}
			S_SVR_ROUTE svr;
			//指定了公共服务号
			// 指定主服务但私有号为空时选择一个实例；不表示向该服务主号下所有实例逐一复制。
			if (msg->message.head.d_Dinfo.d_cSvrPrivateId < 1) //未指定私有服务号
			{
				if (!m_pMemDb->SelectASvr(msg->message.head.d_Dinfo.d_nSvrMainId, svr))
				{
					//无此服务
					m_log->LogMp(
					    LOG_ERROR,
					    __FILE__,
					    __LINE__,
					    "无此服务[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    GetDrebCmdType(msg->message.head.cCmd).c_str(),
					    msg->message.head.cNextFlag,
					    msg->message.head.cRaflag,
					    msg->message.head.d_Dinfo.d_nServiceNo,
					    msg->message.head.s_Sinfo.s_nNodeId,
					    msg->message.head.s_Sinfo.s_cNodePrivateId,
					    msg->message.head.s_Sinfo.s_nDrebSerial,
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    msg->message.head.nLen);
					AnsMsg(msg, ERR_SVRNOTREGISTER, "无此服务");
					return;
				}
			}
			else
			{
				if (!m_pMemDb->SelectSvr(
				        msg->message.head.d_Dinfo.d_nSvrMainId, msg->message.head.d_Dinfo.d_cSvrPrivateId, svr))
				{
					m_log->LogMp(
					    LOG_ERROR,
					    __FILE__,
					    __LINE__,
					    "无此服务[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    GetDrebCmdType(msg->message.head.cCmd).c_str(),
					    msg->message.head.cNextFlag,
					    msg->message.head.cRaflag,
					    msg->message.head.d_Dinfo.d_nServiceNo,
					    msg->message.head.s_Sinfo.s_nNodeId,
					    msg->message.head.s_Sinfo.s_cNodePrivateId,
					    msg->message.head.s_Sinfo.s_nDrebSerial,
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    msg->message.head.nLen);
					AnsMsg(msg, ERR_SVRNOTREGISTER, "无此服务");
					return;
				}
			}

			// 本地单服务分支也使用副本发送，保留原消息用于本机入口确认或清理。
			data = drebv2::Alloc(m_pMemPool);
			if (data == NULL)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
				m_pMemPool->PoolFree(msg);
				return;
			}
			memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);
			//转发至服务
			if (!svr.bIsClose)
			{
				if (m_log->isWrite(LOG_DEBUG + 1))
				{
					m_log->LogMp(
					    LOG_DEBUG + 1,
					    __FILE__,
					    __LINE__,
					    "发给服务 [%d %d ] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
					    svr.nSvrMainId,
					    svr.cSvrPrivateId,
					    GetDrebCmdType(data->message.head.cCmd).c_str(),
					    data->message.head.cNextFlag,
					    data->message.head.cRaflag,
					    msg->message.head.d_Dinfo.d_nServiceNo,
					    data->message.head.s_Sinfo.s_nNodeId,
					    data->message.head.s_Sinfo.s_cNodePrivateId,
					    data->message.head.s_Sinfo.s_nDrebSerial,
					    data->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    data->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    data->message.head.nLen);
				}

				m_pSocketMgr->at(svr.nIndex)->SendMsg(data);
			}
			else
			{
				if (m_log->isWrite(LOG_WARNNING))
				{
					m_log->LogMp(
					    LOG_WARNNING,
					    __FILE__,
					    __LINE__,
					    "服务连接已断开，暂缓发送[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
					    data->message.head.d_Dinfo.d_nNodeId,
					    data->message.head.d_Dinfo.d_cNodePrivateId,
					    data->message.head.d_Dinfo.d_nSvrMainId,
					    data->message.head.d_Dinfo.d_cSvrPrivateId,
					    GetDrebCmdType(data->message.head.cCmd).c_str(),
					    data->message.head.cNextFlag,
					    data->message.head.cRaflag,
					    data->message.head.d_Dinfo.d_nServiceNo,
					    data->message.head.s_Sinfo.s_nNodeId,
					    data->message.head.s_Sinfo.s_cNodePrivateId,
					    data->message.head.s_Sinfo.s_nDrebSerial,
					    data->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    data->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    data->message.head.nLen);
				}

				if (svr.pSendQueue->PutSendMsg(data) != 0)
				{
					m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "入发送队列失败");
				}
			}
			if (baffrim && !issendaffirm)
			{
				AnsMsg(msg, SUCCESS, "SUCCESS");
				issendaffirm = true;
			}
			else
			{
				m_pMemPool->PoolFree(msg);
			}
			//发送给指定了服务返回
			return;
		} // end 	if (msg->message.head.d_Dinfo.d_cNodePrivateId <1 || (unsigned char)msg->message.head.d_Dinfo.d_cNodePrivateId == m_pRes->g_nDrebPrivateId) //就是本数据总线节点了
		else
		{
			//不是本数据节点，公共节点号相同但私有不同，进入下面路由转发
		}
	}
	// 第二阶段 B：公共节点号为空时，远端副本已在第一阶段展开，这里仅判断本机是否也匹配范围。
	else if (msg->message.head.d_Dinfo.d_nNodeId < 1) //没有指定节点
	{
		if (msg->message.head.d_Dinfo.d_cNodePrivateId < 1 ||
		    (unsigned char)msg->message.head.d_Dinfo.d_cNodePrivateId ==
		        m_pRes->g_nDrebPrivateId) //就是本数据总线节点了
		{
			//发给私有节点相同或不指定私有节点
			if (msg->message.head.d_Dinfo.d_nSvrMainId < 1) //没有指定服务
			{
				// 全局广播的本地分发规则与明确本机目标一致：订阅优先，未启用订阅才枚举全服务。
				if (0 != m_pRes->g_nSupportSubscribe)
				{
					std::vector<S_SUBSCRIBE> subcribelist;
					if (m_pMemDb->m_subscribe.GetIndex(msg->message.head.d_Dinfo.d_nServiceNo, subcribelist))
					{
						S_DREB_RSMSG *data = NULL;
						for (unsigned int i = 0; i < subcribelist.size(); i++)
						{
							data = drebv2::Alloc(m_pMemPool);
							if (data == NULL)
							{
								m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
								m_pMemPool->PoolFree(msg);
								return;
							}
							memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);

							if (m_log->isWrite(LOG_DEBUG + 1))
							{
								m_log->LogMp(
								    LOG_DEBUG + 1,
								    __FILE__,
								    __LINE__,
								    "发给服务 [%d %d ]订阅的广播信息 DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
								    subcribelist[i].nSvrMainId,
								    subcribelist[i].cSvrPrivateId,
								    GetDrebCmdType(data->message.head.cCmd).c_str(),
								    data->message.head.cNextFlag,
								    data->message.head.cRaflag,
								    data->message.head.d_Dinfo.d_nServiceNo,
								    data->message.head.s_Sinfo.s_nNodeId,
								    data->message.head.s_Sinfo.s_cNodePrivateId,
								    data->message.head.s_Sinfo.s_nDrebSerial,
								    data->message.head.d_Dinfo.d_nNodeId,
								    data->message.head.d_Dinfo.d_cNodePrivateId,
								    data->message.head.d_Dinfo.d_nSvrMainId,
								    data->message.head.d_Dinfo.d_cSvrPrivateId,
								    data->message.head.nLen);
							}

							m_pSocketMgr->at(subcribelist[i].nIndex)->SendMsg(data);
						}
						//发给订阅了广播的服务
					}
				}
				else
				{
					//发送给所有的服务
					std::vector<S_SVR_ROUTE> svrlist;
					if (!m_pMemDb->GetAllSvr(svrlist))
					{
						m_pMemPool->PoolFree(msg);
						m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "TransBroadCast GetAllSvr失败");
						return;
					}
					S_DREB_RSMSG *data = NULL;
					for (unsigned int i = 0; i < svrlist.size(); i++)
					{
						data = drebv2::Alloc(m_pMemPool);
						if (data == NULL)
						{
							m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
							m_pMemPool->PoolFree(msg);
							return;
						}
						memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);
						if (!svrlist[i].bIsClose)
						{
							if (m_log->isWrite(LOG_DEBUG + 1))
							{
								m_log->LogMp(
								    LOG_DEBUG + 1,
								    __FILE__,
								    __LINE__,
								    "发给服务 [%d %d ] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
								    svrlist[i].nSvrMainId,
								    svrlist[i].cSvrPrivateId,
								    GetDrebCmdType(data->message.head.cCmd).c_str(),
								    data->message.head.cNextFlag,
								    data->message.head.cRaflag,
								    data->message.head.d_Dinfo.d_nServiceNo,
								    data->message.head.s_Sinfo.s_nNodeId,
								    data->message.head.s_Sinfo.s_cNodePrivateId,
								    data->message.head.s_Sinfo.s_nDrebSerial,
								    data->message.head.d_Dinfo.d_nNodeId,
								    data->message.head.d_Dinfo.d_cNodePrivateId,
								    data->message.head.d_Dinfo.d_nSvrMainId,
								    data->message.head.d_Dinfo.d_cSvrPrivateId,
								    data->message.head.nLen);
							}

							m_pSocketMgr->at(svrlist[i].nIndex)->SendMsg(data);
						}
						else
						{
							m_log->LogMp(
							    LOG_ERROR,
							    __FILE__,
							    __LINE__,
							    "服务连接已断开，暂缓发送[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 服务[%d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
							    data->message.head.d_Dinfo.d_nNodeId,
							    msg->message.head.d_Dinfo.d_cNodePrivateId,
							    data->message.head.d_Dinfo.d_nSvrMainId,
							    data->message.head.d_Dinfo.d_cSvrPrivateId,
							    GetDrebCmdType(data->message.head.cCmd).c_str(),
							    data->message.head.cNextFlag,
							    data->message.head.cRaflag,
							    data->message.head.d_Dinfo.d_nServiceNo,
							    data->message.head.s_Sinfo.s_nNodeId,
							    data->message.head.s_Sinfo.s_cNodePrivateId,
							    data->message.head.s_Sinfo.s_nDrebSerial,
							    svrlist[i].nSvrMainId,
							    svrlist[i].cSvrPrivateId,
							    data->message.head.d_Dinfo.d_nNodeId,
							    data->message.head.d_Dinfo.d_cNodePrivateId,
							    data->message.head.d_Dinfo.d_nSvrMainId,
							    data->message.head.d_Dinfo.d_cSvrPrivateId,
							    data->message.head.nLen);
							if (svrlist[i].pSendQueue->PutSendMsg(data) != 0)
							{
								m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "入发送队列失败");
								m_pMemPool->PoolFree(msg);
								return;
							}
						}
					}
					//发送给所有服务返回
				}
				if (baffrim && !issendaffirm)
				{
					AnsMsg(msg, SUCCESS, "SUCCESS");
					issendaffirm = true;
				}
				else
				{
					m_pMemPool->PoolFree(msg);
				}
				//发送给所有服务或订阅了此广播的返回
				return;
			}
			S_SVR_ROUTE svr;
			//指定了公共服务号
			// 全局范围中若仍指定服务主号，本节点只定位该服务的一个或指定实例。
			if (msg->message.head.d_Dinfo.d_cSvrPrivateId < 1) //未指定私有服务号
			{
				if (!m_pMemDb->SelectASvr(msg->message.head.d_Dinfo.d_nSvrMainId, svr))
				{
					//无此服务
					m_log->LogMp(
					    LOG_ERROR,
					    __FILE__,
					    __LINE__,
					    "无此服务[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    GetDrebCmdType(msg->message.head.cCmd).c_str(),
					    msg->message.head.cNextFlag,
					    msg->message.head.cRaflag,
					    msg->message.head.d_Dinfo.d_nServiceNo,
					    msg->message.head.s_Sinfo.s_nNodeId,
					    msg->message.head.s_Sinfo.s_cNodePrivateId,
					    msg->message.head.s_Sinfo.s_nDrebSerial,
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    msg->message.head.nLen);
					m_pMemPool->PoolFree(msg);
					return;
				}
			}
			else
			{
				if (!m_pMemDb->SelectSvr(
				        msg->message.head.d_Dinfo.d_nSvrMainId, msg->message.head.d_Dinfo.d_cSvrPrivateId, svr))
				{
					m_log->LogMp(
					    LOG_ERROR,
					    __FILE__,
					    __LINE__,
					    "无此服务[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    GetDrebCmdType(msg->message.head.cCmd).c_str(),
					    msg->message.head.cNextFlag,
					    msg->message.head.cRaflag,
					    msg->message.head.d_Dinfo.d_nServiceNo,
					    msg->message.head.s_Sinfo.s_nNodeId,
					    msg->message.head.s_Sinfo.s_cNodePrivateId,
					    msg->message.head.s_Sinfo.s_nDrebSerial,
					    msg->message.head.d_Dinfo.d_nNodeId,
					    msg->message.head.d_Dinfo.d_cNodePrivateId,
					    msg->message.head.d_Dinfo.d_nSvrMainId,
					    msg->message.head.d_Dinfo.d_cSvrPrivateId,
					    msg->message.head.nLen);
					m_pMemPool->PoolFree(msg);
					return;
				}
			}

			data = drebv2::Alloc(m_pMemPool);
			if (data == NULL)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
				m_pMemPool->PoolFree(msg);
				return;
			}
			memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);
			//转发至服务
			if (!svr.bIsClose)
			{
				if (m_log->isWrite(LOG_DEBUG + 1))
				{
					m_log->LogMp(
					    LOG_DEBUG + 1,
					    __FILE__,
					    __LINE__,
					    "发给服务 [%d %d ] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
					    svr.nSvrMainId,
					    svr.cSvrPrivateId,
					    GetDrebCmdType(data->message.head.cCmd).c_str(),
					    data->message.head.cNextFlag,
					    data->message.head.cRaflag,
					    data->message.head.d_Dinfo.d_nServiceNo,
					    data->message.head.s_Sinfo.s_nNodeId,
					    data->message.head.s_Sinfo.s_cNodePrivateId,
					    data->message.head.s_Sinfo.s_nDrebSerial,
					    data->message.head.d_Dinfo.d_nNodeId,
					    data->message.head.d_Dinfo.d_cNodePrivateId,
					    data->message.head.d_Dinfo.d_nSvrMainId,
					    data->message.head.d_Dinfo.d_cSvrPrivateId,
					    data->message.head.nLen);
				}

				m_pSocketMgr->at(svr.nIndex)->SendMsg(data);
			}
			else
			{
				if (m_log->isWrite(LOG_WARNNING))
				{
					m_log->LogMp(
					    LOG_WARNNING,
					    __FILE__,
					    __LINE__,
					    "服务连接已断开，暂缓发送[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
					    data->message.head.d_Dinfo.d_nNodeId,
					    data->message.head.d_Dinfo.d_cNodePrivateId,
					    data->message.head.d_Dinfo.d_nSvrMainId,
					    data->message.head.d_Dinfo.d_cSvrPrivateId,
					    GetDrebCmdType(data->message.head.cCmd).c_str(),
					    data->message.head.cNextFlag,
					    data->message.head.cRaflag,
					    data->message.head.d_Dinfo.d_nServiceNo,
					    data->message.head.s_Sinfo.s_nNodeId,
					    data->message.head.s_Sinfo.s_cNodePrivateId,
					    data->message.head.s_Sinfo.s_nDrebSerial,
					    data->message.head.d_Dinfo.d_nNodeId,
					    data->message.head.d_Dinfo.d_cNodePrivateId,
					    data->message.head.d_Dinfo.d_nSvrMainId,
					    data->message.head.d_Dinfo.d_cSvrPrivateId,
					    data->message.head.nLen);
				}

				if (svr.pSendQueue->PutSendMsg(data) != 0)
				{
					m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "入发送队列失败");
				}
			}
			if (baffrim && !issendaffirm)
			{
				AnsMsg(msg, SUCCESS, "SUCCESS");
				issendaffirm = true;
			}
			else
			{
				m_pMemPool->PoolFree(msg);
			}
			return;
		} // end if (msg->message.head.d_Dinfo.d_cNodePrivateId <1 || (unsigned char)msg->message.head.d_Dinfo.d_cNodePrivateId == m_pRes->g_nDrebPrivateId) //就是本数据总线节点了
		//指定了私有节点，因为前面已转发给各dreb节点，所有这里直接返回
		m_log->LogMp(LOG_PROMPT,
		             __FILE__,
		             __LINE__,
		             "公共节点不相同且未指定公共节点，但指定了私有节点，不为本节点处理，本节点处理结束");
		m_pMemPool->PoolFree(msg);
		return;
	}
	//通过路由转发
	// 第三阶段：明确的目标不由本实例处理时，按目标总线查找一条转发路由。
	S_DREB_ROUTE dreb;
	if (msg->message.head.d_Dinfo.d_cNodePrivateId < 1)
	{
		if (!m_pMemDb->SelectRoute(msg->message.head.d_Dinfo.d_nNodeId, dreb))
		{
			m_log->LogMp(
			    LOG_ERROR,
			    __FILE__,
			    __LINE__,
			    "路由不存在，可能是数据总线节点未注册[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    GetDrebCmdType(msg->message.head.cCmd).c_str(),
			    msg->message.head.cNextFlag,
			    msg->message.head.cRaflag,
			    msg->message.head.d_Dinfo.d_nServiceNo,
			    msg->message.head.s_Sinfo.s_nNodeId,
			    msg->message.head.s_Sinfo.s_cNodePrivateId,
			    msg->message.head.s_Sinfo.s_nDrebSerial,
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    msg->message.head.nLen);
			AnsMsg(msg, ERR_DREBROUTE, "路由不存在，可能是数据总线节点未注册");
			return;
		}
	}
	else
	{
		if (!m_pMemDb->SelectRoute(
		        msg->message.head.d_Dinfo.d_nNodeId, msg->message.head.d_Dinfo.d_cNodePrivateId, dreb))
		{
			m_log->LogMp(
			    LOG_ERROR,
			    __FILE__,
			    __LINE__,
			    "路由不存在，可能是数据总线节点未注册[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    GetDrebCmdType(msg->message.head.cCmd).c_str(),
			    msg->message.head.cNextFlag,
			    msg->message.head.cRaflag,
			    msg->message.head.d_Dinfo.d_nServiceNo,
			    msg->message.head.s_Sinfo.s_nNodeId,
			    msg->message.head.s_Sinfo.s_cNodePrivateId,
			    msg->message.head.s_Sinfo.s_nDrebSerial,
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    msg->message.head.nLen);

			AnsMsg(msg, ERR_DREBROUTE, "路由不存在，可能是数据总线节点未注册");
			return;
		}
	}
	// 实际向远端转发需要非本地连接索引；index<1 不能作为远端 socket 使用。
	if (dreb.nIndex < 1)
	{
		m_log->LogMp(
		    LOG_ERROR,
		    __FILE__,
		    __LINE__,
		    "怎么会出现路由指向本身呢[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
		    msg->message.head.d_Dinfo.d_nNodeId,
		    msg->message.head.d_Dinfo.d_cNodePrivateId,
		    msg->message.head.d_Dinfo.d_nSvrMainId,
		    msg->message.head.d_Dinfo.d_cSvrPrivateId,
		    GetDrebCmdType(msg->message.head.cCmd).c_str(),
		    msg->message.head.cNextFlag,
		    msg->message.head.cRaflag,
		    msg->message.head.d_Dinfo.d_nServiceNo,
		    msg->message.head.s_Sinfo.s_nNodeId,
		    msg->message.head.s_Sinfo.s_cNodePrivateId,
		    msg->message.head.s_Sinfo.s_nDrebSerial,
		    msg->message.head.d_Dinfo.d_nNodeId,
		    msg->message.head.d_Dinfo.d_cNodePrivateId,
		    msg->message.head.d_Dinfo.d_nSvrMainId,
		    msg->message.head.d_Dinfo.d_cSvrPrivateId,
		    msg->message.head.nLen);
		m_pMemPool->PoolFree(msg);
		return;
	}
	//songfree modi 20160607
	// 	if (baffrim && !issendaffirm)
	// 	{
	// 仍然发送独立副本，保留原消息到发送路径选择结束后统一确认或释放。
	data = drebv2::Alloc(m_pMemPool);
	if (data == NULL)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
		m_pMemPool->PoolFree(msg);
		return;
	}
	memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);
	//	}
	//songfree modi 20160607  end
	if (!dreb.bIsClose)
	{
		if (m_log->isWrite(LOG_DEBUG + 1))
		{
			m_log->LogMp(
			    LOG_DEBUG + 1,
			    __FILE__,
			    __LINE__,
			    "发给总线 [%d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
			    dreb.nNodeId,
			    dreb.cNodePrivateId,
			    GetDrebCmdType(data->message.head.cCmd).c_str(),
			    data->message.head.cNextFlag,
			    data->message.head.cRaflag,
			    data->message.head.d_Dinfo.d_nServiceNo,
			    msg->message.head.s_Sinfo.s_nNodeId,
			    data->message.head.s_Sinfo.s_cNodePrivateId,
			    data->message.head.s_Sinfo.s_nDrebSerial,
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    data->message.head.nLen);
		}

		m_pSocketMgr->at(dreb.nIndex)->SendMsg(data);
	}
	else
	{
		if (m_log->isWrite(LOG_WARNNING))
		{
			m_log->LogMp(
			    LOG_WARNNING,
			    __FILE__,
			    __LINE__,
			    "路由连接已断开，暂缓发送[%d %d %d %d] DREB命令[%s] 后续[%d] RA标志[%d] 交易码[%d]  标识[%d %d %d] 目标[%d %d %d %d] 业务数据长度[%d]",
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    GetDrebCmdType(msg->message.head.cCmd).c_str(),
			    msg->message.head.cNextFlag,
			    msg->message.head.cRaflag,
			    msg->message.head.d_Dinfo.d_nServiceNo,
			    msg->message.head.s_Sinfo.s_nNodeId,
			    msg->message.head.s_Sinfo.s_cNodePrivateId,
			    msg->message.head.s_Sinfo.s_nDrebSerial,
			    msg->message.head.d_Dinfo.d_nNodeId,
			    msg->message.head.d_Dinfo.d_cNodePrivateId,
			    msg->message.head.d_Dinfo.d_nSvrMainId,
			    msg->message.head.d_Dinfo.d_cSvrPrivateId,
			    msg->message.head.nLen);
		}

		// 关闭连接的保留路由走其队列，这是现有延后发送机制，不等于当前已成功送达远端。
		if (dreb.pSendQueue->PutSendMsg(data) != 0)
		{
			m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "入发送队列失败");
		}
	}
	if (baffrim && !issendaffirm)
	{
		AnsMsg(msg, SUCCESS, "SUCCESS");
		issendaffirm = true;
	}
	else
	{
		m_pMemPool->PoolFree(msg);
	}
	return;
}

// 业务请求转发的统一包装，当前直接委托 RouteMsgRequest，不再自行解释目标字段。
// msg 的所有权随调用下移，返回后不得再由包装函数释放。
void CMsgProcThread::TransMsgRequest(S_DREB_RSMSG *msg, bool isaffirm)
{
	RouteMsgRequest(msg, isaffirm);
	return;
}

// 处理本机定时生成的 MSG_MONITOR，把节点、连接、服务和可选主机采样组织为 XML。
// 随后将内部事件改成发往配置监控目标的 DPPUSH 请求，复用普通选路发送。
// 内部监控推送不要求业务应答；组包超出载荷容量时直接释放该次事件。
void CMsgProcThread::OnMsgMonitor(S_DREB_RSMSG *msg)
{
	int i;
	CBF_Xml pXml;
	pXml.SetNodeValueByPath("Monitor/公共节点", false, m_pRes->g_nDrebId);
	pXml.SetNodeValueByPath("Monitor/私有节点", false, m_pRes->g_nDrebPrivateId);
	pXml.SetNodeValueByPath("Monitor/节点类型", false, 0); //dreb
	pXml.SetNodeValueByPath("Monitor/报告类型", false, 0); //正常
	pXml.SetNodeValueByPath("Monitor/启动时间", false, m_pRes->g_pDrebStatInfo.m_sStartDate, false);

	int total = 0;
	int used = 0;
	m_pMemPool->PoolInfo(total, used);
	pXml.SetNodeAttribute("Monitor/内存缓冲池", false, "总分配", false, total);
	pXml.SetNodeAttribute("Monitor/内存缓冲池", false, "未使用", false, used);
	pXml.SetNodeAttribute(
	    "Monitor/内存缓冲池", false, "每块大小", false, (int)(DREBBUFSIZE + sizeof(DREBQUEUEMSG_HEAD) + 1));

	// 只有配置要求报告主机资源时才把采样附入本轮主动监控推送。
	if (m_pRes->g_nMonitorHost == 1)
	{
		S_MONITOR_HOST hostinfo;
		V_MonitorDiskInfo diskinfo;
		g_pDrebTimer.GetHostInfo(hostinfo, diskinfo);
		pXml.SetNodeValueByPath("Monitor/主机资源/CPU", false, (int)hostinfo.nCpuRate);
		pXml.SetNodeAttribute("Monitor/主机资源/内存", false, "total", false, (int)hostinfo.nTotalMemory);
		pXml.SetNodeAttribute("Monitor/主机资源/内存", false, "used", false, (int)hostinfo.nUsedMemory);
		for (i = 0; i < diskinfo.size(); i++)
		{
			CXmlNode *disknode = pXml.AddNodeByPath("Monitor/主机资源/磁盘", false, "磁盘", false, "");
			if (disknode != NULL)
			{
				disknode->SetAttribute("drive", false, diskinfo[i].sDiskName, true);
				disknode->SetAttribute("total", false, (int)diskinfo[i].nTotalSpace);
				disknode->SetAttribute("used", false, (int)diskinfo[i].nUsedSpace);
			}
		}
	}
	//连接信息
	// 配置的主动总线连接、被动连入总线和本机服务分开列出，便于区分连接角色。
	for (i = 0; i < m_pRes->g_pCenterList.size(); i++)
	{
		CXmlNode *connnode =
		    pXml.AddNodeByPath("Monitor/连接信息", false, m_pRes->g_pCenterList[i].sname.c_str(), false, "");
		if (connnode == NULL)
		{
			m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "AddNodeByPath 出错");
			continue;
		}
		connnode->SetAttribute("ip", false, m_pRes->g_pCenterList[i].sIp);
		connnode->SetAttribute("port", false, (int)m_pRes->g_pCenterList[i].nPort);
		connnode->SetAttribute("index", false, i + 1);
		connnode->SetAttribute("公共节点", false, m_pSocketMgr->at(i + 1)->m_s_center.nNodeId);
		connnode->SetAttribute("私有节点", false, m_pSocketMgr->at(i + 1)->m_s_center.cNodePrivateId);
		if (m_pSocketMgr->at(i + 1)->m_sock == INVALID_SOCKET)
		{
			connnode->SetAttribute("status", false, "未连接");
		}
		else if (m_pSocketMgr->at(i + 1)->m_bChecked)
		{
			connnode->SetAttribute("status", false, "正常");
		}
		else
		{
			connnode->SetAttribute("status", false, "正在连接");
		}
	}
	//DREB信息
	// 	<DREB信息>
	//     <DREBLIST name="直接连接的dreb列表">
	// 		  <DREB index="1" id="" pid=""  />
	// 		  <DREB index="1" id="" pid=""  />
	// 		  <DREB index="1" id="" pid=""  />
	// 		  <DREB index="1" id="" pid=""  />
	//     </DREBLIST>
	//     <SVRLIST name="注册的服务列表">
	// 		  <SVR index="1" id="" pid="" status="" />
	// 		  <SVR index="1" id="" pid="" status="" />
	//     </SVRLIST>
	//  </DREB信息>
	//dreb连接列表
	pXml.AddNodeByPath("Monitor/DREB信息", false, "DREBLIST", false, "");
	for (i = 1; i < m_pRes->g_nMaxConnCount; i++)
	{
		if (m_pSocketMgr->at(i)->m_nType == SOCK_DREB)
		{
			CXmlNode *ddnode = pXml.AddNodeByPath("Monitor/DREB信息/DREBLIST", false, "SOCK_DREB", false, "");
			if (ddnode == NULL)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "AddNodeByPath 出错");
				continue;
			}
			ddnode->SetAttribute("index", false, i);
			ddnode->SetAttribute("id", false, (int)m_pSocketMgr->at(i)->m_s_conn.nNodeId);
			ddnode->SetAttribute("pid", false, (int)m_pSocketMgr->at(i)->m_s_conn.cNodePrivateId);
		}
	}
	//dreb服务列表
	pXml.AddNodeByPath("Monitor/DREB信息", false, "SVRLIST", false, "");
	std::vector<S_SVR_ROUTE> svrlist;
	m_pMemDb->GetAllSvr(svrlist);
	for (i = 0; i < svrlist.size(); i++)
	{
		CXmlNode *svrnode = pXml.AddNodeByPath("Monitor/DREB信息/SVRLIST", false, "SVR", false, "");
		if (svrnode == NULL)
		{
			m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "AddNodeByPath 出错");
			continue;
		}
		svrnode->SetAttribute("index", false, (int)svrlist[i].nIndex);
		svrnode->SetAttribute("id", false, (int)svrlist[i].nSvrMainId);
		svrnode->SetAttribute("pid", false, (int)svrlist[i].cSvrPrivateId);
		if (svrlist[i].bIsClose)
		{
			svrnode->SetAttribute("status", false, "断开", false);
		}
		else
		{
			svrnode->SetAttribute("status", false, "正常", false);
		}
	}
	int len = DREBDATASIZE;
	if (!pXml.ToBuffer(msg->message.buffer, len))
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "ToBuffer出错");
		m_pMemPool->PoolFree(msg);
		return;
	}
	msg->message.head.nLen = len;

	m_log->LogBin(LOG_DEBUG + 1, __FILE__, __LINE__, "监控通知", msg->message.buffer, msg->message.head.nLen);

	m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, "监控通知 内存分配[%d] 未使用[%d]", total, used);
	// 把内部通知事件转换为无应答 DPPUSH；目标来自监控配置，后续复用普通请求选路。
	msg->message.head.cRaflag = 0;
	msg->message.head.cDrebAffirm = 0;
	msg->message.head.cZip = 0;
	msg->message.head.cNextFlag = 0;

	msg->message.head.cCmd = CMD_DPPUSH;
	msg->message.head.d_Dinfo.d_nNodeId = m_pRes->g_nMonitorDrebId;
	msg->message.head.d_Dinfo.d_cNodePrivateId = m_pRes->g_nMonitorDrebPrivateId;
	msg->message.head.d_Dinfo.d_nSvrMainId = m_pRes->g_nMonitorSvrId;
	msg->message.head.d_Dinfo.d_cSvrPrivateId = m_pRes->g_nMonitorSvrPrivateId;
	msg->message.head.d_Dinfo.d_nServiceNo = m_pRes->g_nMonitorTxCode;
	TransMsgRequest(msg, false);
}

// 处理广播撤销服务功能的管理命令；未指定总线时先向已知目标复制发送。
// 本机被包含时按指定服务实例撤销其全部功能，并清除该服务连接未完成的注册快照。
// 若服务连接仍有效，补回功能号 0 的占位行；这里实际撤销的是实例功能集合，并非只删除一个功能。
void CMsgProcThread::OnCmdUnReqTx(S_DREB_RSMSG *msg)
{

	bool baffrim = false; //是否由本节发送应答

	S_DREB_RSMSG *data = NULL;
	// 管理广播的远端范围展开采用副本；原消息随后用于本机撤销处理并最终释放。
	if (msg->message.head.d_Dinfo.d_nNodeId < 1)
	{
		//发送给所有的通讯平台
		std::vector<S_DREB_ROUTE *> sendtlist;
		if (!m_pMemDb->GetAllRouteBc(sendtlist))
		{
			m_log->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "OnCmdUnReqTx 取所有要发广播的DREB节点信息出错");
			m_pMemPool->PoolFree(msg);
			return;
		}
		for (unsigned int i = 0; i < sendtlist.size(); i++)
		{
			data = drebv2::Alloc(m_pMemPool);
			if (data == NULL)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "内存不足，分配数据总线节点数据空间出错");
				m_pMemPool->PoolFree(msg);
				return;
			}
			memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);
			data->message.head.d_Dinfo.d_nNodeId = sendtlist[i]->nNodeId;
			data->message.head.d_Dinfo.d_cNodePrivateId = sendtlist[i]->cNodePrivateId;
			if (m_pSocketMgr->at(sendtlist[i]->nIndex)->SendMsg(data) == 100)
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "OnCmdUnReqTx 发送失败");
				m_pMemPool->PoolFree(msg);
				return;
			}
		}
	}
	if (msg->message.head.d_Dinfo.d_nNodeId == m_pRes->g_nDrebId || msg->message.head.d_Dinfo.d_nNodeId < 1) //节点相同
	{
		S_SERVICE_ROUTE data;
		//取消服务的交易注册
		data.nNodeId = m_pRes->g_nDrebId;
		data.nSvrMainId = msg->message.head.d_Dinfo.d_nSvrMainId;
		data.nFuncNo = msg->message.head.d_Dinfo.d_nServiceNo;
		data.cSvrPrivateId = msg->message.head.d_Dinfo.d_cSvrPrivateId;
		data.cNodePrivateId = m_pRes->g_nDrebPrivateId;
		data.nStep = 0;
		data.nIndex = 0;
		S_SVR_ROUTE svr;
		if (!m_pMemDb->SelectSvr(data.nSvrMainId, data.cSvrPrivateId, svr))
		{
			m_log->LogMp(LOG_ERROR,
			             __FILE__,
			             __LINE__,
			             "取消功能注册时的服务[%d %d]在服务表中不存在",
			             data.nSvrMainId,
			             data.cSvrPrivateId);
			m_pMemPool->PoolFree(msg);
			return;
		}
		m_log->LogMp(LOG_PROMPT, __FILE__, __LINE__, "取消服务[%d %d] 的交易注册", data.nSvrMainId, data.cSvrPrivateId);
		//取消注册
		// 当前实现按整个服务实例注销功能，即使头中包含功能号，也不是只删除那个功能。
		m_pMemDb->UnRegisterService(data.nNodeId, data.cNodePrivateId, data.nSvrMainId, data.cSvrPrivateId);
		m_registrationSnapshots.erase(svr.nIndex);
		m_pRes->g_bServiceRouteDirty = true;

		if (!svr.bIsClose)
		{
			//20130304 songfree add 服务连接时，将服务加入到交易路由表，供按服务路由，交易码默认为0
			S_SERVICE_ROUTE rt;
			bzero(&rt, sizeof(S_SERVICE_ROUTE));
			rt.cNodePrivateId = m_pRes->g_nDrebPrivateId;
			rt.cSvrPrivateId = data.cSvrPrivateId;
			rt.nFuncNo = 0;
			rt.nIndex = svr.nIndex;
			rt.nNodeId = m_pRes->g_nDrebId;
			rt.nStep = 0;
			rt.nSvrMainId = data.nSvrMainId;
			rt.nUpdateTime = time(NULL);
			m_pMemDb->AddServiceRoute(rt);
			//ADD END
		}
	}
	m_pMemPool->PoolFree(msg);
	return;
}

// 按目标信息优先级选择路由入口：明确总线号优先，其次服务主号，最后仅按功能号解析。
// 这些分支都会最终接管/释放请求；此处只决定入口，不表示目标已经可达。
void CMsgProcThread::RouteMsgRequest(S_DREB_RSMSG *msg, bool isaffirm)
{
	// 显式总线目标优先级最高，不能因功能号在其他地方也可用而绕过指定目标。
	if (msg->message.head.d_Dinfo.d_nNodeId > 0)
	{
		RouteMsgRequestByDreb(msg, isaffirm);
		return;
	}
	else if (msg->message.head.d_Dinfo.d_nSvrMainId > 0)
	{
		RouteMsgRequestBySvr(msg, isaffirm);
		return;
	}
	else
	{
		RouteMsgRequestByFunc(msg, isaffirm);
		return;
	}
}

// 目标总线已明确时，本地目标只查本机服务；远端目标则由 SelectForwardRoute 决定下一跳。
// 来自总线的报文排除原来路连接，选路后累加请求跳数，达到上限则返回路由错误。
// 选中的具体节点私有号写回目标，防止后续中继在同一公共节点组中重新选择另一个实例。
// 最终调用 ForwardRequest；V2 中继若已有源路由，通常在 OnMsgRead 前置分支就被处理。
void CMsgProcThread::RouteMsgRequestByDreb(S_DREB_RSMSG *msg, bool isaffirm)
{
	const DREB_D_NODEINFO &target = msg->message.head.d_Dinfo;
	// 目的节点已是本机时只允许选本地服务，避免把远端功能又当作本地目标转发出去。
	if (target.d_nNodeId == m_pRes->g_nDrebId &&
	    (!target.d_cNodePrivateId || (unsigned char)target.d_cNodePrivateId == m_pRes->g_nDrebPrivateId))
	{
		S_SERVICE_ROUTE service = {};
		bool found;
		if (target.d_nSvrMainId)
		{
			if (target.d_cSvrPrivateId)
				found = m_pMemDb->SelectLocalBySvr(target.d_nSvrMainId, target.d_cSvrPrivateId, service);
			else if (target.d_nServiceNo)
				found = m_pMemDb->SelectRouteByDrebFuncSvr(
				            target.d_nNodeId, target.d_nServiceNo, target.d_nSvrMainId, service) &&
				        service.nStep == 0 && (unsigned char)service.cNodePrivateId == m_pRes->g_nDrebPrivateId;
			else
				found = m_pMemDb->SelectLocalBySvr(target.d_nSvrMainId, service);
		}
		else
			found = m_pMemDb->SelectLocalByFunc(target.d_nServiceNo, service);
		if (!found)
		{
			AnsMsg(msg, ERR_SVRNOTREGISTER, "Local service/function is not registered");
			return;
		}
		ForwardRequest(msg, service.nIndex, isaffirm);
		return;
	}
	// 旧逐跳路由排除刚进入的总线连接以避免立即返回，但它不等于完整源路由的无重复节点校验。
	int excludedIndex = -1;
	if (msg->msghead.sockettype == SOCK_DREB || msg->msghead.sockettype == SOCK_TODREB)
		excludedIndex = msg->msghead.index;
	S_DREB_ROUTE route = {};
	if (!m_pMemDb->SelectForwardRoute(target.d_nNodeId, target.d_cNodePrivateId, excludedIndex, route))
	{
		AnsMsg(msg, ERR_DREBROUTE, "No usable route to target node");
		return;
	}
	// 请求阶段借用 a_Ainfo.a_nNodeId 计跳，生成应答时该字段才改填应答总线身份。
	if (++msg->message.head.a_Ainfo.a_nNodeId >= m_pRes->g_nMaxRouteStep)
	{
		AnsMsg(msg, ERR_DREBROUTE, "Request hop limit exceeded");
		return;
	}
	msg->message.head.d_Dinfo.d_cNodePrivateId = route.cNodePrivateId;
	ForwardRequest(msg, route.nIndex, isaffirm);
}

// 入口只选择一次服务实例并写入目标；后续中继不重新按功能号选服务，避免目标在环网中反复变化。
// 根据服务主号/私有号及功能约束，先通过 ResolveService 固定具体服务实例与所属总线。
// 把解析出的总线和服务身份写回 d_Dinfo，使后续中继按明确目标转发，不反复解析逻辑服务。
// 本地行直接发服务连接；V2 投影行需再解析源节点路径；旧远端行按入口或中继采用相应转发路径。
void CMsgProcThread::RouteMsgRequestBySvr(S_DREB_RSMSG *msg, bool isaffirm)
{
	S_SERVICE_ROUTE route;
	// 一次解析固定服务实例；ResolveService 内部采用服务表的可用候选与轮询规则。
	if (!m_pMemDb->ResolveService(msg->message.head.d_Dinfo.d_nServiceNo,
	                              msg->message.head.d_Dinfo.d_nSvrMainId,
	                              msg->message.head.d_Dinfo.d_cSvrPrivateId,
	                              route))
	{
		AnsMsg(msg, ERR_SVRNOTREGISTER, "Service/function is not registered");
		return;
	}
	// Resolve a logical target once; transit nodes only select a node route.
	// 从这里开始逻辑目的地具体化，中继只处理去该总线的路径，不再次选择不同的服务实例。
	msg->message.head.d_Dinfo.d_nNodeId = route.nNodeId;
	msg->message.head.d_Dinfo.d_cNodePrivateId = route.cNodePrivateId;
	msg->message.head.d_Dinfo.d_nSvrMainId = route.nSvrMainId;
	msg->message.head.d_Dinfo.d_cSvrPrivateId = route.cSvrPrivateId;
	if (route.nStep == 0)
	{
		ForwardRequest(msg, route.nIndex, isaffirm);
	}
	// 高位 nIndex 表示“此服务属于某个远端源节点”，必须再找真实 socket，不能直接 SocketMgr::at。
	else if (m_pRes->g_nCascadeMode && (route.nIndex & 0x80000000u))
	{
		RouteMsgRequestByDreb(msg, isaffirm);
	}
	else if (msg->msghead.sockettype != SOCK_DREB && msg->msghead.sockettype != SOCK_TODREB)
	{
		if (++msg->message.head.a_Ainfo.a_nNodeId >= m_pRes->g_nMaxRouteStep)
		{
			AnsMsg(msg, ERR_DREBROUTE, "Request hop limit exceeded");
			return;
		}
		ForwardRequest(msg, route.nIndex, isaffirm);
	}
	else
	{
		RouteMsgRequestByDreb(msg, isaffirm);
	}
}

// 仅给出功能号时复用服务解析流程；由 ResolveService 从功能对应的可用实例中确定目标。
// 固定服务与总线身份后，中继行为与已指定服务的请求一致。
void CMsgProcThread::RouteMsgRequestByFunc(S_DREB_RSMSG *msg, bool isaffirm)
{
	RouteMsgRequestBySvr(msg, isaffirm);
}

// 按 g_nPrintRoute 开关输出本机、直连总线、服务连接及旧节点路由的诊断文本。
// 只读取表视图并写日志，不触发重新选路，也不修改目录。
void CMsgProcThread::PrintRoute()
{
	if (m_pRes->g_nPrintRoute != 1)
	{
		return;
	}
	unsigned int i;
	std::string routemsg;
	char tmpchar[400];
	std::vector<S_DREB_ROUTE *> dp;
	sprintf(tmpchar, "\n  DREB LOCAL INFO\n");
	routemsg = routemsg + tmpchar;
	sprintf(tmpchar,
	        "    nIndex=%d nStep=%d nNodeId=%d cNodePrivateId=%d nbandwidth=%d\n",
	        0,
	        0,
	        m_pRes->g_nDrebId,
	        m_pRes->g_nDrebPrivateId,
	        1024000);
	routemsg = routemsg + tmpchar;
	m_pMemDb->GetAllDreb(dp);
	sprintf(tmpchar, "  DREB CONNECT LIST\n");
	routemsg = routemsg + tmpchar;
	for (i = 0; i < dp.size(); i++)
	{
		sprintf(tmpchar,
		        "    nIndex=%d nStep=%d nNodeId=%d cNodePrivateId=%d bIsClose=%d nbandwidth=%d\n",
		        dp[i]->nIndex,
		        dp[i]->nStep,
		        dp[i]->nNodeId,
		        dp[i]->cNodePrivateId,
		        dp[i]->bIsClose,
		        dp[i]->nbandwidth);
		routemsg = routemsg + tmpchar;
	}
	std::vector<S_SVR_ROUTE> svrlist;
	m_pMemDb->GetAllSvr(svrlist);
	sprintf(tmpchar, "  DREB LOCAL SERVICE LIST\n");
	routemsg = routemsg + tmpchar;
	for (i = 0; i < svrlist.size(); i++)
	{
		sprintf(tmpchar,
		        "    nSvrMainId=%d cSvrPrivateId=%d bIsClose=%d\n",
		        svrlist[i].nSvrMainId,
		        svrlist[i].cSvrPrivateId,
		        svrlist[i].bIsClose);
		routemsg = routemsg + tmpchar;
	}

	std::vector<S_DREB_ROUTE *> rt;
	m_pMemDb->GetRouteList(rt);
	sprintf(tmpchar, "  DREB ROUTE LIST\n");
	routemsg = routemsg + tmpchar;
	for (i = 0; i < rt.size(); i++)
	{
		sprintf(tmpchar,
		        "    nIndex=%d nStep=%d nNodeId=%d cNodePrivateId=%d nbandwidth=%d\n",
		        rt[i]->nIndex,
		        rt[i]->nStep,
		        rt[i]->nNodeId,
		        rt[i]->cNodePrivateId,
		        rt[i]->nbandwidth);
		routemsg = routemsg + tmpchar;
	}
	m_pRes->g_pRouteLog.LogBin(
	    LOG_INFO, __FILE__, __LINE__, "节点服务及节点路由信息", (char *)routemsg.c_str(), routemsg.length());
}

// 按日志开关输出功能路由表，同一连接/总线/服务实例合为一组功能列表。
// 用于检查 nStep 和目标绑定；V2 高位标记的 nIndex 是投影键，不能当实际 socket 下标使用。
void CMsgProcThread::PrintServiceRoute()
{
	if (m_pRes->g_nPrintRoute != 1)
	{
		return;
	}
	unsigned int i;
	std::string routemsg;
	char tmpchar[DREBBUFSIZE];

	std::vector<S_SERVICE_ROUTE *> servicelist;
	m_pMemDb->GetAllServiceOrder(servicelist);
	sprintf(tmpchar, "\n  DREB SERVICE LIST,  TOTAL SERVICE:%d \n", servicelist.size());
	routemsg = routemsg + tmpchar;
	int index;
	int nodeid;
	int nodeprivateid;
	int svrid;
	int svrprivateid;

	for (i = 0; i < servicelist.size(); i++)
	{
		if (i == 0)
		{
			index = servicelist[i]->nIndex;
			nodeid = servicelist[i]->nNodeId;
			nodeprivateid = servicelist[i]->cNodePrivateId;
			svrid = servicelist[i]->nSvrMainId;
			svrprivateid = servicelist[i]->cSvrPrivateId;
			sprintf(tmpchar,
			        "    INDEX=%d DREB[%d %d] SVR[%d %d] STEP=%d FUNC=",
			        index,
			        nodeid,
			        nodeprivateid,
			        svrid,
			        svrprivateid,
			        servicelist[i]->nStep);
			routemsg = routemsg + tmpchar;
		}
		if (index != servicelist[i]->nIndex || nodeid != servicelist[i]->nNodeId ||
		    nodeprivateid != servicelist[i]->cNodePrivateId || svrid != servicelist[i]->nSvrMainId ||
		    svrprivateid != servicelist[i]->cSvrPrivateId)
		{
			index = servicelist[i]->nIndex;
			nodeid = servicelist[i]->nNodeId;
			nodeprivateid = servicelist[i]->cNodePrivateId;
			svrid = servicelist[i]->nSvrMainId;
			svrprivateid = servicelist[i]->cSvrPrivateId;
			sprintf(tmpchar,
			        "\n    INDEX=%d DREB[%d %d] SVR[%d %d] STEP=%d FUNC=",
			        index,
			        nodeid,
			        nodeprivateid,
			        svrid,
			        svrprivateid,
			        servicelist[i]->nStep);
			routemsg = routemsg + tmpchar;
		}
		//sprintf(tmpchar," %d-i%d",servicelist[i]->nFuncNo,servicelist[i]->nIndex);
		sprintf(tmpchar, " %d", servicelist[i]->nFuncNo);
		routemsg = routemsg + tmpchar;
	}
	routemsg = routemsg + "\n";
	m_pRes->g_pRouteLog.LogBin(
	    LOG_INFO, __FILE__, __LINE__, "交易路由信息", (char *)routemsg.c_str(), routemsg.length());
}

// 解析服务连接提交的广播功能号列表，按连接索引保存订阅关系。
// 首个功能号在 S_SERVICEREG_MSG 中，剩余功能号紧随结构之后；空功能列表表示取消该连接订阅。
// 订阅影响普通广播对本地服务的分发，不是向其他总线发布服务功能注册。
void CMsgProcThread::OnCmdSubscribe(S_DREB_RSMSG *msg)
{
	int snum = 0;
	PCOMMSTRU databuf = &(msg->message);
	S_SERVICEREG_MSG *prs = NULL;
	S_SUBSCRIBE data;

	prs = (S_SERVICEREG_MSG *)(databuf->buffer);
	m_pDrebEndian.Endian2LocalHost((unsigned char *)&(prs->nSvrMainId), sizeof(prs->nSvrMainId));
	m_pDrebEndian.Endian2LocalHost((unsigned char *)&(prs->nFuncNo), sizeof(prs->nFuncNo));
	m_pDrebEndian.Endian2LocalHost((unsigned char *)&(prs->nFuncNum), sizeof(prs->nFuncNum));

	m_log->LogMp(LOG_DEBUG,
	             __FILE__,
	             __LINE__,
	             "服务[%d %d]广播订阅   广播个数[%d] len=[%d]",
	             prs->nSvrMainId,
	             prs->cSvrPrivateId,
	             prs->nFuncNum,
	             msg->message.head.nLen);
	// 功能数量为空表示撤销该连接全部订阅；订阅表按 index 归属，而不是仅按报文中的服务号。
	if (prs->nFuncNum < 1)
	{
		m_log->LogMp(LOG_ERROR,
		             __FILE__,
		             __LINE__,
		             "服务[%d %d]广播订阅 广播个数[%d]为0，取消订阅",
		             prs->nSvrMainId,
		             prs->cSvrPrivateId,
		             prs->nFuncNum);
		m_pMemDb->m_subscribe.UnSubscribe(msg->msghead.index);
		m_pMemPool->PoolFree(msg);
		return;
	}
	if (msg->message.head.nLen < sizeof(S_SERVICEREG_MSG) + (prs->nFuncNum - 1) * sizeof(unsigned int))
	{
		m_log->LogMp(LOG_ERROR,
		             __FILE__,
		             __LINE__,
		             "服务[%d %d]广播订阅 报文长度[%d]不符 应为[%d]",
		             prs->nSvrMainId,
		             prs->cSvrPrivateId,
		             prs->nFuncNum,
		             msg->message.head.nLen,
		             sizeof(S_SERVICEREG_MSG) + (prs->nFuncNum - 1) * sizeof(unsigned int));
		m_pMemPool->PoolFree(msg);
		return;
	}
	data.nSvrMainId = prs->nSvrMainId;
	data.nFuncNo = prs->nFuncNo;
	data.cSvrPrivateId = prs->cSvrPrivateId;
	data.nIndex = msg->msghead.index;

	// 首功能在固定结构内，后面的 nFuncNum-1 项从结构末尾逐个取出并转换字节序。
	std::vector<unsigned int> subscribelist;
	subscribelist.push_back(data.nFuncNo);
	snum = prs->nFuncNum - 1;

	int nFuncNum = prs->nFuncNum;
	for (int i = 0; i < snum; i++)
	{
		memcpy(&(data.nFuncNo),
		       databuf->buffer + sizeof(S_SERVICEREG_MSG) + i * sizeof(unsigned int),
		       sizeof(unsigned int));
		m_pDrebEndian.Endian2LocalHost((unsigned char *)&(data.nFuncNo), sizeof(unsigned int));
		subscribelist.push_back(data.nFuncNo);
	}

	m_log->LogMp(
	    LOG_DEBUG + 2, __FILE__, __LINE__, "服务%d-%d有%d个广播订阅", data.nSvrMainId, data.cSvrPrivateId, nFuncNum);
	m_pMemDb->m_subscribe.Subscribe(data.nIndex, subscribelist, data.nSvrMainId, data.cSvrPrivateId);
	m_pMemPool->PoolFree(msg);
	return;
}
// 删除当前连接索引下的全部广播订阅并回收请求消息。
// 操作对象是该连接的订阅集合，不删除服务功能路由，也不关闭服务连接。
void CMsgProcThread::OnCmdUnSubscribe(S_DREB_RSMSG *msg)
{
	m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "index[%d] 取消广播订阅", msg->msghead.index);
	m_pMemDb->m_subscribe.UnSubscribe(msg->msghead.index);
	m_pMemPool->PoolFree(msg);
	return;
}

// 收到发给本节点且未指定服务的广播后，按 package/bcnode 配置复制转发。
// 此业务规则不区分级联协议；具体目标与连接由通用 SelectRoute 接口解析。
// 只发送新分配的消息副本，原消息继续用于本地广播分发与应答。
// 配置广播转发只在“明确发给本总线实例且未指定服务”的条件下触发。
// 逐项解析 package/bcnode 的目标，复制原广播并改写目的节点，再交给所选连接发送。
// 这是与 V2 无关的业务规则；从总线收到的广播到达本机后也会执行，V2 中继尚未到目标时不执行。
// 副本由 Alloc 重置扩展元数据，按新目标重新封装路径；原消息内容和所有权留给后续普通分发。
// 本函数不提供跨配置转发链的消息去重，配置互相转发与单份 V2 路径防环是不同范围。
void CMsgProcThread::TransDestBc(S_DREB_RSMSG *msg)
{
	//m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, "TransDestBc 开始 m_vBcDest size[%d] dest[%d %d %d %d] local[%d %d]", m_pRes->m_vBcDest.size(),\
	//	msg->message.head.d_Dinfo.d_nNodeId, msg->message.head.d_Dinfo.d_cNodePrivateId, msg->message.head.d_Dinfo.d_nSvrMainId, msg->message.head.d_Dinfo.d_cSvrPrivateId, \
	//	m_pRes->g_nDrebId,m_pRes->g_nDrebPrivateId);
	// 只有目标公共号和私有号都明确等于本机，且未指定服务，才展开配置目标。
	if (m_pRes->m_vBcDest.size() > 0 && msg->message.head.d_Dinfo.d_nNodeId == m_pRes->g_nDrebId &&
	    (unsigned char)msg->message.head.d_Dinfo.d_cNodePrivateId == m_pRes->g_nDrebPrivateId &&
	    msg->message.head.d_Dinfo.d_nSvrMainId == 0 && msg->message.head.d_Dinfo.d_cSvrPrivateId == 0)
	{
		S_DREB_RSMSG *data = NULL;
		S_DREB_ROUTE dreb;
		//为发给本节点的广播，查看是否有配置，若有则转发出去
		for (unsigned int i = 0; i < m_pRes->m_vBcDest.size(); i++)
		{
			if (m_pMemDb->SelectRoute(m_pRes->m_vBcDest[i].nNodeId, m_pRes->m_vBcDest[i].cNodePrivateId, dreb))
			{
				data = drebv2::Alloc(m_pMemPool);
				if (data == NULL)
				{
					m_log->LogMp(LOG_ERROR_FAULT, __FILE__, __LINE__, "TransDestBc 内存分配出错");
					return;
				}
				// 只复制原队列头和内层报文，不复制输入的源路由；新目标由新的发送决策封装。
				memcpy(data, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);
				// 私有号配置为 0 时，使用路由实际选中的节点实例，保证目标与连接一致。
				data->message.head.d_Dinfo.d_nNodeId = dreb.nNodeId;
				data->message.head.d_Dinfo.d_cNodePrivateId = dreb.cNodePrivateId;
				if (m_pSocketMgr->at(dreb.nIndex)->SendMsg(data) == 100)
				{
					m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, "TransDestBc 发送失败 队列满");
				}
				//else
				//{
				//	m_log->LogMp(LOG_DEBUG, __FILE__, __LINE__, "广播转发总线节点[%d %d]完成", m_pRes->m_vBcDest[i].nNodeId, m_pRes->m_vBcDest[i].cNodePrivateId);
				//}
			}
			//else
			//{
			//	m_log->LogMp(LOG_WARNNING, __FILE__, __LINE__, "无广播转发的总线节点[%d %d]路由", m_pRes->m_vBcDest[i].nNodeId, m_pRes->m_vBcDest[i].cNodePrivateId);
			//}
		}
	}
	return;
}

// 先保存构造应答所需的头和已走路径，SendMsg 返回后不能再读取 msg。
// 转发确认表示已发送或被队列接管，不表示远端业务已经执行成功。
// 已完成目标和下一跳选择后的统一发送出口，index 是实际 socket 索引。
// 先保存队列头、请求头和已走路径前缀，因为 SendMsg 调用后原消息可能已回收。
// 发送被接受且无需入口确认时直接结束；失败或需要确认时，另分配消息用保存的上下文构造应答。
// isaffirm 仅让本地业务入口生成成功确认，中继不逐跳重复确认；错误应答仍遵守命令的无应答规则。
void CMsgProcThread::ForwardRequest(S_DREB_RSMSG *msg, int index, bool isaffirm)
{
	// SendMsg consumes the message, even on failure. Keep only reply context.
	// 必须在 SendMsg 前保存回包上下文；发送/失败清理均可能使原 msg 指针失效。
	const DREBQUEUEMSG_HEAD context = msg->msghead;
	const DREB_HEAD request = msg->message.head;
	const drebv2::Meta &wireContext = drebv2::Ext(msg);
	drebv2::Node visited[drebv2::PATH_LIMIT];
	const unsigned char count = wireContext.cNodeCount, position = wireContext.cNodePos, kind = wireContext.cKind;
	if (count)
		std::copy(wireContext.nPath, wireContext.nPath + position + 1, visited);
	CSocketInfo *socket = m_pSocketMgr->at(index);
	int result = -1;
	// 当前实现不允许旧协议总线中继直接跨入 V2 域；本地客户端/服务入口不受此项限制。
	if (socket && socket->m_bCascadeV2 && (context.sockettype == SOCK_DREB || context.sockettype == SOCK_TODREB))
	{
		CSocketInfo *from = m_pSocketMgr->at(context.index);
		if (!from || !from->m_bCascadeV2)
		{
			AnsMsg(msg, ERR_VERSION, "Legacy cascade cannot transit into V2 domain");
			return;
		}
	}
	if (socket)
		result = socket->SendMsg(msg);
	else
		m_pMemPool->PoolFree(msg);
	// accepted 只表示发送接口或队列接受了消息，并非对端已经收到或执行成功。
	const bool accepted = result >= 0 && result < 100;
	const bool ingress = context.sockettype != SOCK_DREB && context.sockettype != SOCK_TODREB;
	if (accepted && (!isaffirm || !ingress))
		return;
	// 另取池块构造确认/错误，不能在已交给 SendMsg 的原消息上原地改写。
	S_DREB_RSMSG *reply = drebv2::Alloc(m_pMemPool);
	if (!reply)
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "Cannot allocate forwarding reply");
		return;
	}
	reply->msghead = context;
	reply->message.head = request;
	drebv2::Meta &reverse = drebv2::Ext(reply);
	reverse.cKind = kind;
	reverse.cNodeCount = count;
	reverse.cNodePos = position;
	if (count)
		std::copy(visited, visited + position + 1, reverse.nPath);
	AnsMsg(reply,
	       accepted ? SUCCESS : ERR_SYSTEM,
	       accepted ? "Request accepted for forwarding" : "Forwarding failed: connection or queue unavailable");
}

// 向一个已协商 V2 且仍有效的直连邻居发送指定源记录；index 必须是实际连接下标。
// Engine::Fragments 生成固定小端的完整分片或精简头，放入 CMD_ROUTER 载荷并标记 STATE。
// SendMsg/PrepareV2 负责添加相邻两节点的外层头；任一片分配或发送失败时结束本轮发送。
// 传入记录的 origin/epoch/seq/issued 保持不变，发送方可以是源，也可以是转发该记录的邻居。
void CMsgProcThread::CascadeSend(int index, const drebv2::Record &record, bool compact)
{
	CSocketInfo *socket = m_pSocketMgr->at(index);
	if (!socket || !socket->m_bCascadeV2 || socket->m_sock == INVALID_SOCKET)
		return;
	auto frames = m_pRes->g_cascade.Fragments(record, compact);
	for (auto &frame : frames)
	{
		S_DREB_RSMSG *msg = drebv2::Alloc(m_pMemPool);
		if (!msg)
			return;
		memset(&msg->msghead, 0, sizeof(msg->msghead));
		memset(&msg->message.head, 0, DREBHEADLEN);
		msg->message.head.cCmd = CMD_ROUTER;
		msg->message.head.nLen = (unsigned short)frame.size();
		memcpy(msg->message.buffer, frame.data(), frame.size());
		// STATE 标记决定相邻两节点外层路径及接收端分流；CMD_ROUTER 载荷仍是 V2 分片格式。
		drebv2::Ext(msg).cKind = drebv2::STATE;
		int result = socket->SendMsg(msg);
		if (result < 0 || result >= 100)
			return;
	}
}
// 向各个 V2 直连邻居传播同一源记录，可用 excluded 排除刚收到状态的来路。
// 先复制 m_mapPeers 映射，避免发送触发连接关闭时，底层 m_mapPeers 变化影响当前遍历。
// 这里只逐邻居发送；环内重复状态由源版本水位抑制，不重新签发时间。
void CMsgProcThread::CascadeFlood(const drebv2::Record &record, int excluded, bool compact)
{
	const auto peers = m_pRes->g_cascade.m_mapPeers;
	for (auto &peer : peers)
		if (peer.first != excluded)
			CascadeSend(peer.first, record, compact);
}
// 拓扑变化重建全部受影响源节点；仅功能变化时重建对应源；纯续租只更新时间。
// 高位标记的 nIndex 是源节点投影键，不是实际 socket 下标，转发前必须再解析节点路径。
// 把 Engine 的有效且可达远端源记录映射为现有 ServiceTbl 能查询的服务路由行。
// 拓扑变化检查全部源；内容变化只重建对应源；纯续租只刷新已投影行的源签发时间。
// 每个源使用 0x80000000|Node 作为稳定投影键，服务选路命中后仍需解析真实下一跳连接。
// 清理失效投影后消费 Engine 的投影标记，并记录本轮已处理的 m_nGeneration。
void CMsgProcThread::CascadeProject()
{
	drebv2::Engine &e = m_pRes->g_cascade;
	const uint32_t now = (uint32_t)time(NULL);
	// 先执行租约清理，过期会推进 m_nGeneration；即使没有新报文，也应撤销失效的服务投影。
	e.Expire(now);
	if (m_cascadeProjection == e.m_nGeneration)
		return;
	std::set<drebv2::Node> candidates;
	if (e.m_bProjectionAll)
	{
		// 全量检查须同时包含“之前已投影”和“现在目录存在”的源，才能清除已从目录删除的旧行。
		candidates = m_cascadeProjected;
		for (const auto &record : e.m_mapRecords)
			if (record.first != e.m_nLocalNode)
				candidates.insert(record.first);
	}
	else
		candidates = e.m_setProjectionOrigins;
	for (auto node : candidates)
	{
		auto entry = e.m_mapRecords.find(node);
		drebv2::Route path;
		// 记录有效还不够，还必须存在可用路径；不可达时撤销服务表中的该源投影。
		if (entry == e.m_mapRecords.end() || !entry->second.Live(now) || !e.Path(node, -1, path, now))
		{
			m_pMemDb->m_serviceTbl.DeleteByIndex((int)(0x80000000u | node));
			m_cascadeProjected.erase(node);
			continue;
		}
		std::vector<S_SERVICE_ROUTE> rows;
		rows.reserve(entry->second.vServices.size());
		for (const auto &svc : entry->second.vServices)
		{
			S_SERVICE_ROUTE row = {};
			row.nNodeId = node >> 8;
			row.cNodePrivateId = (char)node;
			row.nSvrMainId = svc.nSvrMainId;
			row.cSvrPrivateId = (char)svc.nSvrPrivateId;
			row.nFuncNo = svc.nFuncNo;
			row.nStep = (unsigned)path.vNodes.size() - 1;
			// 投影键标识记录的源，不绑定某一条来路；路径切换时服务身份不必随 socket 改写。
			row.nIndex = 0x80000000u | node;
			// 保留原发布者签发时间；中继传播不能把失效源的服务不断刷新成“仍然存活”。
			row.nUpdateTime = entry->second.nIssuedTime;
			row.nbandwidth = 1;
			rows.push_back(row);
		}
		m_pMemDb->m_serviceTbl.ReplaceByIndex((int)(0x80000000u | node), rows);
		m_cascadeProjected.insert(node);
	}
	// 只续租的源不重建服务行；若本轮已重建，则无需再单独刷新时间。
	for (auto node : e.m_setLeaseOrigins)
		if (!candidates.count(node) && m_cascadeProjected.count(node))
		{
			auto record = e.m_mapRecords.find(node);
			if (record != e.m_mapRecords.end())
				m_pMemDb->m_serviceTbl.RefreshByIndex((int)(0x80000000u | node), record->second.nIssuedTime);
		}
	// 这些标记在投影完成后消费；m_nGeneration 记录已处理版本，用于跳过下一次无变化投影。
	e.m_bProjectionAll = false;
	e.m_setProjectionOrigins.clear();
	e.m_setLeaseOrigins.clear();
	m_cascadeProjection = e.m_nGeneration;
}
// 脏标志触发及时发布；稳定期用精简续租减少流量，新邻居先补发完整有效记录。
// 转发其他节点的状态保留原 issued，防止环内互相续租导致已退出服务永远不消失。
// 由事件循环与路由通知调用，统一推进本机 V2 发布、邻居补同步和服务投影。
// 同一秒且无目录脏标志时去重；稳定且未到 REFRESH 时只做过期/投影，不重复收集并发布功能。
// 需要发布时只收集 nStep=0 的本机服务；内容改变发全量，内容未变的新版本用精简通知续租。
// 执行同步分支时为新邻居补发有效记录，并按周期条件向邻居重发远端摘要，弥补状态遗漏。
void CMsgProcThread::CascadeTick()
{
	if (!m_pRes->g_nCascadeMode || !m_pRes->g_cascade.m_nLocalNode)
		return;
	if (!m_pRes->g_vResponseFailover.empty())
		FlushResponseFailover();
	const uint32_t now = (uint32_t)time(NULL);
	if (m_cascadeTick == now && !m_pRes->g_bNodeRouteDirty && !m_pRes->g_bServiceRouteDirty)
		return;
	m_cascadeTick = now;
	drebv2::Engine &e = m_pRes->g_cascade;
	// 稳定期走轻量投影分支，不每秒重新扫描并编码全部服务；REFRESH 到期再生成本机新版本。
	if (!m_pRes->g_bNodeRouteDirty && !m_pRes->g_bServiceRouteDirty && now - e.m_nLastPublishTime < drebv2::REFRESH)
	{
		CascadeProject();
		return;
	}
	std::vector<S_SERVICE_ROUTE *> all;
	std::vector<drebv2::Service> own;
	m_pMemDb->GetRouteServiceByIndex(-1, -1, -1, all);
	if (m_pRes->g_nRegOtherDreb)
		for (auto row : all)
			// 只发布本机拥有的服务；远端服务由各自源记录同步，不能混入本机重新签发。
			if (!row->nStep)
			{
				drebv2::Service s = {row->nSvrMainId, (unsigned char)row->cSvrPrivateId, row->nFuncNo};
				own.push_back(s);
			}
	// Publish 决定是否产生新版本；m_bLastContentChanged 决定发送全量内容还是仅版本/摘要。
	if (e.Publish(std::move(own), now))
		CascadeFlood(e.m_mapRecords[e.m_nLocalNode], -1, !e.m_bLastContentChanged);
	// Anti-entropy sends only live immutable origin m_mapRecords, with their original issued times.
	const auto peers = e.m_mapPeers;
	// 新连接或同索引对端身份改变时补发当前有效记录，帮助新邻居建立完整目录。
	for (auto &peer : peers)
		if (!m_cascadePeers.count(peer.first) || m_cascadePeers[peer.first] != peer.second)
			for (auto &row : e.m_mapRecords)
				if (row.second.Live(now))
					CascadeSend(peer.first, row.second);
	m_cascadePeers = peers;
	// 只有执行到当前同步分支才检查十秒周期；稳定期的前置返回也会影响实际同步时机。
	if (now - m_cascadeSync >= 10)
	{
		m_cascadeSync = now;
		for (auto &row : e.m_mapRecords)
			if (row.first != e.m_nLocalNode && row.second.Live(now))
				CascadeFlood(row.second, -1, true);
	}
	CascadeProject();
}
// 收到新版本后向其他邻居传播版本通知；摘要无法匹配时向来路请求全量内容，再提交目录。
// 消费 V2 STATE 报文；同名 CMD_ROUTER/CMD_SERVICE 在此处具有 V2 状态语义。
// CMD_SERVICE 加 4 字节源标识表示请求全量；CMD_ROUTER 载荷交 Engine 验证版本并组装快照。
// 返回 1 才传播新版本通知并更新服务投影；-2 表示精简通知无匹配内容，向来路回拉全量。
// 重复、未完成或非法状态不继续泛洪；输入消息最终在本函数释放。
void CMsgProcThread::CascadeReceive(S_DREB_RSMSG *msg)
{
	drebv2::Engine &e = m_pRes->g_cascade;
	uint32_t now = (uint32_t)time(NULL);
	// V2 全量回拉请求只带一个小端 32 位源节点标识；回复必须使用仍在租约内的记录。
	if (msg->message.head.cCmd == CMD_SERVICE && !msg->message.head.cRaflag && msg->message.head.nLen == 4)
	{
		auto record = e.m_mapRecords.find(drebv2::Get32((unsigned char *)msg->message.buffer));
		if (record != e.m_mapRecords.end() && record->second.Live(now))
			CascadeSend(msg->msghead.index, record->second);
		m_pMemPool->PoolFree(msg);
		return;
	}
	if (msg->message.head.cCmd != CMD_ROUTER || msg->message.head.cRaflag)
	{
		m_pMemPool->PoolFree(msg);
		return;
	}
	// Receive 返回 1=新版本完成，0=重复或等待分片，-1=非法，-2=缺少匹配摘要的内容。
	int accepted = e.Receive((unsigned char *)msg->message.buffer, msg->message.head.nLen, now);
	if (accepted == 1)
	{
		drebv2::Node origin = drebv2::Get32((unsigned char *)msg->message.buffer);
		CascadeFlood(e.m_mapRecords[origin], msg->msghead.index, true);
		CascadeProject();
	}
	// 回拉报文直接复制源标识的四个线格式字节，无须把宿主整数再次当字节复制。
	else if (accepted == -2)
	{
		auto request = drebv2::Alloc(m_pMemPool);
		if (request)
		{
			memset(&request->msghead, 0, sizeof(request->msghead));
			memset(&request->message.head, 0, DREBHEADLEN);
			request->message.head.cCmd = CMD_SERVICE;
			request->message.head.nLen = 4;
			memcpy(request->message.buffer, msg->message.buffer, 4);
			drebv2::Ext(request).cKind = drebv2::STATE;
			m_pSocketMgr->at(msg->msghead.index)->SendMsg(request);
		}
	}
	m_pMemPool->PoolFree(msg);
}
// 应答仍返回原请求源；保留已走路径前缀，仅在出口不可用/发送失败时重新计算剩余路径。
// SendMsg 的保留模式使失败不释放消息，避免为了备用重发在正常路径上复制整个业务报文。
// 不重发已被发送接口接管的帧；没有端到端确认，不能据此保证 TCP 已接受帧的最终送达。
// 断链队列只是从 socket 向事件循环的所有权移交，不按时间攒包，也不改变正常逐条发送。
// 先交换容器，防止备用发送又关闭其他连接时，新增的移交消息使当前遍历失效。
void CMsgProcThread::FlushResponseFailover()
{
	std::vector<S_DREB_RSMSG *> pending;
	pending.swap(m_pRes->g_vResponseFailover);
	for (auto *msg : pending)
		ForwardV2Response(msg, -1);
}

void CMsgProcThread::ForwardV2Response(S_DREB_RSMSG *msg, int nextIndex)
{
	drebv2::Engine &engine = m_pRes->g_cascade;
	drebv2::Meta &meta = drebv2::Ext(msg);
	const auto &source = msg->message.head.s_Sinfo;
	const drebv2::Node destination = drebv2::Id(source.s_nNodeId, (unsigned char)source.s_cNodePrivateId);
	if (!meta.cNodeCount)
	{
		// 本地服务刚产生的应答还没有回程路径，固定已经选中的第一跳，避免二次轮询换路。
		const auto *route = engine.FindPath(destination, -1, (uint32_t)time(NULL), nextIndex);
		if (!route)
		{
			m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "No V2 response route to original source");
			m_pMemPool->PoolFree(msg);
			return;
		}
		meta.cKind = drebv2::DATA;
		meta.cNodeCount = (unsigned char)route->vNodes.size();
		meta.cNodePos = 0;
		std::copy(route->vNodes.begin(), route->vNodes.end(), meta.nPath);
	}
	std::set<int> failed;
	for (;;)
	{
		CSocketInfo *socket = nextIndex >= 0 ? m_pSocketMgr->at(nextIndex) : nullptr;
		if (socket && socket->m_sock != INVALID_SOCKET && socket->m_bCascadeV2)
		{
			const int result = socket->SendMsg(msg, false, true);
			if (result >= 0 && result < 100)
				return; // 成功后不得再读取 msg，它可能已经释放或由发送队列持有。
		}
		if (nextIndex >= 0)
			failed.insert(nextIndex);
		nextIndex = engine.RepairPath(meta, (uint32_t)time(NULL), failed);
		if (nextIndex < 0)
		{
			m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "V2 response has no usable alternate path");
			m_pMemPool->PoolFree(msg);
			return;
		}
	}
}

// 检查 V2 业务帧是否还需中继：请求终点来自 d_Dinfo，应答终点来自原请求的 s_Sinfo。
// 路径末项必须与业务终点一致；已到末节点返回 false，由 OnMsgRead 继续本地分派。
// 请求沿固定路径前进；应答的出口不可用/发送失败时，可重选不经过已走节点的剩余路径。
// 返回 true 表示消息已消费，调用方不得再使用原指针。
bool CMsgProcThread::CascadeTransit(S_DREB_RSMSG *msg)
{
	drebv2::Meta &m = drebv2::Ext(msg);
	drebv2::Engine &e = m_pRes->g_cascade;
	const DREB_HEAD &h = msg->message.head;
	// 业务应答的目的地是原请求源，不能使用请求阶段保留下来的服务目标作为回程终点。
	drebv2::Node target = h.cRaflag ? drebv2::Id(h.s_Sinfo.s_nNodeId, (unsigned char)h.s_Sinfo.s_cNodePrivateId)
	                                : drebv2::Id(h.d_Dinfo.d_nNodeId, (unsigned char)h.d_Dinfo.d_cNodePrivateId);
	if (target != m.nPath[m.cNodeCount - 1])
	{
		m_pMemPool->PoolFree(msg);
		return true;
	}
	// false 是“已到本地待继续处理”，不是错误；true 才表示当前报文已被中继分支消费。
	if (m.cNodePos + 1 == m.cNodeCount)
		return false;
	const int next = e.Index(m.nPath[m.cNodePos + 1]);
	if (h.cRaflag)
		ForwardV2Response(msg, next);
	else if (next < 0)
		AnsMsg(msg, ERR_DREBROUTE, "V2 path link unavailable");
	else
		ForwardRequest(msg, next, false);
	return true;
}
// 只有业务入口展开远端目标节点，每个节点一份源路由副本；中继不再次泛洪，避免环网放大。
// 只在本地业务入口把广播范围展开成明确的远端总线目标，每个目标产生一个新源路由副本。
// 从总线收到的广播返回 false，交普通分发处理，防止中继节点重新展开全网广播。
// 原广播范围包含本机时，将目标具体化为本机后交 TransBroadCast；否则确认或释放原消息。
// 这里不读取 package/bcnode；额外配置转发已经在两个广播命令入口由 TransDestBc 完成。
// 返回 true 表示已接管原消息，false 表示调用方仍需继续处理它。
bool CMsgProcThread::CascadeBroadcast(S_DREB_RSMSG *msg, bool isaffirm)
{
	if (!m_pRes->g_nCascadeMode || !m_pRes->g_cascade.m_nLocalNode)
		return false;
	drebv2::Engine &e = m_pRes->g_cascade;
	// 只让非总线入口展开广播；总线来的副本已经带明确节点目标，不再扩散成全网副本。
	const bool ingress = msg->msghead.sockettype != SOCK_DREB && msg->msghead.sockettype != SOCK_TODREB;
	if (!ingress)
		return false;
	auto &d = msg->message.head.d_Dinfo;
	for (auto &row : e.m_mapRecords)
	{
		if (row.first == e.m_nLocalNode || (d.d_nNodeId && (row.first >> 8) != d.d_nNodeId) ||
		    (d.d_cNodePrivateId && (row.first & 255) != (unsigned char)d.d_cNodePrivateId))
			continue;
		// SelectPath 在等长首跳间推进轮询；SendMsg 封装时按已选连接查询同一条路径。
		const auto *route = e.SelectPath(row.first, -1, (uint32_t)time(NULL));
		if (!route)
			continue;
		S_DREB_RSMSG *copy = drebv2::Alloc(m_pMemPool);
		if (!copy)
			continue;
		// 每个目标各分配一个消息，只复制有效内层数据；新副本的 Meta 由 Alloc 重置。
		//memcpy(&copy->msghead, &msg->msghead, sizeof(msg->msghead));
		//memcpy(&copy->message, &msg->message, DREBHEADLEN + msg->message.head.nLen);
		memcpy(copy, msg, DREBHEADLEN + sizeof(DREBQUEUEMSG_HEAD) + msg->message.head.nLen);
		copy->message.head.d_Dinfo.d_nNodeId = row.first >> 8;
		copy->message.head.d_Dinfo.d_cNodePrivateId = (char)row.first;
		m_pSocketMgr->at(route->nIndex)->SendMsg(copy);
	}
	const bool local = !d.d_nNodeId || ((e.m_nLocalNode >> 8) == d.d_nNodeId &&
	                                    (!d.d_cNodePrivateId || (e.m_nLocalNode & 255) == (unsigned char)d.d_cNodePrivateId));
	if (local)
	{
		// 把本地交付目标具体化，普通广播函数就不会把这个原消息再次按全局范围展开。
		d.d_nNodeId = e.m_nLocalNode >> 8;
		d.d_cNodePrivateId = (char)e.m_nLocalNode;
		TransBroadCast(msg, isaffirm);
	}
	else if (isaffirm)
		AnsMsg(msg, SUCCESS, "Broadcast accepted");
	else
		m_pMemPool->PoolFree(msg);
	return true;
}
