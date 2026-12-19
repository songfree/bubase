// 连接槽位按 FREE/ALLOCATED/ACTIVE/CLOSING 管理；最终回收只入空闲链表一次，失败初始化的槽位也能归还。

// BF_AIO_Pool.cpp: implementation of the CBF_AIO_Pool class.
//
//////////////////////////////////////////////////////////////////////

#include "BF_AIO_Pool.h"
#include <new>

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CBF_AIO_Pool::CBF_AIO_Pool()
{
	m_nMaxNum = 5000; //默认最大1000
	m_nCurSocketIndex = 0;
	m_pSocketData = NULL;
	m_activeConnections.reset(new ACTIVE_CONNECTIONS());
}

CBF_AIO_Pool::~CBF_AIO_Pool()
{
	for (int i = 0; i < m_vAllSocketInfo.size(); i++)
	{
		if (m_vAllSocketInfo[i]->s_hSocket != INVALID_SOCKET)
		{
			closesocket(m_vAllSocketInfo[i]->s_hSocket);
			m_vAllSocketInfo[i]->s_hSocket = INVALID_SOCKET;
		}
		delete m_vAllSocketInfo[i];
		m_vAllSocketInfo[i] = NULL;
	}
}

void CBF_AIO_Pool::SetMaxNum(unsigned int max)
{
	CBF_PMutex guard(&m_mutex);
	m_nMaxNum = max;
}

bool CBF_AIO_Pool::Init(unsigned int num)
{
	CBF_PMutex guard(&m_mutex);
	//A03: max 是槽位总数，包含监听槽；先构造并加入 deque，再发布计数。
	const unsigned int available = m_nCurSocketIndex < m_nMaxNum ? m_nMaxNum - m_nCurSocketIndex : 0;
	const unsigned int count = num < available ? num : available;
	for (unsigned int i = 0; i < count; i++)
	{
		PSOCKET_POOL_DATA data = new (std::nothrow) SOCKET_POOL_DATA();
		if (data == NULL)
		{
			return false;
		}
		data->s_nIndex = m_nCurSocketIndex;
		ResetData(data);
		m_vAllSocketInfo.push_back(data);
		m_pFreeSocketInfo.push_back(data);
		m_nCurSocketIndex++;
	}
	return true;
}

// 先在池锁内摘下空闲槽，再释放池锁取得连接锁；初始化期间标记 ALLOCATED，IO 线程暂不处理。
PSOCKET_POOL_DATA CBF_AIO_Pool::PoolMalloc()
{
	PSOCKET_POOL_DATA data = NULL;
	{
		CBF_PMutex guard(&m_mutex);
		if (!m_pFreeSocketInfo.empty())
		{
			data = m_pFreeSocketInfo.front();
			m_pFreeSocketInfo.pop_front();
		}
		else
		{
			if (m_nCurSocketIndex >= m_nMaxNum)
			{
				return NULL;
			}
			data = new (std::nothrow) SOCKET_POOL_DATA();
			if (data == NULL)
			{
				return NULL;
			}
			data->s_nIndex = m_nCurSocketIndex;
			ResetData(data);
			m_vAllSocketInfo.push_back(data);
			m_nCurSocketIndex++;
		}
	}
	//A01/A03: 先放开池锁再取连接锁，避免与关闭的“连接锁 -> 池锁”顺序相反。
	//取出的槽已不在空闲队列，其他分配者拿不到；初始化完成前 IO 跳过 ALLOCATED。
	CBF_PMutex guard(&data->s_mutex);
	data->s_cLifeState = AIO_SLOT_ALLOCATED;
	return data;
}

