#pragma once
#include "public.h"
#include "GateHead.h"

#define CHECKFLAG_UNKNOW 0 //连接未知
#define CHECKFLAG_STEP1 1 //接接客户端发送签名及公钥
#define CHECKFLAG_STEP2 2 //接收客户端验证及登录
#define CHECKFLAG_NORMAL 5 //正常连接，登录后置为正常连接

#define FLAG_FIXEDKEY 94 //固定key加密
#define FLAG_SESSIONKEY 84 //会话key加密
#define FLAG_CERTKEY 95 //证书key加密

#define FLAG_ZIPFIXEDKEY 14 //压缩并固定key加密
#define FLAG_ZIPSESSIONKEY 4 //压缩并会话key加密
#define FLAG_ZIPCERTKEY 15 //压缩并证书key加密
#define FLAG_ZIP 2 //压缩

class CIAioSend
{
public:
    CIAioSend()
    {

    }
    virtual ~CIAioSend()
    {

    }

    virtual  bool AioSendData(SOCKET_SEND_DATA& senddata, bool isimmediate = false, bool islock = true) = 0;

    virtual   PSOCKET_POOL_DATA GetAioInfo( int index) =0 ;

    virtual   void CloseSocket(PSOCKET_POOL_DATA info, std::string msg) = 0;

};

