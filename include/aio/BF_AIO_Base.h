// RequestClose 的默认实现兼容旧派生类；支持延迟关闭的具体实现负责批次边界与生命周期管理。

// BF_AIO_Base.h: interface for the CBF_AIO_Base class.
//
//////////////////////////////////////////////////////////////////////

#if !defined(AFX_BF_AIO_BASE_H__81C91698_796D_4220_84E1_4611D9C58EBE__INCLUDED_)
#define AFX_BF_AIO_BASE_H__81C91698_796D_4220_84E1_4611D9C58EBE__INCLUDED_

#if _MSC_VER > 1000
#pragma once
#endif // _MSC_VER > 1000

#include "BF_AIO_Head.h"

#ifdef AIO_EXPORTS
#define AIO_EXPORT __declspec(dllexport)
#else
#ifdef WIN_DLL
#define AIO_EXPORT __declspec(dllimport)
#else
#define AIO_EXPORT
#endif
#endif

class AIO_EXPORT CBF_AIO_Base
{
public:
	// 函数名: GetSocketErrNo
	// 编程  : 王明松 2012-5-24 15:03:40
	// 返回  : int
	// 描述  : 取得iocp发送出错时的ERRNO
	virtual int GetSocketErrNo() = 0;

	// 函数名: Send
	// 编程  : 王明松 2012-5-21 16:52:24
	// 返回  : bool
	// 参数  : PSOCKET_SEND_DATA senddata
	// 参数  : bool isimmediate=false	 是否立即发送
	// 参数  : bool islock=true	  是否加锁
	// 描述  : 发送数据
	virtual bool Send(SOCKET_SEND_DATA senddata, bool isimmediate = false, bool islock = true) = 0;

	// 函数名: AddAio
	// 编程  : 王明松 2012-5-21 10:03:52
	// 返回  : bool
	// 参数  : PSOCKET_POOL_DATA *info
	// 描述  : 将连接信息加入到AIO中
	virtual bool AddAio(PSOCKET_POOL_DATA info) = 0;

	// 函数名: Close
	// 编程  : 王明松 2012-5-22 11:16:09
	// 返回  : virtual bool
	// 参数  : PSOCKET_POOL_DATA info
	// 描述  : 应用主动关闭连接
	virtual bool Close(PSOCKET_POOL_DATA info) = 0;

	// 函数名: Connect
	// 编程  : 王明松 2012-5-21 11:56:45
	// 返回  : bool
	// 参数  : char *ip  连接的IP
	// 参数  : short port  端口
	// 参数  : unsigned  short  sockettype   连接类型
	// 参数  : unsigned int destindex        若是vc的话要指定关联的连接
	// 参数  : unsigned int &index           AIO返回此连接索引
	// 描述  : 应用要进行连接，OnConnectedBack返回是否成功连上
	virtual bool Connect(
	    char *ip, short port, unsigned short sockettype, unsigned int destindex, unsigned int &index) = 0;

	//A01: 新实现可异步投递关闭；默认保持其他派生实现的原 Close 行为。
	virtual bool RequestClose(PSOCKET_POOL_DATA info, unsigned int timestamp, const std::string &msg)
	{
		return Close(info);
	}
	virtual void ProcessCloseRequests(unsigned int owner)
	{
	}

	CBF_AIO_Base()
	{
	}
	virtual ~CBF_AIO_Base()
	{
	}
	// 延时优化：新调用方用引用发送，避免跨接口复制整个 64KB 发送缓冲。
	// 旧派生类仍可通过默认实现调用原 Send；原虚函数签名及语义保持兼容。
	// SendRef 会更新发送进度等字段；需要异步续发时，AIO 必须保存队列副本，不能持有调用方缓冲地址。
	virtual bool SendRef(SOCKET_SEND_DATA &senddata, bool isimmediate = false, bool islock = true)
	{
		return Send(senddata, isimmediate, islock);
	}

};

#endif // !defined(AFX_BF_AIO_BASE_H__81C91698_796D_4220_84E1_4611D9C58EBE__INCLUDED_)
