// DrebClient.cpp: implementation of the CDrebClient class.
//
//////////////////////////////////////////////////////////////////////

#include "DrebClient.h"
#include "BF_Tools.h"
#include "BF_SimpleLog.h"
#include "BF_Zip.h"
//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

char g_VERSION[20]="1.0.2.20100724";   //api的版本

CDrebClient g_pDrebClient;


CDrebClient::CDrebClient()
{
	m_bIsInit = false;
	m_bIsConnect = false;
	memset(&m_head,0,sizeof(DREB_HEAD));
	memset(m_errMsg,0,sizeof(m_errMsg));
	memset(m_sRcvBuffer,0,sizeof(m_sRcvBuffer));
	memset(m_sSendBuffer,0,sizeof(m_sSendBuffer));
	m_nTimeOut = 5000;
	bzero(m_tmpdata,sizeof(m_tmpdata));
	m_tmpdatalen = 0;
	
	m_pLog.SetLogPara(LOG_DEBUG,"","deszip.log");
	m_pDesZip.SetLogPara(&m_pLog);
}

CDrebClient::~CDrebClient()
{

}

bool CDrebClient::Init(const char *ip, short port,int timeout)
{
	m_sIp = ip;
	m_nPort = port;
	m_nTimeOut = timeout;
	m_bIsInit = true;
	return true;
}

bool CDrebClient::Connect()
{
	Close();
	if (!m_tcpSocket.Create(AF_INET, true))
	{
		sprintf(m_errMsg, "创建DREB连接失败 %s", m_tcpSocket.GetErrorMsg().c_str());
		return false;
	}
	if (!m_tcpSocket.ConnectServer((char *)m_sIp.c_str(),m_nPort))
	{
		sprintf(m_errMsg,"连接DREB%s %d失败 %s",m_sIp.c_str(),m_nPort,m_tcpSocket.GetErrorMsg().c_str());
		Close();
		return false;
	}
	// 建连后使用非阻塞收发，让 SendData/ReceveData 的等待预算生效。
	m_tcpSocket.SetBlockFlag(false);
	int ret;
	unsigned int datalen;
 	char reginfo[8192];
	char tmpchar[256];
	//发送注册信息
	memset(reginfo,0,sizeof(reginfo));
	S_CONNECT_DATA *conData = (S_CONNECT_DATA *)reginfo;
	conData->cConnectType = 0;
	sprintf(conData->sVersion,"%s",g_VERSION);
	DREB_D_NODEINFO dest;
	memset(&dest,0,sizeof(DREB_D_NODEINFO));
	ret = SendData(0,0,0,CMD_CONNECT,dest,reginfo,sizeof(S_CONNECT_DATA),0);
	if (ret != sizeof(S_CONNECT_DATA))
	{
		sprintf(m_errMsg,"连接DREB%s %d时发送CMD_CONNECT数据出错 %s",m_sIp.c_str(),m_nPort,m_tcpSocket.GetErrorMsg().c_str());
		Close();
		return false;
	}
	m_bIsConnect = true;
	datalen = sizeof(reginfo);
	ret = ReceveData(m_head,(unsigned char *)reginfo,datalen,5000);
	if (ret <= 0)
	{
		Close();
//		sprintf(m_errMsg,"连接DREB%s %d时接收CMD_CONNECT应答出错 %s",m_sIp.c_str(),m_nPort,m_tcpSocket.GetErrorMsg().c_str());
		return false;
	}
	m_bIsConnect = false;
	if (m_head.a_Ainfo.a_nRetCode != SUCCESS)
	{
		Close();
		sprintf(m_errMsg,"连接DREB%s %d时DREB返回 %d 错",m_sIp.c_str(),m_nPort,m_head.a_Ainfo.a_nRetCode);
		return false;
	}
	m_bIsConnect = true;
	return true;
}

void CDrebClient::Close()
{
	m_tcpSocket.Close();
	m_bIsConnect = false;
	m_tmpdatalen = 0;
}

