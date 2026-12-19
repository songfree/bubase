// 启动时为消息池分配带 V2 元数据的内部消息块；对外 DREB_HEAD 与业务载荷布局保持原协议。

// BFDreb.cpp: implementation of the CBFDreb class.
//
//////////////////////////////////////////////////////////////////////

#include "BFDreb.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
extern char g_VERSION[20];

CBFDreb::CBFDreb()
{
}

CBFDreb::~CBFDreb()
{
}

bool CBFDreb::Init(const char *confile)
{
	if (!g_Vars.Init(confile))
	{
		printf("初始化失败:%s \n", g_Vars.m_errMsg);
		//m_log->LogMp(LOG_ERROR,__FILE__,__LINE__,"%s %s 初始化失败:%s",g_Vars.g_curentpath,g_Vars.g_modulename,g_Vars.m_errMsg);
		return false;
	}
	m_log = &(g_Vars.g_pLog);
	if (g_Vars.g_nCascadeMode)
	{
		if (g_Vars.g_sCascadeEpochFile.empty())
		{
			char suffix[80];
			sprintf(suffix, ".v2-%d-%d.epoch", g_Vars.g_nDrebId, g_Vars.g_nDrebPrivateId);
			g_Vars.g_sCascadeEpochFile = std::string(confile) + suffix;
		}
		// dreb.cpp 已取得并持有单实例锁，在其保护下递增本实例的持久化启动代次。
		if (!g_Vars.g_cascade.ReserveEpoch(g_Vars.g_sCascadeEpochFile))
		{
			printf("Cannot reserve/flush V2 epoch file: %s\n", g_Vars.g_sCascadeEpochFile.c_str());
			return false;
		}
		g_Vars.g_cascade.Init(
		    drebv2::Id(g_Vars.g_nDrebId, g_Vars.g_nDrebPrivateId), g_Vars.g_cascade.m_nEpoch, g_Vars.g_nMaxRouteStep + 1);
	}

	g_pMemPool.Init(g_Vars.g_nMaxQueue / 2, sizeof(drebv2::Message) + 1, g_Vars.g_nMaxQueue);

	g_pMemDb.m_pLog = m_log;
	g_pMemDb.SetPara(g_Vars.g_nSvrDeleteTime, g_Vars.g_nServiceDeleteTime);

	g_pMsgQueue.m_pRes = &g_Vars;

	int i;
	//初始化连接池
	g_connInfoList.SetGlobalVar(&g_Vars, &g_pMemPool);
	if (!g_connInfoList.Init(g_Vars.g_nMaxConnCount))
	{
		printf("初始化失败:%s \n", g_connInfoList.m_errMsg);
		m_log->LogMp(LOG_ERROR,
		             __FILE__,
		             __LINE__,
		             "%s %s 初始化失败:%s",
		             g_Vars.g_curentpath,
		             g_Vars.g_modulename,
		             g_connInfoList.m_errMsg);
		return false;
	}
	int tmpindex = 0;
	if (!g_connInfoList.at(0)->Listen(g_Vars.g_nPort, false, 30))
	{
		printf("初始化失败:%s %s 建立%d sokcet侦听失败", g_Vars.g_curentpath, g_Vars.g_modulename, g_Vars.g_nPort);
		m_log->LogMp(LOG_ERROR,
		             __FILE__,
		             __LINE__,
		             "%s %s 初始化失败:建立%d sokcet侦听失败",
		             g_Vars.g_curentpath,
		             g_Vars.g_modulename,
		             g_Vars.g_nPort);
		return false;
	}
	//和通讯平台的连接
	for (i = tmpindex; i < g_Vars.g_pCenterList.size(); i++)
	{
		g_connInfoList.at(i + 1)->SetToDreb(
		    g_Vars.g_pCenterList[i].sIp.c_str(), g_Vars.g_pCenterList[i].nPort, g_Vars.g_pCenterList[i].nSpeed);
	}

	S_DREB_ROUTE tbl = {};
	tbl.cNodePrivateId = g_Vars.g_nDrebPrivateId;
	tbl.nNodeId = g_Vars.g_nDrebId;
	tbl.nIndex = 0;
	tbl.nStep = 0;
	tbl.nbandwidth = 102400000;
	//将本dreb加入路由
	g_pMemDb.m_pRes = &g_Vars;
	g_pMemDb.SetLocalDrebInfo(tbl);

	//启动接收处理线程
	if (!g_pPoolModule.SetGlobalVar(&g_Vars, &g_connInfoList, &g_pMemDb, &g_pMemPool, &g_pMsgQueue))
	{
		printf("初始化失败:%s \n", "模型初始失败");
		m_log->LogMp(LOG_ERROR,
		             __FILE__,
		             __LINE__,
		             "%s %s 初始化失败:%s",
		             g_Vars.g_curentpath,
		             g_Vars.g_modulename,
		             "模型初始失败");
		return false;
	}
	g_pPoolModule.m_nBegin = 0;
	g_pPoolModule.m_nEnd = g_Vars.g_nMaxConnCount;

	g_Vars.g_bIsExit = false;
	g_pPoolModule.m_pMsgProc = &g_pProcThread[0];

	// Handlers must be ready before the event thread can dispatch.
	g_pProcThread[0].SetGlobalVar(&g_Vars, &g_connInfoList, &g_pMemDb, &g_pMemPool, &g_pMsgQueue);
	g_pPoolModule.CreateThread();
	if (g_pPoolModule.IsStoped())
	{
		m_log->LogMp(
		    LOG_ERROR, __FILE__, __LINE__, "%s %s 启动接收线程失败!", g_Vars.g_curentpath, g_Vars.g_modulename);
		g_Vars.g_bIsExit = true;
		return false;
	}
	//启动定时器
	g_pPoolModule.StartTimer();

	//启动消息处理线程
	if (g_Vars.g_nMsgProcThread > 0)
	{
		for (int i = 0; i < g_Vars.g_nMsgProcThread; i++)
		{
			g_pProcThread[i].m_nIndex = i;
			g_pProcThread[i].SetGlobalVar(&g_Vars, &g_connInfoList, &g_pMemDb, &g_pMemPool, &g_pMsgQueue);
			g_pProcThread[i].CreateThread();
			if (g_pProcThread[i].IsStoped())
			{
				m_log->LogMp(LOG_ERROR,
				             __FILE__,
				             __LINE__,
				             "%s %s 启动消息处理线程失败!",
				             g_Vars.g_curentpath,
				             g_Vars.g_modulename);
				g_Vars.g_bIsExit = true;
				return false;
			}
		}
	}
	else
	{
		g_pProcThread[0].SetGlobalVar(&g_Vars, &g_connInfoList, &g_pMemDb, &g_pMemPool, &g_pMsgQueue);
	}
	if (g_Vars.g_nUseMonitor == 1)
	{
		if (g_Vars.g_nMonitorHost == 1)
		{
			g_pDrebTimer.Init(&g_Vars);
			g_pDrebTimer.StartTimer();
		}
	}

	printf(
	    "%s[%s] 启动成功 CopyRight 2009,pid=%d,port=%d! \n", g_Vars.g_modulename, g_VERSION, GetPid(), g_Vars.g_nPort);
	m_log->LogMp(LOG_INFO,
	             __FILE__,
	             __LINE__,
	             "%s[%s]启动成功,pid=%d,port=%d!",
	             g_Vars.g_modulename,
	             g_VERSION,
	             GetPid(),
	             g_Vars.g_nPort);
	return true;
}