void CBF_AIO_Pool::ResetData(PSOCKET_POOL_DATA pp)
{
	bzero(&(pp->s_iocp), sizeof(pp->s_iocp)); //IOCP重叠结构
	pp->s_bEpollWrite = false;
	pp->s_cLifeState = AIO_SLOT_FREE; //A01: 只有回调和队列处理完成后才能进入空闲态。
	pp->s_hSocket = INVALID_SOCKET; //SOCKET连接
	bzero(&(pp->s_pSocketAddr), sizeof(SOCKADDR_IN)); //对方的地址或连接过来的地址
	pp->s_nTimestamp = 0; //连接时间戳(秒) 应用发送数据时要和此进行比较，如果不相等则表明连接不是原连接
	pp->s_nReadTime = 0; //最后读到数据时间(秒)  AIO设置
	pp->s_nWriteTime = 0; //最后发送数据时间(秒)  AIO设置
	pp->s_pSendData = NULL; //IOCP用的发送指针
	//	pp->s_pSendQueue.clear();               //发送队列 epoll和select使用，先发送，不成功则放入队列
	pp->s_pIoBuffer =
	    pp->s_sRealBuffer; //IO操作缓冲指针  指明IO操作存放地的指针  s_pIoBuffer=s_sRealBuffer+s_nRealBufferLen
	pp->s_nIoBufferLen = 0; //iocp操作收到的数据长度
	pp->s_nRealBufferLen = 0; //收到放在实际的数据缓冲中的数据长度

	//20151119修改当关闭时IOCP置为op_accept状态
	pp->s_cOperType = OP_ACCEPT; // IOCP操作类型

	// #define     OP_NONE       0   //什么都不用做        连接未使用时的类型
	// #define     OP_READ       1   //读                  连接正常时的操作
	// #define     OP_WRITE      2   //写
	// #define     OP_ACCEPT     3   //接收连接            刚收到的连接就是此种类型
	// #define     OP_CONNECT    4   //主动连接别的服务    此连接是主动连接出去的
	// #define     OP_LISTEN     5   //侦听连接            此连接是侦听的
	pp->s_cSocketType = SOCK_UNKNOW; //SOCKET连接类型   由应用具体定义
	// #define     SOCK_UNKNOW     0                //未知  accept后是此类型，由应用置s_nSocketStatus为读后接收数据然后检查是何种类型并重置此类型
	// #define     SOCK_CLIENT     1                //普通客户端
	// #define     SOCK_SERVER     2                //注册的服务端
	// #define     SOCK_TONODE     3                //连接到别的节点连接
	// #define     SOCK_FROMNODE   4                //从别的节点连过来的，对应的为SOCK_TONODE
	// #define     SOCK_TOVC       5                //虚拟通道 主动连接出去的VC
	// #define     SOCK_FROMVC     6                //虚拟通道 别的节点连过来的
	pp->s_cSocketStatus = SOCKSTATUS_UNKNOW; //连接状态 AIO EPOLL及select模型根据此状态进行检查 IOCP不用
	// #define     SOCKSTATUS_RW         0                //0可读可写
	// #define     SOCKSTATUS_R          1                //1需要检查读
	// #define     SOCKSTATUS_W          2                //2需要检查写
	// #define     SOCKSTATUS_C          3                //3需要检写连接是否正常
	// #define     SOCKSTATUS_UNKNOW     4                //4什么都不用做
	pp->s_cHBFlag = HEARTBEAT_RECV; //心跳标志 0无心跳   1针对接收发心跳  2针对发送发心跳
	// #define     HEARTBEAT_NONE        0                //0无心跳
	// #define     HEARTBEAT_RECV        1                //1针对接收发心跳
	// #define     HEARTBEAT_SEND        2                //2针对发送发心跳
	pp->s_nHBTime =
	    10; //心跳时间(秒)  当s_cHBFlag为1时此连接在此时间没有接收数据就发心跳 当s_cHBFlag为2时此连接在此时间没有发送数据就发心跳
	pp->s_nHBCloseTime = 20; // (秒)当此连接发送心跳后，在此时间内没有收到这个连接的数据就关闭
	pp->s_nCloseTime = 5; //(秒)当此连接accept上来后，在此时间内没有收到这个连接的数据就关闭
	pp->s_nPingTime = 0; //(秒)最后发送PING数据时间(秒) 控制不要重复发心跳

	pp->s_nVer = 1; //连接版本  由应用具体定义
	pp->s_nDestIndex =
	    0; //目的索引  当s_nSocketType为SOCK_TOVC或SOCK_FROMVC时，相当于两个连接是直通的，这里要填直通的连接索引
	pp->ptr = NULL; //自定义的结构指针，方便扩展
	pp->s_cCheckFlag = 0;
	bzero(pp->s_sSessionKey, sizeof(pp->s_sSessionKey));
	//清空发送队列
	pp->s_pSendQueue.clear();
	pp->s_pQuoteSendQueue.clear();
	pp->s_nSendQueueFlag = 0; //无部分数据发送
}