int CDrebClient::ReceveData(DREB_HEAD &head, unsigned char *data, unsigned int &datalen, int timeout)
{
	const unsigned int capacity = datalen;
	datalen = 0;
	if (!m_bIsConnect)
	{
		sprintf(m_errMsg, "未连接DREB");
		return -100;
	}
	if (timeout < 0 || (data == NULL && capacity > 0))
	{
		sprintf(m_errMsg, "接收参数非法");
		return -2;
	}
	const unsigned int budget = (unsigned int)timeout;
	const unsigned int btime = (unsigned int)CBF_Date_Time::GetTickCount();
	// IsConnect may have preserved the first byte of this header.
	const unsigned int cached = m_tmpdatalen;
	if (cached > 0)
		memcpy(m_sRcvBuffer, m_tmpdata, cached);
	m_tmpdatalen = 0;
	unsigned int wantlen = DREBHEADLEN - cached;
	int ret = m_tcpSocket.Receive(m_sRcvBuffer + cached, wantlen, budget);
	wantlen += cached;
	if (ret < 0)
	{
		if (ret == -2)
			sprintf(m_errMsg, "接收包头时DREB关闭发送方向，已接收[%u/%u]", wantlen, (unsigned)DREBHEADLEN);
		else
			sprintf(m_errMsg, "接收包头失败 %s", m_tcpSocket.GetErrorMsg().c_str());
		Close();
		return -1;
	}
	if (wantlen != DREBHEADLEN)
	{
		if (wantlen == 0)
		{
			sprintf(m_errMsg, "在指定时间内未收到数据");
			return 0;
		}
		// 此接口不保存跨调用的半帧状态，不能丢掉半个包头后继续读下一帧。
		sprintf(m_errMsg, "包头接收超时，已接收[%u/%u]", wantlen, (unsigned)DREBHEADLEN);
		Close();
		return -2;
	}
	memcpy(&head, m_sRcvBuffer, DREBHEADLEN);
	m_pCheckHead.Endian2LocalHost(&head);
	if (head.nLen > DREBDATASIZE)
	{
		sprintf(m_errMsg, "数据长度 %u 非法", (unsigned)head.nLen);
		Close();
		return -3;
	}
	if (head.nLen == 0)
	{
		if (data != NULL && capacity > 0)
			data[0] = 0;
		return DREBHEADLEN;
	}

	// 包头和包体共用一次 ReceiveData 的总超时预算。
	const unsigned int elapsed = (unsigned int)CBF_Date_Time::GetTickCount() - btime;
	if (budget > 0 && elapsed >= budget)
	{
		sprintf(m_errMsg, "接收包头后已超时，包体未接收");
		Close();
		return -4;
	}
	const unsigned int remain = (budget == 0) ? 0 : budget - elapsed;
	wantlen = head.nLen;
	ret = m_tcpSocket.Receive(m_sRcvBuffer, wantlen, remain);
	if (ret < 0)
	{
		if (ret == -2)
			sprintf(m_errMsg, "接收包体时DREB关闭发送方向，已接收[%u/%u]", wantlen, (unsigned)head.nLen);
		else
			sprintf(m_errMsg, "接收包体失败 %s", m_tcpSocket.GetErrorMsg().c_str());
		Close();
		return -1;
	}
	if (wantlen != head.nLen)
	{
		sprintf(m_errMsg, "包体接收超时，已接收[%u/%u]", wantlen, (unsigned)head.nLen);
		// 包头已经消费，即使包体一个字节都未到，也不能把下次包体当成新包头。
		Close();
		return wantlen == 0 ? -4 : -2;
	}

	COMMSTRU drebdata;
	memcpy(&drebdata.head, &head, DREBHEADLEN);
	memcpy(drebdata.buffer, m_sRcvBuffer, head.nLen);
	const unsigned char *payload = (const unsigned char *)m_sRcvBuffer;
	if (m_pDesZip.DrebZipDesProcess(&drebdata, 0))
	{
		head.nLen = drebdata.head.nLen;
		payload = (const unsigned char *)drebdata.buffer;
	}
	if (head.nLen > capacity || (head.nLen > 0 && data == NULL))
	{
		sprintf(m_errMsg, "接收缓冲区不足，需要[%u]，容量[%u]", (unsigned)head.nLen, capacity);
		return -2;
	}
	// data 可能就是内部接收缓冲，使用 memmove 允许重叠。
	if (head.nLen > 0)
		memmove(data, payload, head.nLen);
	if (data != NULL && head.nLen < capacity)
		data[head.nLen] = 0;
	datalen = head.nLen;
	return (int)(datalen + DREBHEADLEN);
}

