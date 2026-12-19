// DrebApi.h: interface for the CDrebApi class.
//
//////////////////////////////////////////////////////////////////////

#if !defined(AFX_DREBAPI_H__E74BA6E7_E5A3_4C93_8FE1_DACDB0AB6D28__INCLUDED_)
#define AFX_DREBAPI_H__E74BA6E7_E5A3_4C93_8FE1_DACDB0AB6D28__INCLUDED_

#if _MSC_VER > 1000
#pragma once
#endif // _MSC_VER > 1000

#include "DrebPubDefine.h"

extern "C"
{	
	
	// 函数名: BFDREBAPI_InitApi
	// 编程  : 王明松 2013-12-4 14:20:53
	// 返回  : int 0成功 <0失败
	// 参数  : const char *apixml
	// 参数  : void **pClass  返回的总线连接类指针
	// 描述  : 初始化api，读取配置文件，得到证书目录及网关地址端口
	int BFDREBAPI_InitApi(const char *apixml,void **pClass);
	

	// 函数名: BFDREBAPI_FREE
	// 编程  : 王明松 2015-7-23 10:07:49
	// 返回  : void 
	// 参数  : void *pClass
	// 描述  : 程序退出释放资源
	void BFDREBAPI_Free(void *pClass);
	
	// 函数名: BFDREBAPI_StartApi
	// 编程  : 王明松 2015-7-21 11:41:58
	// 返回  : int 0成功 <0失败
	// 参数  : void *pClass
	// 描述  : 启动API
	int BFDREBAPI_StartApi(void *pClass);
	
	
	// 函数名: BFDREBAPI_StopApi
	// 编程  : 王明松 2015-7-21 11:42:20
	// 返回  : void 
	// 参数  : void *pClass
	// 描述  : 停止API
	void BFDREBAPI_StopApi(void *pClass);
	
	
	// 函数名: BFDREBAPI_MonitorApi
	// 编程  : 王明松 2015-7-21 11:42:29
	// 返回  : void 
	// 参数  : void *pClass
	// 描述  : 监控API，若线程停止则启动
	void BFDREBAPI_MonitorApi(void *pClass);
	
	
	// 函数名: int BFDREBAPI_SendMsg
	// 编程  : 王明松 2015-7-21 11:42:49
	// 返回  : int  0成功  >0 放入队列再发  <0失败   
	// 参数  : void *pClass  初始化时返回的指针
	// 参数  : const char *data   数据为 DREBSAPI_COMMSTRU的结构
	// 描述  : 向总线上发送消息
	 int BFDREBAPI_SendMsg(void *pClass,const char *data);
	
	
	// 函数名: int BFDREBAPI_GetMsg
	// 编程  : 王明松 2015-7-21 11:43:51
	// 返回  : int    0无数据要处理 1有数据   <0出错了
	// 参数  : void *pClass 初始化时返回的指针
	// 参数  : char *data  数据为 DREBSAPI_COMMSTRU的结构
	// 描述  : 从总线API队列里取出一条消息
	int BFDREBAPI_GetMsg(void *pClass, char *data);
	
	
	// 函数名: BFDREBAPI_GetErrMsg
	// 编程  : 王明松 2015-7-21 11:46:01
	// 返回  : int
	// 参数  : void *pClass 初始化时返回的指针
	// 参数  : char *errmsg
	// 描述  : 取得出错信息
	 int BFDREBAPI_GetErrMsg(void *pClass,char *errmsg);
	
	
	// 函数名: BFDREBAPI_UnRegisterDreb
	// 编程  : 王明松 2015-7-21 11:46:18
	// 返回  : void 
	// 参数  : void *pClass
	// 描述  : 取消在总线上注册的交易
	 void BFDREBAPI_UnRegisterDreb(void *pClass);
	
	
	// 函数名: BFDREBAPI_RegisterDreb
	// 编程  : 王明松 2015-7-21 11:46:30
	// 返回  : 
	// 参数  : void *pClass    初始化时返回的指针
	// 参数  : int index       在注册的总线连接索引
	// 参数  : char *txlist    以|分隔的交易码，形如  1|2|3|4|  
	// 描述  : 在总线上注册交易
	 void BFDREBAPI_RegisterDreb(void *pClass,int index,char *txlist);

     // 函数名: BFDREBAPI_UnSubscribe
    // 编程  : 王明松 2022-06-14 14:20:18
    // 返回  : void 
    // 参数  : void *pClass
    // 描述  : 取消在总线上的广播订阅
     void BFDREBAPI_UnSubscribe(void* pClass);


     // 函数名: BFDREBAPI_Subscribe
     // 编程  : 王明松 2022-06-14 14:20:25
     // 返回  : 
     // 参数  : void *pClass    初始化时返回的指针
     // 参数  : int index       在注册的总线连接索引
     // 参数  : char *txlist    以|分隔的交易码，形如  1|2|3|4|  
     // 描述  : 在总线上订阅广播消息
     void BFDREBAPI_Subscribe(void* pClass, int index, char* txlist);
	

	 //以下为客户端的api

     // 函数名: IsConnect
     // 编程  : 王明松 2009-12-2 15:13:30
     // 返回  : 0 false 1 true 
     // 描述  : 是否连接
     int BFDREBAPIC_IsConnect();

     // 函数名: Receve
     // 编程  : 王明松 2009-11-26 16:16:19
     // 返回  : int >0实际收到的数据长度 =0在指定时间内未收到数据  <0失败 -100未连接 -1连接断开 -2通讯平台应答数据不符 -3CRC错误
     // 参数  : DREB_HEAD &head  通讯平台通讯头 
     // 参数  : char *data       接收到的数据 对应head->cZip解开后的明文数据,长度为head.nLen,自定义除外
     // 参数  : int timeout      接收数据超时时间
     // 描述  : 接收数据，注意返回值可能和head.nLen不等，head.nLen是解开后的明文数据
     int BFDREBAPIC_ReceveData(DREB_HEAD& head, unsigned char* data, unsigned int& datalen, int timeout);


     // 函数名: Close
     // 编程  : 王明松 2009-11-26 16:16:10
     // 返回  : void 
     // 描述  : 关闭连接
     void BFDREBAPIC_Close();

     // 函数名: Connect
     // 编程  : 王明松 2009-11-26 16:15:58
     // 返回  : 0 false 1 true 
     // 描述  : 连接通讯平台
     int BFDREBAPIC_Connect();

     // 函数名: Init
     // 编程  : 王明松 2009-11-26 14:45:45
     // 返回  : 0 false 1 true
     // 参数  : const  char *ip 要连接的通讯平台ip
     // 参数  : short port 要连接的通讯平台端口
     // 参数  : int   timeout 接收超时 毫秒
     // 描述  : 设置连接的通讯平台参数
     int BFDREBAPIC_Init(const  char* ip, short port, int timeout);

     // 函数名: SendData
     // 编程  : 王明松 2009-11-26 16:16:28
     // 返回  : int <0发送失败 -1发送出错 -2数据太大 >0 为datalen的值
     // 参数  : int hook    客户端使用的字段，通讯平台不用，原样返回。
     // 参数  : int serial  异步时填写的流水，通讯平台不用，原样返回
     // 参数  : int cmd   命令字 CMD_DPCALL CMD_DPACALL CMD_DPBC CMD_DPABC CMD_DPPUSH CMD_DPPOST
     // 参数  : DREB_D_NODEINFO dest  目标信息
     // 参数  : char *data  数据
     // 参数  : int datalen 数据长度
     // 参数  : int cZip 0不做操作 13DES加密,密码16位长度 2压缩 3DES加密,密码8位长度 4DES加密并压缩
     // 参数  : int nextno  后续包序号	 默认填0
     // 描述  : 发送数据
     int BFDREBAPIC_SendData(int hook, int serial, int gateindex, int cmd, DREB_D_NODEINFO dest, const char* data, int datalen, int cZip, int nextno);
}


#endif // !defined(AFX_DREBAPI_H__E74BA6E7_E5A3_4C93_8FE1_DACDB0AB6D28__INCLUDED_)
