// SendThread.h: interface for the CSendThread class.
//
//////////////////////////////////////////////////////////////////////

#if !defined(AFX_SENDTHREAD_H__434A6929_6C84_4F36_943B_65F1828DC99D__INCLUDED_)
#define AFX_SENDTHREAD_H__434A6929_6C84_4F36_943B_65F1828DC99D__INCLUDED_

#if _MSC_VER > 1000
#pragma once
#endif // _MSC_VER > 1000
#include "BF_Thread.h"
#include "BF_Des.h"
#include "BF_Tools.h"
#include "CgateLog.h"
#include "BF_SocketTcp.h"
#include "GateResource.h"
#include "SendData.h"
#include "AIO_Work.h"
#include "DrebEndian.h"
#include "IErrLog.h"

class CSendThread : public CBF_Thread  
{
public:

	// 函数名: Encrypt
	// 编程  : 王明松 2014-6-14 2:28:23
	// 返回  : bool 
	// 参数  : S_CGATE_SMSG *msg
	// 描述  : 对数据进行加密
	bool Encrypt(S_CGATE_SMSG *msg);
	
	CSendThread();
	virtual ~CSendThread();

	bool SetGlobalVar(CGateResource *res,CSendData *senddata,CAIO_Work *aiowork);

	int  m_nIndex;

private:
	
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

	// 只复制加密所需的会话数据；不能把含互斥量/队列的整个连接对象复制到锁外。
	struct S_SEND_SESSION
	{
		unsigned int s_nIndex;
		unsigned int s_nTimestamp;
		SOCKADDR_IN s_pSocketAddr;
		char s_sSessionKey[49];
		unsigned short s_nEncryptPubKeyLen;
		char s_sEncryptPubKey[2049];
	};
	bool CaptureSession(S_CGATE_SMSG *msg, S_SEND_SESSION &session);
	bool Encrypt(S_CGATE_SMSG *msg, const S_SEND_SESSION &session);
	bool ZipBuf(const S_SEND_SESSION *info, PCGATE_COMMSTRU data, int nZipFlag);

	bool UnzipDrebBuf(S_CGATE_SMSG& data);
protected:
	CIErrlog      *m_pLog;
	CBF_Date_Time m_datetime;
	CBF_Des        m_pDes; //用于IO线程接收并来解压缩解密的
	CBF_Des        m_pDesSend;
	
	CGateResource  *m_pRes;
	CSendData   *m_pSendData;//交易处理数据队列

	CAIO_Work   *m_pAioWork;

	CCgateLog       *m_pGateLog;
	CDrebEndian    m_pEndian;
	S_CGATE_SMSG    m_pSmsg;

	char          m_sSrcBuffer[CLIENTDATASIZE+2];//针对客户端数据的解密解压缩的源
	char          m_sDestBuffer[CLIENTDATASIZE+2];//针对客户端数据的解密解压缩的目的

	void SendBCMsg(S_CGATE_SMSG *msg);	       //发送行情广播
	void SendSingleBcMsg(S_CGATE_SMSG *msg, bool islock = true, const CGATE_HEAD *wireHead = NULL);   //发送一条
	void SendMsg(S_CGATE_SMSG *msg);		   //发送应答及推送
	void SendSubscribeMsg(S_CGATE_SMSG* msg);	 //发送订阅信息

	int  m_nSendQuoteNum;
	int  m_nSendCustNum;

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
	void Endian2CommCrc(CGATE_HEAD &head);

	bool IsLoginReply(const S_CGATE_SMSG* msg);

};

#endif // !defined(AFX_SENDTHREAD_H__434A6929_6C84_4F36_943B_65F1828DC99D__INCLUDED_)