int CDrebClient::SendData(int hook,int serial,int gateindex,int cmd,DREB_D_NODEINFO dest,const char *data, int datalen,int cZip,int nextno)
{
	if (datalen < 0 || datalen >= DREBDATASIZE || (datalen > 0 && data == NULL) || m_nTimeOut < 0)
	{
		sprintf(m_errMsg, "发送长度、缓冲区或超时参数非法");
		return -2;
	}
	int ret;
	memset(m_sSendBuffer,0,sizeof(m_sSendBuffer));
	memcpy(m_sSendBuffer,&m_head,DREBHEADLEN);
	PCOMMSTRU databuf = (PCOMMSTRU)m_sSendBuffer;
	databuf->head.cDrebAffirm = 0;
	databuf->head.cNextFlag = 0;
	databuf->head.cRaflag = 0;
	databuf->head.cZip = cZip;
	databuf->head.cCmd = cmd;
	databuf->head.nLen = datalen;
	
	databuf->head.d_Dinfo.d_cNodePrivateId = dest.d_cNodePrivateId;
	databuf->head.d_Dinfo.d_cSvrPrivateId = dest.d_cSvrPrivateId;
	databuf->head.d_Dinfo.d_nNodeId = dest.d_nNodeId;
	databuf->head.d_Dinfo.d_nSvrMainId = dest.d_nSvrMainId;
	databuf->head.d_Dinfo.d_nServiceNo = dest.d_nServiceNo;
	databuf->head.s_Sinfo.s_nHook = hook;
	databuf->head.s_Sinfo.s_nSerial = serial;
	databuf->head.n_Ninfo.n_nNextNo = nextno;
	databuf->head.s_Sinfo.s_nGateIndex = gateindex;
	m_pCheckHead.Endian2CommGenCrc(&(databuf->head));

	if (datalen >0 )
	{
		memcpy(m_sSendBuffer+DREBHEADLEN,data,datalen);
	}
	
	const unsigned int total = (unsigned int)(DREBHEADLEN + datalen);
	const unsigned int budget = (unsigned int)m_nTimeOut;
	const unsigned int btime = (unsigned int)CBF_Date_Time::GetTickCount();
	unsigned int sent = 0;
	while (sent < total)
	{
		ret = m_tcpSocket.Send(m_sSendBuffer + sent, total - sent);
		if (ret < 0)
		{
			sprintf(m_errMsg, "发送数据出错 %s", m_tcpSocket.GetErrorMsg().c_str());
			Close();
			return -1;
		}
		if (ret > 0)
		{
			sent += (unsigned int)ret;
			if (sent == total)
				return datalen;
		}
		const unsigned int elapsed = (unsigned int)CBF_Date_Time::GetTickCount() - btime;
		if (budget > 0 && elapsed < budget)
		{
			ret = m_tcpSocket.CheckWriteEvent(budget - elapsed);
			if (ret < 0)
			{
				sprintf(m_errMsg, "检查写事件失败 %s", m_tcpSocket.GetErrorMsg().c_str());
				Close();
				return -1;
			}
			if (ret > 0 && (unsigned int)CBF_Date_Time::GetTickCount() - btime < budget)
				continue;
		}
		sprintf(m_errMsg, "发送数据超时，已发送[%u/%u]", sent, total);
		// 未发送完的帧没有进入持久队列，关闭以避免后续报文错位。
		Close();
		return -1;
	}
	return datalen;
}

bool CDrebClient::IsConnect()
{
	if (!m_bIsConnect)
		return false;
	// Preserve unread data across repeated connection checks.
	if (m_tmpdatalen > 0)
		return true;
	const int ready = m_tcpSocket.CheckReadEvent(0);
	if (ready < 0)
	{
		Close();
		return false;
	}
	if (ready > 0)
	{
		// Receive distinguishes EOF from temporary unavailability.
		// Keep a received byte for the next ReceveData header.
		const int received = m_tcpSocket.Receive((char *)m_tmpdata, 1);
		if (received < 0)
		{
			Close();
			return false;
		}
		m_tmpdatalen = (unsigned int)received;
	}
	return m_bIsConnect;
}

int CDrebClient::DPCall(int hook, int serial, DREB_D_NODEINFO dest,const char *data, int datalen,int cZip, DREB_HEAD &head, char *ansdata)
{
	int ret;
	ret = SendData(hook,serial,0,CMD_DPCALL,dest,data,datalen,cZip);
	if (ret != datalen)
	{
// 		if (!IsConnect())
// 		{
// 			Connect();
// 		}
		return -1;
	}
	while (true)
	{
		m_nRcvLen = sizeof(m_sRcvBuffer);
		ret = ReceveData(head,(unsigned char *)m_sRcvBuffer,m_nRcvLen,m_nTimeOut);
		if (ret <=0)
		{
			return ret;
		}
		if (head.a_Ainfo.a_nRetCode == SUCCESS && head.cDrebAffirm == 1)
		{
			continue;
		}
		else if (head.a_Ainfo.a_nRetCode != SUCCESS)
		{
			if (head.nLen>0)
			{
				memcpy(ansdata,m_sRcvBuffer,head.nLen);
			}
			return head.a_Ainfo.a_nRetCode;
		}
		memcpy(ansdata,m_sRcvBuffer,m_nRcvLen);
		return ret;
	}
	return ret;
}