void CBFDreb::OnStop()
{
	g_Vars.g_bIsExit = true;
	g_pDrebTimer.StopTimer();
	g_pPoolModule.StopTimer();
	m_log->LogMp(LOG_INFO,
	             __FILE__,
	             __LINE__,
	             "DREB开始停止 总共转发广播[%lld]笔，平均耗时[%.3lf]us",
	             g_pProcThread[0].m_nTotalAbc,
	             (double)g_pProcThread[0].m_nTotalUs / g_pProcThread[0].m_nTotalAbc);
	g_pPoolModule.Join();
	g_Vars.g_pLog.StopLog();
	g_Vars.g_pDataLog.StopLog();
	for (int i = 0; i < g_Vars.g_nMsgProcThread; i++)
	{
		g_pProcThread[i].Join();
	}
	SLEEP_SECONDS(2);
	g_connInfoList.at(0)->OnClose("DREB正常退出", __FILE__, __LINE__);
}

void CBFDreb::Monitor()
{
	//扫描线程
	if (g_pPoolModule.IsStoped())
	{
		m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "错误 重启接收线程CPoolModule  %d", g_Vars.g_bIsExit);
		g_pPoolModule.CreateThread();
	}
	if (g_Vars.g_nMsgProcThread > 0)
	{
		for (int i = 0; i < g_Vars.g_nMsgProcThread; i++)
		{
			if (g_pProcThread[i].IsStoped())
			{
				m_log->LogMp(LOG_ERROR, __FILE__, __LINE__, "错误 重启消息处理线程 %d", i);
				g_pProcThread[i].CreateThread();
			}
		}
	}
	if (g_Vars.g_pLog.IsStopedThread())
	{
		g_Vars.g_pLog.StartLog();
	}
	if (g_Vars.g_pDataLog.IsStoped())
	{
		g_Vars.g_pDataLog.StartLog();
	}
	if (g_Vars.g_nPrintRoute == 1)
	{
		if (g_Vars.g_pRouteLog.IsStopedThread())
		{
			g_Vars.g_pRouteLog.StartLog();
		}
	}
	int total = 0;
	int unused = 0;
	g_pMemPool.PoolInfo(total, unused);
	m_log->LogMp(LOG_PROMPT,
	             __FILE__,
	             __LINE__,
	             "队列数目[%d] 缓存数:%d 使用缓存数:%d",
	             g_pMsgQueue.GetSize(),
	             total,
	             total - unused);
}