// 先取连接锁再取池锁；非 FREE 槽只回收一次，也允许归还尚未建立 socket 的 ALLOCATED 槽。
void CBF_AIO_Pool::CloseFree(PSOCKET_POOL_DATA pp)
{
	if (pp == NULL)
	{
		return;
	}
	CBF_PMutex connectionGuard(&pp->s_mutex);
	SetConnectionActive(pp, false);
	CBF_PMutex poolGuard(&m_mutex);
	if (pp->s_cLifeState == AIO_SLOT_FREE)
	{
		return;
	}
	if (pp->s_hSocket != INVALID_SOCKET)
	{
		closesocket(pp->s_hSocket);
	}
	//A01: ALLOCATED 的失败初始化也要能归还；同一个槽只入空闲队列一次。
	ResetData(pp);
	m_pFreeSocketInfo.push_back(pp);
}
void CBF_AIO_Pool::PoolInfo(int &total, int &unused)
{
	CBF_PMutex mux(&m_mutex);
	total = m_vAllSocketInfo.size();
	unused = m_pFreeSocketInfo.size();
}
int CBF_AIO_Pool::GetConnInfo(std::vector<PSOCKET_POOL_DATA> &connlist)
{
	std::deque<PSOCKET_POOL_DATA> slots;
	{
		//CBF_PMutex guard(&m_mutex);
		slots = m_vAllSocketInfo;
	}
	//A03: 不在持有池锁时等待连接锁；槽对象本身到池析构前始终有效。
	for (unsigned int i = 0; i < slots.size(); i++)
	{
		CBF_PMutex guard(&slots[i]->s_mutex);
		if (slots[i]->s_cLifeState == AIO_SLOT_ACTIVE && slots[i]->s_hSocket != INVALID_SOCKET)
		{
			connlist.push_back(slots[i]);
		}
	}
	return (int)connlist.size();
}

PSOCKET_POOL_DATA CBF_AIO_Pool::GetDataByIndex(unsigned int index)
{
	// 查询和扩容时的 push_back 使用同一把池锁，避免容器扩容与并发读取发生竞争。
	// 返回后池锁已释放；槽位地址保持稳定，调用方再持连接锁校验状态及时间戳。
	CBF_PMutex guard(&m_mutex);
	if (index >= m_vAllSocketInfo.size())
	{
		return NULL;
	}
	return m_vAllSocketInfo[index];
}

CBF_AIO_Pool::ACTIVE_CONNECTION_SNAPSHOT CBF_AIO_Pool::GetActiveConnections() const
{
	// 兼容性修正：部分旧标准库没有 shared_ptr 的 atomic_load/store 重载。
	// 专用短锁内只复制 shared_ptr、增加引用计数；返回后列表遍历不持有此锁。
	// 列表发布后不再修改，旧快照在最后一个读者离开后自动销毁。
	// 槽位对象本身直到连接池析构才删除，读者仍须持连接锁检查是否已关闭或复用。
	CBF_PMutex guard(&m_activeSnapshotMutex);
	return m_activeConnections;
}

void CBF_AIO_Pool::SetConnectionActive(PSOCKET_POOL_DATA info, bool active)
{
	// 调用方已持连接锁；此锁只串行化低频连接变化，不出现在广播逐槽位路径中。
	CBF_PMutex guard(&m_activeMutex);
	ACTIVE_CONNECTION_SNAPSHOT current = GetActiveConnections();
	ACTIVE_CONNECTIONS::const_iterator found = std::lower_bound(current->begin(), current->end(), info,
	    [](PSOCKET_POOL_DATA left, PSOCKET_POOL_DATA right) { return left->s_nIndex < right->s_nIndex; });
	const bool exists = found != current->end() && (*found)->s_nIndex == info->s_nIndex;
	if (exists == active)
	{
		return;
	}
	std::shared_ptr<ACTIVE_CONNECTIONS> updated(new ACTIVE_CONNECTIONS(*current));
	const size_t position = found - current->begin();
	if (active)
	{
		updated->insert(updated->begin() + position, info);
	}
	else
	{
		updated->erase(updated->begin() + position);
	}
	ACTIVE_CONNECTION_SNAPSHOT published = updated;
	{
		// 列表复制及插入/删除已在短锁外完成；这里只交换快照所有权。
		// 换下的旧快照在离开短锁后释放，广播读取不会等待列表复制或析构。
		CBF_PMutex snapshotGuard(&m_activeSnapshotMutex);
		m_activeConnections.swap(published);
	}
}