int CDrebClient::DPACall(int hook, int serial, DREB_D_NODEINFO dest, const char *data, int datalen,int cZip)
{
	int ret;
	ret = SendData(hook,serial,0,CMD_DPACALL,dest,data,datalen,cZip);
	if (ret != datalen)
	{
// 		if (!IsConnect())
// 		{
// 			Connect();
// 		}
		return -1;
	}
	DREB_HEAD head;
	m_nRcvLen = sizeof(m_sRcvBuffer);
	ret = ReceveData(head,(unsigned char *)m_sRcvBuffer,m_nRcvLen,m_nTimeOut);
	if (ret <=0)
	{
		return ret;
	}
	if (head.a_Ainfo.a_nRetCode == SUCCESS && head.cDrebAffirm == 1)
	{
		return 100;
	}
	else if (head.a_Ainfo.a_nRetCode != SUCCESS)
	{
		return head.a_Ainfo.a_nRetCode;
	}
	return ret;
}

int CDrebClient::DPPush(int hook, int serial, DREB_D_NODEINFO dest, const char *data, int datalen,int cZip)
{
	int ret;
	ret = SendData(hook,serial,0,CMD_DPPUSH,dest,data,datalen,cZip);
	if (ret != datalen)
	{
// 		if (!IsConnect())
// 		{
// 			Connect();
// 		}
		return -1;
	}
	return ret;
}

int CDrebClient::DPPost(int hook, int serial, DREB_D_NODEINFO dest, const char *data, int datalen,int cZip)
{
	int ret;
	ret = SendData(hook,serial,0,CMD_DPPOST,dest,data,datalen,cZip);
	if (ret != datalen)
	{
// 		if (!IsConnect())
// 		{
// 			Connect();
// 		}
		return -1;
	}
	DREB_HEAD head;
	m_nRcvLen = sizeof(m_sRcvBuffer);
	ret = ReceveData(head,(unsigned char *)m_sRcvBuffer,m_nRcvLen,m_nTimeOut);
	if (ret <=0)
	{
		return ret;
	}
	if (head.a_Ainfo.a_nRetCode == SUCCESS && head.cDrebAffirm == 1)
	{
		return 100;
	}
	else if (head.a_Ainfo.a_nRetCode != SUCCESS)
	{
		return head.a_Ainfo.a_nRetCode;
	}
	return ret;
}

int CDrebClient::DPBC(int hook, int serial,DREB_D_NODEINFO dest, const char *data, int datalen,int cZip)
{
	int ret;
	DREB_D_NODEINFO destdreb;
	destdreb.d_nNodeId = dest.d_nNodeId;
	destdreb.d_cNodePrivateId = dest.d_cNodePrivateId;
	destdreb.d_nSvrMainId = dest.d_nSvrMainId;
	destdreb.d_cSvrPrivateId = dest.d_cSvrPrivateId;
	destdreb.d_nServiceNo = dest.d_nServiceNo;
	ret = SendData(hook,serial,0,CMD_DPBC,destdreb,data,datalen,cZip);
	if (ret != datalen)
	{
// 		if (!IsConnect())
// 		{
// 			Connect();
// 		}
		return -1;
	}
	DREB_HEAD head;
	m_nRcvLen = sizeof(m_sRcvBuffer);
	ret = ReceveData(head,(unsigned char *)m_sRcvBuffer,m_nRcvLen,m_nTimeOut);
	if (ret <=0)
	{
		return ret;
	}
	if (head.a_Ainfo.a_nRetCode == SUCCESS && head.cDrebAffirm == 1)
	{
		return 100;
	}
	else if (head.a_Ainfo.a_nRetCode != SUCCESS)
	{
		return head.a_Ainfo.a_nRetCode;
	}
	return ret;
}

