// 启动阶段逐项记录组件状态，任一步失败均按已启动状态回滚；Stop 仅等待已创建的线程。

// GateWay.cpp: implementation of the CGateWay class.
//
//////////////////////////////////////////////////////////////////////

#include "GateWay.h"
//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CGateWay::CGateWay()
{
	m_pLog = NULL;
	m_pMemPool = NULL;
	m_bInitialized = false;
	m_bStartAttempted = false;
	m_bAioStarted = m_bDrebStarted = m_bMsgStarted = false;
	m_nStartedSendThreads = 0;
	m_sErrMsg[0] = 0;
}

CGateWay::~CGateWay()
{
}

bool CGateWay::Init(const char *confile)
{
	printf("%s\n", confile);
	//统一用drebapi的日志类及内存缓冲类
	m_pLog = m_pDrebapi.GetLogPoint();
	m_pMemPool = m_pDrebapi.GetBufferPool();
	if (!g_pRes.Init(confile, m_pLog))
	{
		sprintf(m_sErrMsg, "初始化配置文件[%s]出错", confile);
		return false;
	}
	//初始化 dreb连接缓冲池
	m_pSendData.m_pRes = &g_pRes;
	//drebapi初始化
	m_pDrebSpi.SetGlobalVar(&m_pSendData, &g_pAioWork); //设置参数

	m_pDrebSpi.Init(&m_pDrebapi, &g_pRes.g_pDrebRes); //回调的参数
	m_pDrebSpi.g_pGateRes = &g_pRes;

	// 修复 C10：初始化失败不能继续启动 IO，否则客户端已接入而后端不可用。
	if (!m_pDrebapi.Init(&g_pRes.g_pDrebRes, &m_pDrebSpi))
	{
		sprintf(m_sErrMsg, "总线 API 初始化失败");
		return false;
	} //总线api初始，传入回调类

	//设置IO参数
	g_pAioRun.SetParameter(&g_pAioWork, &g_pRes);

	//设置消息线程参数
	for (int i = 0; i < g_pRes.g_nMsgProcThreadNum; i++)
	{
		m_pMsgThread[i].SetGlobalVar(&g_pRes, m_pMemPool, &m_pDrebapi,&g_pAioWork, &m_pSendData);
	}
	
	g_pAioWork.SetGlobalVar(&g_pRes, this, m_pMemPool, &m_pSendData);
	for (int i = 0; i < g_pRes.g_nSendQueThreadNum + 1; i++)
	{
		m_pSendThread[i].m_nIndex = i;
		m_pSendThread[i].SetGlobalVar(&g_pRes, &m_pSendData, &g_pAioWork);
	}
	m_bDrebStarted = true; // 修复 C10：Init 已创建总线日志线程，启动失败也必须清理。
	m_bInitialized = true;
	return true;
}

bool CGateWay::Start()
{
	// 修复 C10：同一实例不重复 Start，避免失败后复用尚未重建的 AIO 连接池。
	if (!m_bInitialized || m_bStartAttempted)
	{
		sprintf(m_sErrMsg, "网关未初始化或已尝试启动，请重新创建实例");
		return false;
	}
	m_bStartAttempted = true;
	g_pRes.g_bIsExit = false;
	m_bAioStarted = true; // 即使 Start 中途失败，也需要停止它可能已创建的线程/定时器。
	if (!g_pAioRun.Start())
	{
		sprintf(m_sErrMsg, "IO 启动失败");
		Stop();
		return false;
	}
	m_bDrebStarted = true;
	if (!m_pDrebapi.Start())
	{
		sprintf(m_sErrMsg, "总线 API 启动失败");
		Stop();
		return false;
	}
    for (int i = 0; i < g_pRes.g_nMsgProcThreadNum; ++i)
    {
        if (!m_pMsgThread[i].CreateThread())
        {
            sprintf(m_sErrMsg, "消息分发线程创建失败 index[%d]", i);
            Stop();
            return false;
        }
    }

	m_bMsgStarted = true;
	for (int i = 0; i < g_pRes.g_nSendQueThreadNum + 1; ++i)
	{
		if (!m_pSendThread[i].CreateThread())
		{
			sprintf(m_sErrMsg, "发送线程创建失败 index[%d]", i);
			Stop();
			return false;
		}
		++m_nStartedSendThreads;
	}
	m_pLog->LogMp(LOG_INFO, __FILE__, __LINE__, "启动网关成功");
	return true;
}

