// 【模块职责与阅读入口】
// 本文件实现 DREB 总线节点之间的 V2 级联协议，包含两条相互配合的流程：
//   控制流程：发布本地邻居/服务 -> 分片同步 -> 保存各源节点快照 -> 建图及服务投影。
//   业务流程：根据拓扑选首跳 -> 将完整路径写入外层前缀 -> 中继沿路径转发到目标。
// 客户端与服务进程仍使用原 DREB 报文；V2 前缀只出现在协商成功的总线连接上。
//
// 与同目录代码的关系：
//   BFDreb.cpp：启动时 ReserveEpoch/Init，并按 Message 的大小初始化消息池。
//   GlobalVar.cpp：读取级联模式与跳数配置；启用 V2 时要求 muthread=0。
//   PoolModule.cpp、MsgProcThread.cpp：事件循环调用 CascadeTick，收集本地服务并 Publish。
//   MsgProcThread.cpp：收发/泛洪状态，处理缺失快照回拉，将远端服务投影到 ServiceTbl。
//   MemDB.cpp：SelectForwardRoute 调用 SelectPath，确定本次业务发送使用的首跳连接。
//   SocketInfo.cpp：Decode/Encode 对接实际网络收发，PrepareV2 固定路径或推进路径游标。
//
// 三个不同的“版本”不要混淆：
//   epoch：持久化的启动代次；seq/sequence：同一次启动内递增的源快照序号。
//   m_nGeneration：仅供本进程检测目录变化，驱动服务投影更新，不在网络上传输。
// 时间 now/issued 使用秒级 Unix 时间；本机续租更新 issued，中继转发必须保留源 issued。
// 所有 Engine 状态由同一事件循环串行访问，内部没有互斥锁；启动代次更新由进程入口的单实例锁保护。
// V2 仅封装总线级连链路。注册目录与业务转发都由现有单线程事件循环驱动；Engine 不提供跨线程同步。
// 线格式与原总线统一采用固定小端，按字段编解码，不能直接发送本文件中的 C++ 结构体。

// Bus-only V2 protocol. Does not change any public DREB/API structure.
#ifndef DREB_CASCADE_V2_H
#define DREB_CASCADE_V2_H

#include "BF_BufferPool.h"
#include "DrebPubDefine.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <deque>
#include <limits>
#include <map>
#include <set>
#include <stdint.h>
#include <vector>

#ifndef _WINDOWS
#include <fcntl.h>
#include <unistd.h>
#endif