int CDrebClient::DPABC(int hook, int serial,int gateindex,DREB_D_NODEINFO dest, const char *data, int datalen,int cZip,int nextno)
{
	int ret;
	DREB_D_NODEINFO destdreb;
	destdreb.d_nNodeId = dest.d_nNodeId;
	destdreb.d_cNodePrivateId = dest.d_cNodePrivateId;
	destdreb.d_nSvrMainId = dest.d_nSvrMainId;
	destdreb.d_cSvrPrivateId = dest.d_cSvrPrivateId;
	destdreb.d_nServiceNo = dest.d_nServiceNo;
	ret = SendData(hook,serial,gateindex,CMD_DPABC,destdreb,data,datalen,cZip,nextno);
	if (ret != datalen)
	{
// 		if (!IsConnect())
// 		{
// 			Connect();
// 		}
		return -1;
	}
	return ret;
}

void CDrebClient::GetDrebHead(DREB_HEAD &head)
{
	memcpy(&head,&m_head,sizeof(DREB_HEAD));
}
// bool CDrebClient::UnzipBuf(int IsZipEncrypt, char *buf,int &buflen)
// {
// 	char tmpbuf[DREBBUFSIZE];
// 	unsigned int dlen;
// 	
// 	memset(tmpbuf,0,sizeof(tmpbuf));
// 	
// 	switch (IsZipEncrypt)
// 	{
// 		case 1:
// 			if (encode.unencryptchar(buf,buflen,ENCODEKEY)<0)
// 			{
// 				return false;
// 			}
// 			break;
// 		case 2:
// 			dlen= sizeof(tmpbuf);
// 			if (!Uncompress((unsigned char *)tmpbuf,&dlen,(unsigned char *)buf,buflen))
// 			{
// 				return false;
// 			}
// 			memcpy(buf,tmpbuf,dlen);
// 			buflen = dlen;
// 			buf[buflen]=0;
// 			break;
// 		case 3:
// 			if (encrypt.unencrypt64(buf,buflen,DESENCRYPTKEY)<0)
// 			{
// 				return false;
// 			}
// 			break;
// 		case 4:
// 			dlen= sizeof(tmpbuf);
// 			if (!Uncompress((unsigned char *)tmpbuf,&dlen,(unsigned char *)buf,buflen))
// 			{
// 				return false;
// 			}
// 			memcpy(buf,tmpbuf,dlen);
// 			buflen = dlen;
// 			buf[buflen]=0;
// 			if (encrypt.unencrypt64(buf,buflen,DESENCRYPTKEY)<0)
// 			{
// 				return false;
// 			}
// 			break;
// 		default:
// 			break;
// 	}
// 	return true;
// }
// bool CDrebClient::ZipBuf(int IsZipEncrypt,char *buf,int &buflen)
// {
// 	CEncode encode;
// 	Cencrypt encrypt;
// 	char tmpbuf[DREBBUFSIZE];
// 	
// 	unsigned int dlen;
// 	
// 	memset(tmpbuf,0,sizeof(tmpbuf));
// 	
// 	switch (IsZipEncrypt)
// 	{
// 	case 1:
// 		if (encode.encryptchar(buf,buflen,ENCODEKEY)<0)
// 		{
// 			return false;
// 		}
// 		break;
// 	case 2:
// 		memcpy(tmpbuf,buf,buflen);
// 		dlen = sizeof(tmpbuf);
// 		if (!Compress((unsigned char *)buf,&dlen,(unsigned char *)tmpbuf,buflen))
// 		{
// 			return false;
// 		}
// 		buflen = dlen;
// 		break;
// 	case 3:
// 		if (encrypt.encrypt64(buf,buflen,DESENCRYPTKEY)<0)
// 		{
// 			return false;
// 		}
// 		break;
// 	case 4:
// 		if (encrypt.encrypt64(buf,buflen,DESENCRYPTKEY)<0)
// 		{
// 			return false;
// 		}
// 		memcpy(tmpbuf,buf,buflen);
// 		dlen = sizeof(tmpbuf);
// 		if (!Compress((unsigned char *)buf,&dlen,(unsigned char *)tmpbuf,buflen))
// 		{
// 			return false;
// 		}
// 		buflen = dlen;
// 		break;
// 	default:
// 		break;
// 	}
// 	return true;
// }