void CGateWay::Stop()
{
	// 修复 C10：退出标志先发布，等待所有已创建线程；保持总线日志到最后，便于记录清理。
	// 标志复位后重复 Stop 安全，不 Join 未创建的线程。
	g_pRes.g_bIsExit = true;
	if (m_bAioStarted)
	{
		g_pAioRun.Stop();
		m_bAioStarted = false;
	}
	while (m_nStartedSendThreads > 0)
	{
		m_pSendThread[--m_nStartedSendThreads].Join();
	}
    for (int i = 0; i < g_pRes.g_nMsgProcThreadNum; ++i)
    {
        m_pMsgThread[i].Join();
    }
	m_bMsgStarted = false;
	if (m_bDrebStarted)
	{
		m_pDrebapi.Stop();
		m_bDrebStarted = false;
	}
}

std::string CGateWay::GetErrMsg()
{
	return m_sErrMsg;
}

void CGateWay::Monitor()
{
	if (g_pRes.g_pGateLog.IsStoped())
	{
		g_pRes.g_pGateLog.StartLog();
		m_pLog->LogMp(LOG_WARNNING, __FILE__, __LINE__, "重启CGATE日志线程");
	}
	int reqnum = 0;
    for (int i = 0; i < g_pRes.g_nMsgProcThreadNum; ++i)
    {
        if (m_pMsgThread[i].IsStoped())
        {
            m_pMsgThread[i].CreateThread();
            m_pLog->LogMp(LOG_WARNNING, __FILE__, __LINE__, "重启消息处理线程[%d]",i);
        }
		reqnum+= m_pMsgThread[i].GetQueueSize();
    }
	
	for (int i = 0; i < g_pRes.g_nSendQueThreadNum + 1; i++)
	{
		if (m_pSendThread[i].IsStoped())
		{
			m_pSendThread[i].CreateThread();
			m_pLog->LogMp(LOG_WARNNING, __FILE__, __LINE__, "重启发送客户端处理线程 %d", i);
		}
		
	}
	int total;
	int unused;
	int size;
	m_pDrebapi.GetBufferPoolInfo(total, unused, size);

	m_pLog->LogMp(LOG_PROMPT,__FILE__,__LINE__,"总线api缓存使用总共:%d 未使用:%d 大小:%d 发送队列数:%d 请求队列数:%d",
	      total,unused,	size, m_pSendData.GetSize(),reqnum);
	unsigned long long count, waitUs, maxWaitUs;
	m_pSendData.GetLatencyInfo(count, waitUs, maxWaitUs);
	m_pLog->LogMp(LOG_PROMPT, __FILE__, __LINE__,"发送队列延时 样本[%llu] 平均[%llu us] 最大[%llu us]",
	    count, count == 0 ? 0 : waitUs / count, maxWaitUs);
	unsigned int i;
	std::vector<PSOCKET_POOL_DATA> reslist;
	g_pAioWork.GetConnInfo(reslist);
	if (reslist.size() > 0)
	{
		FILE *fp = fopen("cgate_connlist.csv", "wb");
		if (fp != NULL)
		{
			char tmpchar[300];
			sprintf(tmpchar, "序号,连接索引,对方ip\n");
			fwrite(tmpchar, 1, strlen(tmpchar), fp);
			for (i = 0; i < reslist.size(); i++)
			{
				if (reslist[i]->s_hSocket != INVALID_SOCKET)
				{
					sprintf(tmpchar, "%d,%d,%s\n", i, reslist[i]->s_nIndex, inet_ntoa(reslist[i]->s_pSocketAddr.sin_addr));
					fwrite(tmpchar, 1, strlen(tmpchar), fp);
				}
			}
			fclose(fp);
			fp = NULL;
		}
	}
}
