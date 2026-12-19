// MsgThread.h: interface for the CMsgThread class.
//
//////////////////////////////////////////////////////////////////////

#if !defined(AFX_MSGTHREAD_H__D0B49BB3_617E_41A8_8E96_203DB815C048__INCLUDED_)
#define AFX_MSGTHREAD_H__D0B49BB3_617E_41A8_8E96_203DB815C048__INCLUDED_

#if _MSC_VER > 1000
#pragma once
#endif // _MSC_VER > 1000

#include "public.h"
#include "BF_Thread.h"
#include "IErrLog.h"
#include "BF_SocketTcp.h"
#include "GateResource.h"
#include "BF_DrebServer.h"
#include "BF_BufferPool.h"
#include "PoolData.h"
#include "BF_Des.h"
#include "BF_Tools.h"
#include "EncryptCommBuffer.h"
#include "BF_CommDataLog.h"
#include "IAioSend.h"
#include "SubScribeInfo.h"
#include "SendData.h"

class CMsgThread : public CBF_Thread  
{
public:
	CMsgThread();
	virtual ~CMsgThread();

	
    //放入aio收下来的数据
    bool PushData(S_BPC_RSMSG data);

	bool SetGlobalVar(CGateResource *res,CBF_BufferPool *mempool, CBF_DrebServer* drebapi, CIAioSend *aiosend, CSendData* senddata);
    int  GetQueueSize()
    {
        return m_pPoolData.GetSize();
    }

private:
// 	bool ZipBuf(PCOMMSTRU data);
// 	bool UnzipBuf(COMMSTRU &data);

	// 函数名: Run
	// 编程  : 王明松 2010-3-12 13:00:15
	// 返回  : virtual int 
	// 描述  : 接收发送线程主方法
	virtual int Run();

	// 函数名: InitThreadInstance
	// 编程  : 王明松 2012-4-9 12:00:54
	// 返回  : virtual bool 
	// 描述  : 线程初始化，线程启动时调用一次
	virtual bool InitThreadInstance();
	
	// 函数名: ExitThreadInstance
	// 编程  : 王明松 2012-4-9 12:01:05
	// 返回  : virtual void 
	// 描述  : 退出线程要做的工作,线程退出时调用一次
	virtual void ExitThreadInstance();
	
    
protected:


	// 函数名: Dispatch
	// 编程  : 王明松 2013-6-14 19:02:42
	// 返回  : void 
	// 描述  : 分派交易
	void Dispatch();
	bool ProcessGateData(S_BPC_RSMSG data);

	void LogDrebHead(int loglevel, DREB_HEAD head, const char *msg, const char *filename, int fileline);

    // 函数名: SendData
    // 编程  : 王明松 2013-6-9 10:28:31
    // 返回  : int
    // 参数  : PCGATE_COMMSTRU data
    // 参数  : int index 要发送的连接索引
    // 参数  : int timestamp=0  若不等于0则为应答时原连接的时间戳，发送时判断时间戳是否相同，不相同不发送。
    // 描述  : 发送数据
    int SendData(PCGATE_COMMSTRU data, int index, bool isimmediate, int timestamp = 0);

    // 函数名: SendData
    // 编程  : 王明松 2014-4-15 14:11:47
    // 返回  : int
    // 参数  : PCGATE_COMMSTRU data
    // 参数  : int index
    // 描述  : 直接发送，不用放入队列由另一线程发送
    int SendData(PCGATE_COMMSTRU data, int index);

    // 函数名: ZipBuf
    // 编程  : 王明松 2013-5-27 21:45:15
    // 返回  : bool
    // 参数  : PCGATE_COMMSTRU  data
    // 参数  : int nZipFlag=4
    // 描述  : 加密压缩数据
    bool ZipBuf(PSOCKET_POOL_DATA info, PCGATE_COMMSTRU data, int nZipFlag = 4);
    // 函数名: UnzipBuf
    // 编程  : 王明松 2013-5-27 21:44:59
    // 返回  : bool
    // 参数  : CGATE_COMMSTRU &data
    // 描述  : 解压数据
    // 仅复制解码所需的会话字段，避免锁外访问可能已关闭或复用的连接槽。
    struct S_RECV_SESSION
    {
        unsigned int index;
        unsigned int timestamp;
        char sessionKey[49];
    };
    bool UnzipBuf(const S_RECV_SESSION& session, CGATE_COMMSTRU& data);


    // 函数名: ProcessRcvMsg
   // 编程  : 王明松 2013-6-9 19:41:58
   // 返回  : bool  true要发给总线
   // 参数  : PSOCKET_POOL_DATA info
   // 参数  : CGATE_COMMSTRU &data
   // 描述  : 处理接收到的消息
    // 调用方必须持有连接锁，并校验其仍属于 requestTimestamp 对应的会话。
    bool ProcessRcvMsg(PSOCKET_POOL_DATA info, CGATE_COMMSTRU& data, unsigned int requestTimestamp);

    // 函数名: GetDrebCmdType
    // 编程  : 王明松 2013-5-28 10:40:57
    // 返回  : std::string
    // 参数  : int cmdtype
    // 描述  :
    std::string GetDrebCmdType(int cmdtype);

    // 函数名: GetMsgType
    // 编程  : 王明松 2013-5-28 10:40:52
    // 返回  : std::string
    // 参数  : int type
    // 描述  : 取网关消息类型
    std::string GetMsgType(int type);

    // 函数名: Endian2CommCrc
    // 编程  : 王明松 2013-5-28 10:41:08
    // 返回  : void
    // 参数  : CGATE_HEAD &head
    // 描述  : 字节序转成通讯格式并生成crc校验位
    void Endian2CommCrc(CGATE_HEAD& head);

    // 函数名: Endian2HostCrc
    // 编程  : 王明松 2013-5-28 10:41:02
    // 返回  : bool
    // 参数  : CGATE_HEAD &head
    // 描述  : 转换为本机字节序并校验crc
    bool Endian2HostCrc(CGATE_HEAD& head);

    std::string GenSignString();
	char m_headMsg[8192];

    char m_sSrcBuffer[CLIENTDATASIZE + 2]; //针对客户端数据的解密解压缩的源
    char m_sDestBuffer[CLIENTDATASIZE + 2]; //针对客户端数据的解密解压缩的目的

    CDrebEndian m_pEndian;
    CBF_Des m_pDes; //用于IO线程接收并来解压缩解密的
    CBF_Des m_pDesSend;
    CCgateLog* m_pGateLog;
	CIErrlog        *m_pLog;
	CIAioSend       *m_pAioSend;

	CBF_Date_Time m_datetime;

	CEncryptCommBuffer m_pDesZip;
	
	CGateResource  *m_pRes;
	CBF_DrebServer  *m_pDrebApi;
	CBF_BufferPool *m_pMemPool;//内存分配池;
    CSendData* m_pSendData;
	CPoolData   m_pPoolData;//处理数据队列

	S_BPC_RSMSG  m_pDataBuf;//发送数据结构

	CGATE_COMMSTRU m_pGatemsg; 
};

#endif // !defined(AFX_MSGTHREAD_H__D0B49BB3_617E_41A8_8E96_203DB815C048__INCLUDED_)