int CDrebClient::Monitor_Dreb(int hook, int serial, DREB_D_NODEINFO dest,const char *data, int datalen,int cZip, DREB_HEAD &head, char *ansdata)
{
	int ret;
	ret = SendData(hook,serial,0,CMD_MONITOR_DREB,dest,data,datalen,cZip);
	if (ret != datalen)
	{
// 		if (!IsConnect())
// 		{
// 			Connect();
// 		}
		return -1;
	}
	while (true)
	{
		m_nRcvLen = sizeof(m_sRcvBuffer);
		ret = ReceveData(head,(unsigned char *)m_sRcvBuffer,m_nRcvLen,m_nTimeOut);
		if (ret <=0)
		{
			return ret;
		}
		if (head.a_Ainfo.a_nRetCode == SUCCESS && head.cDrebAffirm == 1)
		{
			continue;
		}
		else if (head.a_Ainfo.a_nRetCode != SUCCESS)
		{
			if (head.nLen>0)
			{
				memcpy(ansdata,m_sRcvBuffer,head.nLen);
			}
			return head.a_Ainfo.a_nRetCode;
		}
		memcpy(ansdata,m_sRcvBuffer,m_nRcvLen);
		return ret;
	}
	return ret;
}
int CDrebClient::Monitor_Bpc(int hook, int serial, DREB_D_NODEINFO dest,const char *data, int datalen,int cZip, DREB_HEAD &head, char *ansdata)
{
	int ret;
	ret = SendData(hook,serial,0,CMD_MONITOR_BPC,dest,data,datalen,cZip);
	if (ret != datalen)
	{
// 		if (!IsConnect())
// 		{
// 			Connect();
// 		}
		return -1;
	}
	while (true)
	{
		m_nRcvLen = sizeof(m_sRcvBuffer);
		ret = ReceveData(head,(unsigned char *)m_sRcvBuffer,m_nRcvLen,m_nTimeOut);
		if (ret <=0)
		{
			return ret;
		}
		if (head.a_Ainfo.a_nRetCode == SUCCESS && head.cDrebAffirm == 1)
		{
			continue;
		}
		else if (head.a_Ainfo.a_nRetCode != SUCCESS)
		{
			if (head.nLen>0)
			{
				memcpy(ansdata,m_sRcvBuffer,head.nLen);
			}
			return head.a_Ainfo.a_nRetCode;
		}
		memcpy(ansdata,m_sRcvBuffer,m_nRcvLen);
		return ret;
	}
	return ret;
}



// 函数名: IsConnect
// 编程  : 王明松 2009-12-2 15:13:30
// 返回  : 0 false 1 true 
// 描述  : 是否连接
int BFDREBAPIC_IsConnect()
{
	 return g_pDrebClient.IsConnect();
}

// 函数名: Receve
// 编程  : 王明松 2009-11-26 16:16:19
// 返回  : int >0实际收到的数据长度 =0在指定时间内未收到数据  <0失败 -100未连接 -1连接断开 -2通讯平台应答数据不符 -3CRC错误
// 参数  : DREB_HEAD &head  通讯平台通讯头 
// 参数  : char *data       接收到的数据 对应head->cZip解开后的明文数据,长度为head.nLen,自定义除外
// 参数  : int timeout      接收数据超时时间
// 描述  : 接收数据，注意返回值可能和head.nLen不等，head.nLen是解开后的明文数据
int BFDREBAPIC_ReceveData(DREB_HEAD& head, unsigned char* data, unsigned int& datalen, int timeout)
{
	return g_pDrebClient.ReceveData(head,data,datalen,timeout);
}


// 函数名: Close
// 编程  : 王明松 2009-11-26 16:16:10
// 返回  : void 
// 描述  : 关闭连接
void BFDREBAPIC_Close()
{
	return g_pDrebClient.Close();
}

// 函数名: Connect
// 编程  : 王明松 2009-11-26 16:15:58
// 返回  : int 	 0 false 1 true
// 描述  : 连接通讯平台
int BFDREBAPIC_Connect()
{
	return g_pDrebClient.Connect();
}

// 函数名: Init
// 编程  : 王明松 2009-11-26 14:45:45
// 返回  : 0 false 1 true 
// 参数  : const  char *ip 要连接的通讯平台ip
// 参数  : short port 要连接的通讯平台端口
// 参数  : int   timeout 接收超时 毫秒
// 描述  : 设置连接的通讯平台参数
int BFDREBAPIC_Init(const  char* ip, short port, int timeout)
{
	return g_pDrebClient.Init(ip,port,timeout);
}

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
// 参数  : int nextno  后续包序号
// 描述  : 发送数据
int BFDREBAPIC_SendData(int hook, int serial, int gateindex, int cmd, DREB_D_NODEINFO dest, const char* data, int datalen, int cZip, int nextno)
{
	return g_pDrebClient.SendData(hook,serial,gateindex,cmd,dest,data,datalen,cZip,nextno);
}