namespace drebv2
{
// Node 是总线实例的组合标识：高位存公共节点号，低 8 位存节点私有号。
typedef uint32_t Node;

// 节点身份由公共 nodeid 与私有号共同组成；同组两台 DREB 的私有号必须不同。
// 这里只拼接标识、不校验范围；调用者应使用已验证的配置或再调用 ValidNode。
inline Node Id(unsigned int node, unsigned int priv)
{
	return (node << 8) | (priv & 255);
}

// 允许公共节点号 1..65534、私有号 1..254；0 和边界保留值不能进入级联路径。
inline bool ValidNode(Node n)
{
	return (n >> 8) > 0 && (n >> 8) < 65535 && (n & 255) > 0 && (n & 255) < 255;
}

// 以下长度均以字节计，LEASE/REFRESH 以秒计；路径限制统计节点数而不是边数。
enum
{
	PATH_LIMIT = 64, // 完整路径最多 64 个节点，即最多 63 跳。
	FIXED = 20, // V2 外层固定头长度，不含变长路径与内层 DREB 帧。
	PREFIX = FIXED + PATH_LIMIT * 4, // 外层前缀的最大长度：20 + 64 * 4 = 276。
	MAX_WIRE = DREBBUFSIZE + PREFIX, // 单个外层帧上限：原 DREB 帧上限加最大前缀。
	LEASE = 60, // 源记录从 issued 起有效 60 秒。
	REFRESH = 15, // 本地内容不变时，每隔 15 秒也发布一次新版本续租。
	MAX_RECORD = 8 * 1024 * 1024, // 单个源节点完整快照的接收上限为 8 MiB。
	MAX_NODES = 4096, // 限制版本水位、待组装源数量和目标路径缓存规模。
	MAX_MEMORY = 64 * 1024 * 1024, // 接收快照时采用的内容字节预算为 64 MiB，口径见 Memory。
	DATA = 0, // 业务帧：外层携带从入口到目标的完整简单路径。
	STATE = 1, // 状态同步帧：相邻总线之间传递源快照或全量回拉请求。
	LINK = 2, // 链路控制帧：相邻总线之间的控制交互。
	FRAGMENT = 36 // 状态分片头长度，布局见 Receive；不包含分片内容。
};

// 固定小端与宿主字节序互转；字节翻转是对称操作，收发共用此函数。
// 已知平台在编译期选择：小端无须转换，AIX 等大端平台才翻转当前整数。
// 其他平台只在首次调用时探测主机字节序，之后复用结果。
// 传入的是已复制到本地变量中的 32/64 位整数，不直接修改接收缓冲区。
inline void Endian2Little(void *pData, size_t nSize)
{
#if defined(_WINDOWS) || defined(_WIN32) ||                                                                            \
    (defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
	(void)pData;
	(void)nSize;
#elif defined(AIX) || defined(_AIX) ||                                                                                 \
    (defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
	unsigned char *pBytes = static_cast<unsigned char *>(pData);
	std::reverse(pBytes, pBytes + nSize);
#else
	static const uint32_t nEndian = 1;
	static const bool bIsBigEndian = reinterpret_cast<const unsigned char *>(&nEndian)[0] == 0;
	if (bIsBigEndian)
	{
		unsigned char *pBytes = static_cast<unsigned char *>(pData);
		std::reverse(pBytes, pBytes + nSize);
	}
#endif
}

// 从小端线格式读取 32 位整数；memcpy 支持未对齐地址，调用方保证至少有 4 字节。
inline uint32_t Get32(const unsigned char *p)
{
	uint32_t nValue;
	memcpy(&nValue, p, sizeof(nValue));
	Endian2Little(&nValue, sizeof(nValue));
	return nValue;
}

// 按原总线的小端格式写入 32 位整数；小端主机只需复制，大端主机先翻转局部副本。
inline void Put32(unsigned char *p, uint32_t nValue)
{
	Endian2Little(&nValue, sizeof(nValue));
	memcpy(p, &nValue, sizeof(nValue));
}

// 64 位线上整数采用同样的小端规则，直接复制完整整数，不再拆成两个 32 位字段。
inline uint64_t Get64(const unsigned char *p)
{
	uint64_t nValue;
	memcpy(&nValue, p, sizeof(nValue));
	Endian2Little(&nValue, sizeof(nValue));
	return nValue;
}

// 与 Get64 对称，调用方须提供至少 8 字节可写空间。
inline void Put64(unsigned char *p, uint64_t nValue)
{
	Endian2Little(&nValue, sizeof(nValue));
	memcpy(p, &nValue, sizeof(nValue));
}

// epoch 持久化文件保持既有的 8 字节大端格式，与线上小端编码分开处理。
inline uint64_t GetEpoch64(const unsigned char *p)
{
	uint64_t x = 0;
	for (unsigned i = 0; i < 8; ++i)
		x = (x << 8) | p[i];
	return x;
}

inline void PutEpoch64(unsigned char *p, uint64_t x)
{
	for (unsigned i = 0; i < 8; ++i)
		p[i] = static_cast<unsigned char>(x >> ((7 - i) * 8));
}

// 32 位 FNV-1a 摘要，unsigned 运算按模 2^32 回绕。
// 外层前缀校验和快照内容摘要共用此函数；摘要不包含长度之外的内存，也不提供身份认证。
inline uint32_t Hash(const unsigned char *p, size_t n)
{
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < n; ++i)
		h = (h ^ p[i]) * 16777619u;
	return h;
}

// 内部扩展：nPath 是完整无重复节点序列，cNodePos 是接收此帧的节点位置。
// sWire 只缓存级连前缀；客户端/服务端业务帧不包含此扩展。
struct Meta
{
	unsigned char cKind; // 帧类型，取值 DATA/STATE/LINK。
	unsigned char cNodeCount; // nPath 中的有效节点数。
	// 零起算的接收节点下标；A->B->C 发往 B 时为 1，B 发往 C 时为 2。
	unsigned char cNodePos;
	unsigned char cReserved; // 本地保留字段，重置为 0，不占独立线上字段。
	Node nPath[PATH_LIMIT]; // 源路由完整序列，只有 [0, cNodeCount) 有效。
	uint32_t nPrefixLen; // 当前有效前缀长度；0 表示尚未封装或不使用 V2。
	unsigned char sWire[PREFIX]; // 编码后的外层前缀缓存，不保存原 DREB 头和业务载荷。
};

// 消息池实际分配此类型，sMsg 位于首部；Ext 仅适用于来自同规格消息池的消息。
struct Message
{
	S_DREB_RSMSG sMsg;
	Meta sMeta;
};

// 取得消息块末尾的进程内元数据；p 必须非空且实际属于 Message 大小的池块。
// 普通栈上 S_DREB_RSMSG 或按旧结构大小分配的对象不能传给此函数，否则会越界。
inline Meta &Ext(S_DREB_RSMSG *p)
{
	return reinterpret_cast<Message *>(p)->sMeta;
}

// 只重置元数据的有效字段，避免每条小报文清零整个最大报文块。
// 调用方仍须初始化自己使用的队列头、业务头和有效载荷。
inline S_DREB_RSMSG *Alloc(CBF_BufferPool *pool)
{
	// 返回的仍是兼容旧收发接口的 sMsg 指针；使用完后由原消息池 PoolFree 回收。
	S_DREB_RSMSG *p = (S_DREB_RSMSG *)pool->PoolMalloc();
	if (p)
	{
		Meta &m = Ext(p);
		// cNodeCount/nPrefixLen 清零后，旧池块中残留的 nPath/sWire 不再有效，无须整块清零。
		m.cKind = DATA;
		m.cNodeCount = 0;
		m.cNodePos = 0;
		m.cReserved = 0;
		m.nPrefixLen = 0;
	}
	return p;
}

// 防环前提：路径内每个节点合法且只出现一次，游标处于接收节点位置。
inline bool Simple(const Meta &m)
{
	// 上线帧至少包含发送方与接收方，cNodePos=0 仅可作为发送前的临时状态。
	if (m.cNodeCount < 2 || m.cNodeCount > PATH_LIMIT || !m.cNodePos || m.cNodePos >= m.cNodeCount || m.cKind > LINK)
		return false;
	// 最多 64 个节点，使用有界的 O(cNodeCount^2) 检查拒绝重复节点，建立源路由防环前提。
	for (unsigned i = 0; i < m.cNodeCount; ++i)
	{
		if (!ValidNode(m.nPath[i]))
			return false;
		for (unsigned j = 0; j < i; ++j)
			if (m.nPath[i] == m.nPath[j])
				return false;
	}
	return true;
}

// 级连前缀与原总线一样采用固定小端，长度使用 32 位；原始 DREB 帧作为完整 body。
// 校验值只覆盖前缀，用于检测格式损坏，不提供密码学认证。
// 外层线格式（偏移均从前缀首字节算起，多字节整数采用小端）：
//   [0..3]   魔数 "DRB2"；[4..7] 整个外层帧长度 = 前缀长度 + body。
//   [8]      协议版本 2；[9] 帧类型；[10] 路径节点数；[11] 接收位置 cNodePos。
//   [12..15] body 长度；[16..19] 前缀摘要；[20..] 每个节点占 4 字节的路径。
// 紧随前缀的 body 是“原 DREB_HEAD + 原业务载荷”，不是仅指 message.buffer。
// 本函数只填写 m.sWire/m.nPrefixLen；SocketInfo.cpp 负责把前缀与 body 一起发送。
inline bool Encode(Meta &m, uint32_t body)
{
	if (!Simple(m) || body < DREBHEADLEN || body > DREBBUFSIZE)
		return false;
	m.nPrefixLen = FIXED + 4 * m.cNodeCount;
	unsigned char *p = m.sWire;
	memcpy(p, "DRB2", 4);
	Put32(p + 4, m.nPrefixLen + body);
	p[8] = 2;
	p[9] = m.cKind;
	p[10] = m.cNodeCount;
	p[11] = m.cNodePos;
	Put32(p + 12, body);
	// 计算摘要时摘要字段自身置零，接收方必须使用同一规则复算。
	Put32(p + 16, 0);
	for (unsigned i = 0; i < m.cNodeCount; ++i)
		Put32(p + FIXED + i * 4, m.nPath[i]);
	Put32(p + 16, Hash(p, m.nPrefixLen));
	return true;
}

// 0: incomplete, -1: invalid, positive: complete frame size. Never narrows a sWire length.
// 返回 0 表示尚未收齐，-1 表示格式非法，正数表示完整外层帧字节数。
// 先检查声明长度和路径，再等待 body，避免窄化长度或超限缓存。
// p/n 是 TCP 接收缓冲区及已收到的字节数，允许半包，也允许后面粘连其他帧。
// 只有返回正数时才可消费一帧并使用解析结果；返回 0 时 m/body 也可能已被部分更新。
// 这里只验证外层；接收方/上一跳身份及内层 nLen 一致性由 SocketInfo::GetRecvData 校验。
inline int Decode(const unsigned char *p, size_t n, Meta &m, uint32_t &body)
{
	if (n < FIXED)
		return 0;
	if (memcmp(p, "DRB2", 4) || p[8] != 2 || p[9] > LINK || p[10] < 2 || p[10] > PATH_LIMIT)
		return -1;
	// 先在 32 位无符号类型中核对长度，不能提前缩窄为内层头的 16 位载荷长度。
	uint32_t prefix = FIXED + 4 * p[10];
	uint32_t total = Get32(p + 4);
	body = Get32(p + 12);
	if (body < DREBHEADLEN || body > DREBBUFSIZE || total != prefix + body || total > MAX_WIRE)
		return -1;
	if (n < prefix)
		return 0;
	m.cReserved = 0;
	m.cKind = p[9];
	m.cNodeCount = p[10];
	m.cNodePos = p[11];
	m.nPrefixLen = prefix;
	// 在副本中将摘要清零后校验，不修改 TCP 接收缓冲区；发出前 Encode 会重新生成摘要。
	memcpy(m.sWire, p, prefix);
	uint32_t h = Get32(p + 16);
	Put32(m.sWire + 16, 0);
	if (Hash(m.sWire, prefix) != h)
		return -1;
	for (unsigned i = 0; i < m.cNodeCount; ++i)
		m.nPath[i] = Get32(p + FIXED + i * 4);
	// 状态和链路控制只允许 [本跳发送者, 本跳接收者]；跨多跳传播状态由逐邻居泛洪完成。
	if (!Simple(m) || (m.cKind != DATA && (m.cNodeCount != 2 || m.cNodePos != 1)))
		return -1;
	// n 可以大于 total；此处只返回首帧长度，后续粘包留给下一轮解析。
	return n < total ? 0 : int(total);
}

// 一项可发布服务功能：(服务主号 server, 服务实例私有号 priv, 功能号 function)。
// 所属总线节点由外层 Record.nOriginNode 给出，不重复写入每一个 Service。
struct Service
{
	uint32_t nSvrMainId; // 服务主号。
	uint32_t nSvrPrivateId; // 服务实例私有号。
	uint32_t nFuncNo; // 功能号。

	// 按主号、私有号、功能号依次排序，使相同服务实例相邻，便于去重及分组压缩。
	bool operator<(const Service &b) const
	{
		if (nSvrMainId != b.nSvrMainId)
			return nSvrMainId < b.nSvrMainId;
		if (nSvrPrivateId != b.nSvrPrivateId)
			return nSvrPrivateId < b.nSvrPrivateId;
		return nFuncNo < b.nFuncNo;
	}

	// 三元组相等才是同一服务功能，用于去重以及判断服务集合是否变化。
	bool operator==(const Service &b) const
	{
		return nSvrMainId == b.nSvrMainId && nSvrPrivateId == b.nSvrPrivateId && nFuncNo == b.nFuncNo;
	}
};

// 每个源节点发布自己的邻居和服务集合；中继保留 origin/epoch/seq/issued，不能重新签发租期。
struct Record
{
	Node nOriginNode = 0; // 快照真正的发布源，逐跳转发时保持不变。
	uint64_t nEpoch = 0; // 源节点的启动代次。
	uint64_t nSequence = 0; // 同一启动代次内的快照序号。
	uint32_t nIssuedTime = 0; // 源签发时间，单位为秒。
	uint32_t nContentHash = 0; // vBytes 的摘要，不包含版本和签发时间。
	std::vector<Node> vNeighbors; // 源节点声明的直连 V2 邻居集合。
	std::vector<Service> vServices; // 该源节点拥有的服务功能，规范形式为排序且无重复。
	std::vector<unsigned char> vBytes; // 邻居与服务的规范编码，作为完整分片传输的内容。

	// 允许源时钟最多领先本机 5 秒，但租约仍从源 issued 起算；到期时刻本身已失效。
	// nIssuedTime 扩为 64 位后再加 LEASE，避免这一步在 32 位无符号加法中回绕。
	bool Live(uint32_t now) const
	{
		return nIssuedTime <= now + 5 && uint64_t(nIssuedTime) + LEASE > now;
	}
};

// 同一源节点按 (epoch, seq) 比较新旧；epoch 跨进程重启递增，seq 在本次启动内递增。
struct Version
{
	uint64_t nEpoch = 0;
	uint64_t nSequence = 0;

	// 按字典序比较：新启动代次的记录优先于旧代次，不能仅比较 seq 或签发时间。
	bool operator<(const Version &b) const
	{
		return nEpoch < b.nEpoch || (nEpoch == b.nEpoch && nSequence < b.nSequence);
	}
};

// 按源节点缓存同一版本的顺序分片；不同 TCP 邻居可补齐相同内容，但不能混合不同版本。
struct Pending
{
	Version sVersion; // 当前正在组装的源版本，每个源最多保存一个待组装版本。
	uint32_t nTotalLen = 0; // 完整快照内容的字节数。
	uint32_t nContentHash = 0; // 完整内容摘要，各片一致。
	uint32_t nIssuedTime = 0; // 源签发时间，各片一致。
	std::vector<unsigned char> vBytes; // 已经连续收到的前缀；vBytes.size() 就是下一片应有的 offset。
};

// 一条候选源路由，首跳是本机真实连接，vNodes 同时包含本机与目标节点。
struct Route
{
	int nIndex = -1; // SocketMgr 中的首跳连接索引；-1 表示无有效首跳。
	std::vector<Node> vNodes; // 如 [A, B, C] 表示从本地 A 经 B 到 C，共 2 跳。
};

// 同一目标的多首跳候选集合，每个首跳连接最多缓存一条最短路径。
struct RouteSet
{
	std::vector<Route> vRoutes; // 先按节点数升序，再按首跳索引升序排列。
	size_t nCursor = 0; // 仅在主动选路时推进，轮询当前可用的同长度最短候选。
};

// Single-threaded link state directory. Relays preserve origin epoch/sequence/issued time.
// Engine 只维护协议状态与计算路径，不持有 socket，不主动发送消息，也不直接操作服务表。
// 外部通过返回值决定泛洪/回拉，通过 m_nGeneration 与投影标记决定更新哪些服务表记录。
// m_mapPeers 是真实连接事实，m_mapRecords 是各源声明；两者共同决定可用拓扑，不能互相替代。
class Engine
{
public:
	Node m_nLocalNode = 0; // 本机总线实例标识，Init 前为 0。
	// m_nEpoch/m_nSequence 属于本机源版本；m_nGeneration 是本进程目录变更计数。
	uint64_t m_nEpoch = 0;
	uint64_t m_nSequence = 0;
	uint64_t m_nGeneration = 0;
	unsigned m_nMaxPathNodes = PATH_LIMIT; // 实际允许的路径节点数，在 Init 中截断到 [2, PATH_LIMIT]。
	std::map<int, Node> m_mapPeers; // 真实 V2 直连连接：socket 索引 -> 对端节点；同一节点可有多连接。
	std::map<Node, Record> m_mapRecords; // 源节点 -> 已完整验证的最新快照；本机记录也在其中。
	std::map<Node, Version> m_mapWatermarks; // 源节点 -> 已接受版本水位；过期清理时保留，用于拒绝旧版本。
	std::map<Node, Pending> m_mapPending; // 源节点 -> 未完成快照，按源聚合而非按来路连接聚合。
	std::map<Node, RouteSet> m_mapRouteCache; // 目标节点 -> 多首跳路径缓存，包括不可达目标的空集合。
	std::map<Node, std::vector<Node>> m_mapGraph; // 经过双向邻接与租约校验的拓扑邻接表。
	bool m_bTopologyDirty = true; // 拓扑需重建；服务功能或纯租约变化通常无需重建。
	bool m_bProjectionAll = true; // 下一次服务投影需检查全部远端源。
	// m_setProjectionOrigins 记录内容变化的源；m_setLeaseOrigins 记录只需刷新时间或同时需重建的源。
	std::set<Node> m_setProjectionOrigins;
	std::set<Node> m_setLeaseOrigins;
	uint32_t m_nLastPublishTime = 0; // 最近本机发布时间，单位为秒。
	uint32_t m_nLastExpireTime = 0; // 最近一次过期扫描时间，单位为秒。
	bool m_bLastContentChanged = false; // 最近 Publish 是否改变内容；调用方据此选择完整发布或精简续租。

	// 调用方须先取得 dreb.cpp 中的单实例锁，并持有到进程退出；这里不再单独加锁。
	// 读取并递增持久化 epoch，再原子替换数据文件。
	// 写盘/同步失败即失败，不能用时钟或随机值替代单调启动代次，否则旧目录可能被当成新目录。
	// 启动流程调用一次：file 是保存 8 字节大端 epoch 的持久化文件路径。
	// 不存在时从 0 递增到 1；已存在时必须恰好 8 字节，长度错误、读写失败或计数耗尽均失败。
	// 写 file.tmp 并刷盘、替换 file，使成功启动后的代次跨重启递增。
	// 不同运行目录的实例不能共用同一个 epoch 文件，配置 cascadeepochfile 时须保证各实例独立。
	// false 表示不能按本次代次继续启动；即使 m_nEpoch 已赋值，也不能据此调用 Init。
	bool ReserveEpoch(const std::string &file)
	{
		// 多读 1 字节用于发现文件过长；零初始化让“首次创建”自然得到旧值 0。
		unsigned char b[9] = {};
#ifdef _WINDOWS
		HANDLE input =
		    CreateFileA(file.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (input != INVALID_HANDLE_VALUE)
		{
			DWORD n = 0;
			bool ok = ReadFile(input, b, sizeof(b), &n, NULL) != 0 && n == 8;
			CloseHandle(input);
			if (!ok)
				return false;
		}
		else if (GetLastError() != ERROR_FILE_NOT_FOUND)
			return false;
		uint64_t old = GetEpoch64(b);
		if (old == (std::numeric_limits<uint64_t>::max)())
			return false;
		m_nEpoch = old + 1;
		PutEpoch64(b, m_nEpoch);
		const std::string temporary = file + ".tmp";
		// 写穿临时文件并 FlushFileBuffers，再以替换和写穿选项提交数据文件。
		HANDLE output = CreateFileA(temporary.c_str(),
		                            GENERIC_WRITE,
		                            0,
		                            NULL,
		                            CREATE_ALWAYS,
		                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
		                            NULL);
		if (output == INVALID_HANDLE_VALUE)
			return false;
		DWORD n = 0;
		bool ok = WriteFile(output, b, 8, &n, NULL) != 0 && n == 8 && FlushFileBuffers(output) != 0;
		CloseHandle(output);
		return ok &&
		       MoveFileExA(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
		int input = open(file.c_str(), O_RDONLY);
		if (input >= 0)
		{
			int n = read(input, b, sizeof(b));
			close(input);
			if (n != 8)
				return false;
		}
		else if (errno != ENOENT)
			return false;
		uint64_t old = GetEpoch64(b);
		if (old == (std::numeric_limits<uint64_t>::max)())
			return false;
		m_nEpoch = old + 1;
		PutEpoch64(b, m_nEpoch);
		const std::string temporary = file + ".tmp";
		int output = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (output < 0)
			return false;
		// fsync 保证临时文件内容落盘，rename 在同目录内提交替换。
		bool ok = write(output, b, 8) == 8 && fsync(output) == 0;
		close(output);
		if (!ok || rename(temporary.c_str(), file.c_str()))
			return false;
		// 还需 fsync 父目录以提交文件名替换；仅同步文件内容不足以完成目录项持久化。
		size_t slash = file.find_last_of('/');
		std::string parent = slash == std::string::npos ? "." : file.substr(0, slash);
		int directory = open(parent.c_str(), O_RDONLY | O_DIRECTORY);
		if (directory < 0)
			return false;
		ok = fsync(directory) == 0;
		close(directory);
		return ok;
#endif
	}

	// 设置本机标识、已预留的启动代次与路径上限；调用方传入的 limit 是节点数。
	// BFDreb.cpp 用配置最大跳数加 1 作为 limit；这里最少容纳一次直连的两个节点。
	// 此函数不清理已有容器或计数，设计用于新建 Engine 的启动初始化。
	void Init(Node id, uint64_t boot, unsigned limit = PATH_LIMIT)
	{
		m_nLocalNode = id;
		m_nEpoch = boot;
		m_nMaxPathNodes = (std::min)(unsigned(PATH_LIMIT), (std::max)(2u, limit));
	}

	// 拓扑变化同时使路径缓存和全部服务投影失效；仅续租不走此全量重建路径。
	// 拓扑变化可能影响任意目标的可达性/跳数，因此清空全部路径并要求全量检查服务投影。
	void Invalidate()
	{
		m_bTopologyDirty = true;
		m_bProjectionAll = true;
		m_mapRouteCache.clear();
		++m_nGeneration;
	}

	// 登记已完成 V2 协商的真实连接；index 为 SocketMgr 下标，node 为对端组合标识。
	// true 表示连接映射改变，false 表示无变化或被拒绝；此函数不直接发布本机新快照。
	// 最多登记 256 个连接，同一对端的多条连接在 Publish 时会合并成一个邻居标识。
	bool Peer(int index, Node node)
	{
		auto p = m_mapPeers.find(index);
		if (p != m_mapPeers.end() && p->second == node)
			return false;
		if (!ValidNode(node) || node == m_nLocalNode || m_mapPeers.size() >= 256)
			return false;
		m_mapPeers[index] = node;

		Invalidate();
		return true;
	}

	// 断开连接时删除首跳映射并使拓扑失效；远端源快照仍由租约决定何时删除。
	bool Remove(int index)
	{
		if (!m_mapPeers.erase(index))
			return false;

		Invalidate();
		return true;
	}

	// 查询到指定直连节点的首个连接索引；按 map 的索引顺序返回，未找到则为 -1。
	int Index(Node node) const
	{
		for (auto &p : m_mapPeers)
			if (p.second == node)
				return p.first;
		return -1;
	}

	// 接收预算的保守估算：已提交记录按 vBytes.size() 计，未完成记录按声明 nTotalLen 计。
	// 不统计 STL 节点、解析后的 vServices/vNeighbors、路径缓存等开销，因而不是进程总内存。
	size_t Memory() const
	{
		size_t n = 0;
		for (auto &p : m_mapRecords)
			n += p.second.vBytes.size();
		for (auto &p : m_mapPending)
			n += p.second.nTotalLen;
		return n;
	}

	// 完整记录按服务实例分组存储功能号；检查总量、排序和重复项，验证成功后才能发布到目录。
	// 完整快照内容布局（均为小端 32 位字段）：
	//   nn | ns | neighbor[0..nn) | 若干服务分组。
	//   每组：server | priv | count | function[0..count)。
	// nn 是邻居数，ns 是展开后的服务功能总数，不是分组数；各组按三元组顺序连接。
	// r.nOriginNode/vBytes 应由调用方先填好，vNeighbors/vServices 应为空；向两容器追加。
	// 失败时可能留下部分解析结果，调用方必须丢弃该临时 Record，不能提交或原样重试。
	bool Parse(Record &r)
	{
		if (r.vBytes.size() < 8)
			return false;
		const unsigned char *b = r.vBytes.data();
		uint32_t nn = Get32(b);
		uint32_t ns = Get32(b + 4);
		// 使用 64 位长度表达式核对邻居段边界，避免先做窄整数乘加后才检查。
		if (nn > 256 || ns > 500000 || 8ull + 4ull * nn > r.vBytes.size())
			return false;
		std::set<Node> seen;
		for (uint32_t i = 0; i < nn; ++i)
		{
			Node v = Get32(b + 8 + 4 * i);
			// 不允许无效节点、自邻接或重复邻居；不要求收到的邻居列表本身有序。
			if (!ValidNode(v) || v == r.nOriginNode || !seen.insert(v).second)
				return false;
			r.vNeighbors.push_back(v);
		}
		size_t offset = 8 + 4 * nn;
		while (offset < r.vBytes.size())
		{
			if (r.vBytes.size() - offset < 12)
				return false;
			uint32_t server = Get32(b + offset);
			uint32_t priv = Get32(b + offset + 4);
			uint32_t count = Get32(b + offset + 8);
			offset += 12;
			// 服务主号非零，私有号允许 0..254；组内功能数不能为零或超过尚未解析的总数。
			if (!server || priv > 254 || !count || count > ns - r.vServices.size() ||
			    4ull * count > r.vBytes.size() - offset)
				return false;
			for (uint32_t i = 0; i < count; ++i)
			{
				Service v = {server, priv, Get32(b + offset)};
				offset += 4;
				r.vServices.push_back(v);
			}
		}
		// 必须恰好解析出 ns 项，且整个展开序列有序无重复，才能作为规范服务集合使用。
		if (r.vServices.size() != ns)
			return false;
		if (!std::is_sorted(r.vServices.begin(), r.vServices.end()) ||
		    std::adjacent_find(r.vServices.begin(), r.vServices.end()) != r.vServices.end())
			return false;
		return true;
	}

	// 只发布本节点拥有的注册与直连邻居；内容不变时仍按 REFRESH 更新源版本和租期。
	// 同一实例的功能号排序去重并分组编码，减少大注册集合在环网中的重复传输。
	// services 由调用方提供本节点拥有的服务功能，按值传入以便排序去重或从右值接管。
	// now 为源签发时间；force=true 仅跳过“内容未变且未到刷新周期”的提前返回。
	// true 表示生成并提交了新本机快照，调用方应发送；false 也可能表示无变化、未初始化或超限。
	// 本函数做排序去重与数量限制，不承担 Parse 的全部合法性检查，输入应来自本地有效注册表。
	bool Publish(std::vector<Service> services, uint32_t now, bool force = false)
	{
		if (!m_nLocalNode || !m_nEpoch)
			return false;
		std::sort(services.begin(), services.end());
		services.erase(std::unique(services.begin(), services.end()), services.end());
		// 邻居从真实 m_mapPeers 收集；多条连接指向同一总线实例时，只发布一次节点标识。
		std::vector<Node> neighbors;
		for (auto &p : m_mapPeers)
			neighbors.push_back(p.second);
		std::sort(neighbors.begin(), neighbors.end());
		neighbors.erase(std::unique(neighbors.begin(), neighbors.end()), neighbors.end());
		if (services.size() > 500000)
			return false;
		// 内容变化立即发布；内容相同且尚未到 REFRESH 时跳过，避免每轮事件循环产生新版本。
		auto old = m_mapRecords.find(m_nLocalNode);
		if (old != m_mapRecords.end() && old->second.vServices == services && old->second.vNeighbors == neighbors &&
		    !force && now - m_nLastPublishTime < REFRESH)
			return false;
		// seq 不允许回绕；新进程依靠更大的 epoch 区分重启前后的版本。
		if (m_nSequence == (std::numeric_limits<uint64_t>::max)())
			return false;
		Record r;
		r.nOriginNode = m_nLocalNode;
		r.nEpoch = m_nEpoch;
		r.nSequence = ++m_nSequence;
		r.nIssuedTime = now;
		r.vServices.swap(services);
		r.vNeighbors.swap(neighbors);
		r.vBytes.resize(8 + 4 * r.vNeighbors.size());
		Put32(r.vBytes.data(), uint32_t(r.vNeighbors.size()));
		Put32(r.vBytes.data() + 4, uint32_t(r.vServices.size()));
		size_t off = 8;
		for (Node n : r.vNeighbors)
		{
			Put32(r.vBytes.data() + off, n);
			off += 4;
		}
		// 将同一 (server, priv) 的连续功能合为一组，省去每个功能重复携带实例标识的开销。
		for (size_t first = 0; first < r.vServices.size();)
		{
			size_t end = first + 1;
			while (end < r.vServices.size() && r.vServices[end].nSvrMainId == r.vServices[first].nSvrMainId &&
			       r.vServices[end].nSvrPrivateId == r.vServices[first].nSvrPrivateId)
				++end;
			off = r.vBytes.size();
			r.vBytes.resize(off + 12 + 4 * (end - first));
			unsigned char *b = r.vBytes.data();
			Put32(b + off, r.vServices[first].nSvrMainId);
			Put32(b + off + 4, r.vServices[first].nSvrPrivateId);
			Put32(b + off + 8, uint32_t(end - first));
			off += 12;
			for (size_t i = first; i < end; ++i)
			{
				Put32(b + off, r.vServices[i].nFuncNo);
				off += 4;
			}
			first = end;
		}
		// 内容摘要只覆盖邻居/服务编码；相同内容的新版本可复用摘要，从而只传续租头。
		r.nContentHash = Hash(r.vBytes.data(), r.vBytes.size());
		m_bLastContentChanged = old == m_mapRecords.end() || old->second.vBytes != r.vBytes;
		// 邻居变化影响拓扑；仅本机服务变化或续租则只推进 m_nGeneration，不清空路径缓存。
		bool topology = old == m_mapRecords.end() || old->second.vNeighbors != r.vNeighbors;
		m_mapRecords[m_nLocalNode] = std::move(r);
		Version v;
		v.nEpoch = m_nEpoch;
		v.nSequence = m_nSequence;
		m_mapWatermarks[m_nLocalNode] = v;
		m_nLastPublishTime = now;
		if (topology)

			Invalidate();
		else
			++m_nGeneration;
		return true;
	}

	// Accepted fragments are ordered per origin, not per TCP link; another peer may supply missing suffixes.
	// 返回 1=接受新版本，0=重复或尚未完成，-1=非法，-2=精简续租缺少匹配内容，需请求全量。
	// 版本水位在记录过期后仍保留；重放旧记录不能恢复已过期服务。
	// 输入 b/n 是 CMD_ROUTER 的业务载荷，不含原 DREB 头和 V2 外层路径前缀。
	// 每片固定头为 36 字节，多字节整数采用小端，偏移布局如下：
	//   [0..3] origin；[4..11] epoch；[12..19] seq；[20..23] issued。
	//   [24..27] total；[28..31] offset；[32..35] 完整内容的 hash；[36..] 当前片数据。
	// total 是整个 Record.vBytes 的长度，offset 是当前片在该内容中的字节偏移。
	// total=0、offset=0 且没有片数据时，表示只携带版本和摘要的精简通知/续租。
	// 只在完整验证后才推进 m_mapWatermarks；半包组装期间不向服务目录暴露部分数据。
	int Receive(const unsigned char *b, size_t n, uint32_t now)
	{
		if (n < FRAGMENT)
			return -1;
		Node origin = Get32(b);
		Version v;
		v.nEpoch = Get64(b + 4);
		v.nSequence = Get64(b + 12);
		uint32_t issued = Get32(b + 20);
		uint32_t total = Get32(b + 24);
		uint32_t offset = Get32(b + 28);
		uint32_t hash = Get32(b + 32);
		size_t chunk = n - FRAGMENT;
		// 先拒绝非法来源、回流的本机状态、零版本及已过期/过度超前的签发时间。
		if (!ValidNode(origin) || origin == m_nLocalNode || !v.nEpoch || !v.nSequence || issued > now + 5 ||
		    uint64_t(issued) + LEASE <= now)
			return -1;
		// 精简通知不带服务内容，必须能命中本地已有的相同摘要快照，否则返回 -2 请求全量。
		if (total == 0)
		{
			if (chunk || offset)
				return -1;
			auto w = m_mapWatermarks.find(origin);
			// 重复或旧版本直接忽略，不更新 issued，防止循环传播的旧消息延长租期。
			if (w != m_mapWatermarks.end() && !(w->second < v))
				return 0;
			auto record = m_mapRecords.find(origin);
			if (record == m_mapRecords.end() || record->second.nContentHash != hash)
				return -2;

			// 接受新版本但复用已有 vBytes；若旧内容刚过期但尚未清理，需要重新计算可达拓扑。
			bool expired = !record->second.Live(now);
			record->second.nEpoch = v.nEpoch;
			record->second.nSequence = v.nSequence;
			record->second.nIssuedTime = issued;
			m_mapWatermarks[origin] = v;
			m_setLeaseOrigins.insert(origin);
			if (expired)

				Invalidate();
			else
				++m_nGeneration;
			return 1;
		}
		// 完整模式每片至少 1 字节；先核对 offset，再用 total-offset 检查边界，避免加法溢出。
		if (!chunk || total < 8 || total > MAX_RECORD || offset > total || chunk > total - offset)
			return -1;
		auto w = m_mapWatermarks.find(origin);
		if (w != m_mapWatermarks.end() && !(w->second < v))
			return 0;
		// 水位长期保留，因此还需限制首次出现的源数量；待组装源数量单独受限。
		if (w == m_mapWatermarks.end() && m_mapWatermarks.size() >= MAX_NODES)
			return -1;
		auto it = m_mapPending.find(origin);
		if (it == m_mapPending.end() && m_mapPending.size() >= MAX_NODES)
			return -1;
		// 新源或更新版本只能从 offset=0 开始，并通过内容预算检查后替换该源的组装状态。
		if (it == m_mapPending.end() || it->second.sVersion < v)
		{
			if (offset || Memory() + total > MAX_MEMORY)
				return -1;
			Pending p;
			p.sVersion = v;
			p.nTotalLen = total;
			p.nContentHash = hash;
			p.nIssuedTime = issued;
			p.vBytes.reserve(total);
			m_mapPending[origin] = std::move(p);
			it = m_mapPending.find(origin);
		}
		Pending &p = it->second;
		// 比正在组装的版本更旧则忽略；同一版本的 total/hash/issued 必须逐片一致。
		if (v < p.sVersion)
			return 0;
		if (p.nTotalLen != total || p.nContentHash != hash || p.nIssuedTime != issued)
			return -1;
		// 来自另一邻居的重复片，只能完全落在已收前缀内且逐字节相同，才能忽略。
		// “部分重叠后再追加”与“跨过缺口”都被拒绝；这里只做连续前缀组装，不缓存乱序片。
		if (offset < p.vBytes.size())
		{
			if (chunk > p.vBytes.size() - offset || memcmp(p.vBytes.data() + offset, b + FRAGMENT, chunk))
				return -1;
			return 0;
		}
		if (offset != p.vBytes.size())
			return -1;
		p.vBytes.insert(p.vBytes.end(), b + FRAGMENT, b + n);
		if (p.vBytes.size() != total)
			return 0;
		// 全部内容到齐后移交到临时 Record，并清除 Pending；摘要或解析失败时整条内容被丢弃。
		Record r;
		r.nOriginNode = origin;
		r.nEpoch = v.nEpoch;
		r.nSequence = v.nSequence;
		r.nIssuedTime = issued;
		r.vBytes.swap(p.vBytes);
		m_mapPending.erase(it);

		if (Hash(r.vBytes.data(), r.vBytes.size()) != hash || !Parse(r))
			return -1;
		r.nContentHash = hash;
		// 首次出现、邻居变化或原记录已失效均改变拓扑；服务内容变化仅标记对应源投影重建。
		auto old = m_mapRecords.find(origin);

		bool topology = old == m_mapRecords.end() || old->second.vNeighbors != r.vNeighbors || !old->second.Live(now);
		if (old == m_mapRecords.end() || old->second.vBytes != r.vBytes)
			m_setProjectionOrigins.insert(origin);
		m_setLeaseOrigins.insert(origin);
		// 提交完整快照与版本水位后才报告成功；调用方可向其他邻居泛洪精简通知。
		m_mapRecords[origin] = std::move(r);
		m_mapWatermarks[origin] = v;
		if (topology)

			Invalidate();
		else
			++m_nGeneration;
		return 1;
	}

	// 只移除到期内容与未完成分片，保留版本水位；每秒至多扫描一次，避免每包扫描目录。
	// 按传入 now 去重扫描；本机快照由本机 Publish 管理，不在此处按租约删除。
	// 远端快照删除会改变可达性，必须清空路径缓存；仅丢弃未完成分片不影响已发布目录。
	// m_mapWatermarks 不清理，因此收到相同或更老版本不能重新提交已删除的记录。
	void Expire(uint32_t now)
	{
		if (m_nLastExpireTime == now)
			return;
		m_nLastExpireTime = now;
		bool changed = false;
		for (auto it = m_mapRecords.begin(); it != m_mapRecords.end();)
		{
			if (it->first != m_nLocalNode && !it->second.Live(now))
			{
				it = m_mapRecords.erase(it);
				changed = true;
			}
			else
				++it;
		}
		for (auto it = m_mapPending.begin(); it != m_mapPending.end();)
		{
			if (uint64_t(it->second.nIssuedTime) + LEASE <= now)
				it = m_mapPending.erase(it);
			else
				++it;
		}
		if (changed)

			Invalidate(); // Keep m_mapWatermarks: an old snapshot must never resurrect an expired origin.
	}

	// 只有双方都声明邻接、且记录仍有效的边才可使用；本地首跳还必须有实际连接。
	// 从最新有效源快照构建邻接表；拓扑未标脏时复用，过期扫描可能先把它标脏。
	// 只有 A 声明 B 且 B 同时声明 A 才接纳边，避免单方陈旧声明形成虚假可达性。
	// 本机记录可超出租约继续参与，但本机出边还必须能在 m_mapPeers 中找到真实连接。
	void BuildGraph(uint32_t now)
	{
		Expire(now);
		if (!m_bTopologyDirty)
			return;
		m_mapGraph.clear();
		for (auto &row : m_mapRecords)

			if (row.second.Live(now) || row.first == m_nLocalNode)
			{
				for (Node to : row.second.vNeighbors)
				{
					auto other = m_mapRecords.find(to);

					if (other == m_mapRecords.end() || (!other->second.Live(now) && to != m_nLocalNode))
						continue;
					if (std::find(other->second.vNeighbors.begin(), other->second.vNeighbors.end(), row.first) ==
					    other->second.vNeighbors.end())
						continue;

					if (row.first == m_nLocalNode && Index(to) < 0)
						continue;
					m_mapGraph[row.first].push_back(to);
				}
			}
		m_bTopologyDirty = false;
	}

	// 应答途中发现首跳断开时，保留已经走过的前缀，仅重选后续路径。
	// BFS 禁止进入前缀内的节点，避免拓扑尚未收敛时改道回已访问节点形成环路。
	// 返回新的实际首跳索引；无路、位置错误或超过路径上限时返回 -1，且不改写原路径。
	// excluded 排除本次已经失败的连接，避免多个出口先后失败时反复选回旧出口。
	int RepairPath(Meta &meta, uint32_t now, const std::set<int> &excluded)
	{
		if (meta.cNodeCount < 2 || meta.cNodeCount > PATH_LIMIT || meta.cNodePos >= meta.cNodeCount ||
		    meta.nPath[meta.cNodePos] != m_nLocalNode || meta.cNodePos + 1 >= meta.cNodeCount)
			return -1;
		BuildGraph(now);
		const Node destination = meta.nPath[meta.cNodeCount - 1];
		std::map<Node, Node> previous;
		for (unsigned i = 0; i <= meta.cNodePos; ++i)
			previous[meta.nPath[i]] = meta.nPath[i];
		if (previous.count(destination))
			return -1; // 不能将已访问节点再次作为后缀终点。
		// 当前节点仍是 BFS 起点，其余已访问前缀节点只占位，不能被再次入队。
		std::deque<Node> queue;
		queue.push_back(m_nLocalNode);
		while (!queue.empty() && !previous.count(destination))
		{
			const Node at = queue.front();
			queue.pop_front();
			auto adjacent = m_mapGraph.find(at);
			if (adjacent == m_mapGraph.end())
				continue;
			for (Node to : adjacent->second)
			{
				if (previous.count(to))
					continue;
				if (at == m_nLocalNode)
				{
					bool connected = false;
					for (const auto &peer : m_mapPeers)
						if (peer.second == to && !excluded.count(peer.first))
						{
							connected = true;
							break;
						}
					if (!connected)
						continue;
				}
				previous[to] = at;
				queue.push_back(to);
			}
		}
		if (!previous.count(destination))
			return -1;
		std::vector<Node> suffix;
		for (Node at = destination; at != m_nLocalNode; at = previous[at])
			suffix.push_back(at);
		std::reverse(suffix.begin(), suffix.end());
		const size_t count = size_t(meta.cNodePos) + 1 + suffix.size();
		if (suffix.empty() || count > m_nMaxPathNodes || count > PATH_LIMIT)
			return -1;
		for (const auto &peer : m_mapPeers)
			if (peer.second == suffix.front() && !excluded.count(peer.first))
			{
				std::copy(suffix.begin(), suffix.end(), meta.nPath + meta.cNodePos + 1);
				meta.cNodeCount = (unsigned char)count;
				meta.nPrefixLen = 0; // SendMsg 根据新的路径重新编码前缀及摘要。
				return peer.first;
			}
		return -1;
	}

	// Lookups do not advance the cursor. The sender must retrieve the exact
	// first link already selected by routing, rather than select a second time.
	// 每个首跳缓存一条到目标的最短简单路径，优先使用最短层候选。
	// rotate=false 仅查询；封包时必须限定已选 firstLink，避免第二次轮询选中另一条路径。
	// 返回指针在 m_mapRouteCache 失效/清空后失效，调用方应立即使用，不跨事件保存。
	// destination 为目标节点；excluded 为不能使用的首跳索引，-1 表示不排除。
	// firstLink>=0 时只查询这个已选首跳；-1 时允许从全部首跳候选中选择。
	// rotate=false 返回当前过滤条件下第一条最短候选，不推进 nCursor；true 则同层轮询。
	// 被排除或不可用的短路径不参与计数，可退到过滤后仍可用的最短层；没有候选返回 nullptr。
	// 缓存按目标保存所有首跳候选，excluded/firstLink 在查询时过滤，不必为不同参数重复建缓存。
	// 返回指针属于 Engine；后续拓扑失效或路径查询触发缓存清空时可能失效，应立即使用或复制。
	const Route *FindPath(Node destination, int excluded, uint32_t now, int firstLink = -1, bool rotate = false)
	{
		BuildGraph(now);
		auto it = m_mapRouteCache.find(destination);
		if (it == m_mapRouteCache.end())
		{
			std::vector<Route> routes;
			// One shortest path per first link. Only computed after a topology change / m_mapRouteCache miss.
			// 对每条实际首跳连接分别进行 BFS，保留该首跳约束下的一条最短路径，并非枚举全部路径。
			for (auto &peer : m_mapPeers)
			{
				auto g = m_mapGraph.find(m_nLocalNode);
				if (g == m_mapGraph.end() ||
				    std::find(g->second.begin(), g->second.end(), peer.second) == g->second.end())
					continue;
				std::map<Node, Node> prev;
				std::deque<Node> q;
				// 预先标记 local 为已访问，防止 BFS 从邻居绕回本机；prev 同时保存回溯父节点。
				prev[m_nLocalNode] = m_nLocalNode;
				prev[peer.second] = m_nLocalNode;
				q.push_back(peer.second);
				// 图中各边权重均为一跳，广度优先遍历首次到达目标时即得到该首跳下的最少跳数。
				while (!q.empty() && prev.find(destination) == prev.end())
				{
					Node at = q.front();
					q.pop_front();
					auto adj = m_mapGraph.find(at);
					if (adj == m_mapGraph.end())
						continue;
					for (Node to : adj->second)
						if (prev.find(to) == prev.end())
						{
							prev[to] = at;
							q.push_back(to);
						}
				}
				if (destination == m_nLocalNode || prev.find(destination) == prev.end())
					continue;
				// 沿 prev 从目标回溯到本机，再反转为发送方向；目标为本机时不生成级联路由。
				Route r;
				r.nIndex = peer.first;
				Node at = destination;
				while (at != m_nLocalNode)
				{
					r.vNodes.push_back(at);
					at = prev[at];
				}
				r.vNodes.push_back(m_nLocalNode);
				std::reverse(r.vNodes.begin(), r.vNodes.end());
				// m_nMaxPathNodes 限制的是包含两端的节点数；超过配置上限的候选不进入缓存。
				if (r.vNodes.size() <= m_nMaxPathNodes)
					routes.push_back(std::move(r));
			}
			// 短路径优先，等长时按连接索引稳定排序，为后续同层计数与轮询提供确定顺序。
			std::sort(routes.begin(),
			          routes.end(),
			          [](const Route &a, const Route &b) {
				          return a.vNodes.size() != b.vNodes.size() ? a.vNodes.size() < b.vNodes.size()
				                                                    : a.nIndex < b.nIndex;
			          });
			// 缓存达到上限时整体清空；空候选也会缓存，以免对不可达目标反复执行 BFS。
			if (m_mapRouteCache.size() >= MAX_NODES)
				m_mapRouteCache.clear();
			RouteSet set;
			set.vRoutes = std::move(routes);
			it = m_mapRouteCache.emplace(destination, std::move(set)).first;
		}
		RouteSet &set = it->second;
		// 先找过滤后的最短节点数并统计同层候选；遇到更长的有效候选即可停止。
		size_t shortest = 0;
		size_t count = 0;
		for (const auto &r : set.vRoutes)
			if (r.nIndex != excluded && (firstLink < 0 || r.nIndex == firstLink) && m_mapPeers.count(r.nIndex))
			{
				if (!shortest)
					shortest = r.vNodes.size();
				if (r.vNodes.size() != shortest)
					break;
				++count;
				if (!rotate)
					return &r;
			}
		if (!count)
			return nullptr;
		// 只有 rotate=true 且确有候选才推进游标，再在同一最短层按序号挑选一条。
		size_t chosen = set.nCursor++ % count;
		for (const auto &r : set.vRoutes)
			if (r.nIndex != excluded && (firstLink < 0 || r.nIndex == firstLink) && r.vNodes.size() == shortest &&
			    m_mapPeers.count(r.nIndex))
			{
				if (!chosen)
					return &r;
				--chosen;
			}
		return nullptr;
	}

	// 业务选路时推进同最短层的首跳轮询；后续封包只查询，不再推进游标。
	// 用于一次新的业务转发决策；PrepareV2 随后通过 FindPath(..., firstLink) 取回同一条路径。
	const Route *SelectPath(Node destination, int excluded, uint32_t now)
	{
		return FindPath(destination, excluded, now, -1, true);
	}

	// 只查询并复制路径，不参与轮询；服务投影用它计算可达性/跳数，副本不依赖缓存指针寿命。
	bool Path(Node destination, int excluded, Route &result, uint32_t now)
	{
		const Route *route = FindPath(destination, excluded, now);
		if (!route)
			return false;
		result = *route;
		return true;
	}

	// compact 只发送版本、签发时间和内容摘要；接收方缺少匹配内容时回拉完整快照。
	// 完整分片按 offset 连续组装，单帧仍受原 DREB 业务载荷上限约束。
	// 把已生成的 Record 编成一个或多个状态载荷；这里只返回字节数组，不发送网络消息。
	// compact=true：仅返回 36 字节通知；接收方摘要不匹配时由 CascadeReceive 发起全量回拉。
	// compact=false：每片携带相同源版本/时间/摘要，按 offset 从零连续切分完整 vBytes。
	// 所有分片保留原始 issued，包括中继代发的记录；转发本身不能产生新的源租约。
	std::vector<std::vector<unsigned char>> Fragments(const Record &r, bool compact = false) const
	{
		if (compact)
		{
			std::vector<unsigned char> b(FRAGMENT);
			Put32(b.data(), r.nOriginNode);
			Put64(b.data() + 4, r.nEpoch);
			Put64(b.data() + 12, r.nSequence);
			Put32(b.data() + 20, r.nIssuedTime);
			Put32(b.data() + 24, 0);
			Put32(b.data() + 28, 0);
			Put32(b.data() + 32, r.nContentHash);
			return {b};
		}
		std::vector<std::vector<unsigned char>> out;
		// 片数据容量扣除 36 字节分片头，使完整载荷仍不超过原 DREB 的 DREBDATASIZE。
		const size_t chunk = DREBDATASIZE - FRAGMENT;
		uint32_t hash = r.nContentHash;
		for (size_t off = 0; off < r.vBytes.size(); off += chunk)
		{
			// 最后一片可短于 chunk；total 始终是完整内容长度，hash 也始终覆盖完整内容而非单片。
			size_t n = (std::min)(chunk, r.vBytes.size() - off);
			std::vector<unsigned char> b(FRAGMENT + n);
			Put32(b.data(), r.nOriginNode);
			Put64(b.data() + 4, r.nEpoch);
			Put64(b.data() + 12, r.nSequence);
			Put32(b.data() + 20, r.nIssuedTime);
			Put32(b.data() + 24, uint32_t(r.vBytes.size()));
			Put32(b.data() + 28, uint32_t(off));
			Put32(b.data() + 32, hash);
			memcpy(b.data() + FRAGMENT, r.vBytes.data() + off, n);
			out.push_back(std::move(b));
		}
		return out;
	}
};
} // namespace drebv2
#endif
