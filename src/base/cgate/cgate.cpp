
#include "public.h"
#include "ShareMemory.h"
#include "BF_AIO.h"
#include "BF_Md5.h"
#include "BF_Tools.h"
#include "GateWay.h"


#ifdef WIN32
#ifdef _DEBUG
#pragma comment(lib, "bf_aiod.lib") 
#pragma comment(lib, "bf_dbpubd.lib") 
#pragma comment(lib, "bf_kerneld.lib") 
#pragma comment(lib, "bf_drebapid.lib") 
#pragma message("Automatically linking with  bf_kerneld.lib bf_dbpubd.lib bf_drebapid.lib")
#else
#pragma comment(lib, "bf_aio.lib") 
#pragma comment(lib, "bf_dbpub.lib") 
#pragma comment(lib, "bf_kernel.lib") 
#pragma comment(lib, "bf_drebapi.lib") 
#pragma message("Automatically linking with  bf_kernel.lib bf_dbpub.lib bf_drebapi.lib")
#endif
#endif

char *g_pExitFlag=NULL;
int  g_pRunFlag=1;

CGateWay   g_pGWRun;

char g_VERSION[20];


#ifndef _WINDOWS

typedef void Sigfunc(int);
Sigfunc * Signal_proc(int signo, Sigfunc *func);
Sigfunc* Signal_proc(int signo, Sigfunc* func)
{
	struct sigaction act, oact;
	act.sa_handler = func;
	sigemptyset(&act.sa_mask);
	act.sa_flags = SA_RESTART;
	
	if(signo == SIGALRM) 
	{
#ifdef SA_INTERRUPT
		act.sa_flags |= SA_INTERRUPT;   /* SunOS 4.x */
#endif
	} 
	else 
	{
#ifdef SA_RESTART
		act.sa_flags |= SA_RESTART;   /* SVR4, 4.4BSD */
#endif
	}
	
	if(sigaction(signo, &act, &oact) <0)
	{
		return(SIG_ERR);
	}
	return(oact.sa_handler);
}

void sig_int(int signo)
{
	switch(signo)
	{
		case SIGHUP:  //1  Hangup detected on controlling terminal or death of controlling process
			printf("SIGHUP信号%d\n",signo);
			break;
		case SIGINT:  //2 当键盘按下CTRL+C从shell中发出信号，信号被传递给shell中前台运行的进程，对应该信号的默认操作是中断 (INTERRUPT) 该进程。
			printf("SIGINT信号%d\n",signo);
			g_pRunFlag = 0;
			break;
		case SIGQUIT: //3  当键盘按下CTRL+\从shell中发出信号，信号被传递给shell中前台运行的进程，对应该信号的默认操作是退出 (QUIT) 该进程。
			printf("SIGQUIT信号%d\n",signo);
			g_pRunFlag = 0;
			break;
		case SIGILL: //4  Illegal Instruction
			printf("SIGILL信号%d\n",signo);
			g_pRunFlag = 0;
			break;
		case SIGABRT: //6  Abort signal from abort(3)
			printf("SIGABRT信号%d\n",signo);
			break;
		case SIGFPE://8 Floating point exception
			printf("SIGFPE信号%d\n",signo);
			break;
		case SIGKILL: //9  kill进程   Kill signal
			printf("SIGKILL信号%d\n",signo);
			g_pRunFlag = 0;
			break;
		case SIGSEGV: // 11 Invalid memory reference
			printf("SIGSEGV信号%d\n",signo);
			break;
		case SIGPIPE:// 13 Broken pipe: write to pipe with no readers
			printf("SIGPIPE信号%d\n",signo);
			break;
		case SIGALRM:// 14 起到定时器的作用，通常是程序在一定的时间之后才生成该信号。
			printf("SIGALRM信号%d\n",signo);
			break;
		case SIGTERM:// 15 Termination signal
			printf("SIGTERM信号%d\n",signo);
			g_pRunFlag = 0;
			break;
		case SIGUSR1: // 30,10,16 User-defined signal 1
			printf("SIGUSR1信号%d\n",signo);
			break;
		case SIGUSR2:// 31,12,17 User-defined signal 2
			printf("SIGUSR2信号%d\n",signo);
			break;
		case SIGCHLD: // 20,17,18  Child stopped or terminated
			printf("SIGCHLD信号%d\n",signo);
			break;
		case SIGSTOP:// 17,19,23  Stop process
			printf("SIGSTOP信号%d\n",signo);
			break;
		case SIGBUS:// 10,7,10  Bus error (bad memory access)
			printf("SIGBUS信号%d\n",signo);
			break;
// 		case SIGCLD:  // -,-,18   A synonym for SIGCHLD
// 			printf("SIGCLD信号%d",signo);
// 			break;
		default:
			printf("信号%d",signo);
			break;
	}
// 	if ((signo == 2) || (signo == 4) || (signo == 15)  ) 
// 	{
// 		g_bIsExit = true;
// 	}
}
void sig_usr1(int signo)
{
}

void sig_hup(int signo)
{
}
#endif

int main(int argc, char* argv[])
{
	//打开一块共享内存
	char shmname[200];
	char confile[200];
	memset(shmname,0,sizeof(shmname));
	memset(confile,0,sizeof(confile));
	CShareMemory pShare;
    memset(g_VERSION, 0, sizeof(g_VERSION));
    sprintf(g_VERSION, "2.0.6 %s", __DATE__);
	if (argc == 1)
	{
		printf("cgate %s build [%s %s] 命令行参数说明:\n",g_VERSION,__DATE__,__TIME__);
		printf("               不带参数 后台运行 配置文件为bfcgate.xml \n");
		printf("               stop/STOP  退出bfdreb \n");
		printf("               -cf  前台运行 \n");
		printf("               -cb  后台运行 无-c时默认为后台运行 \n");
		printf("               -m   设置共享内存参数 \n");
		printf("               -ml  设置日志级别   -ml5设置日志级别为5，即调试 \n");
		printf("               -md  设置DATA日志级别   -md5设置DATA日志级别为5，即调试 \n");
		printf("               -mq  退出正在运行的程序 \n");
		printf("               -f   设置配置文件 -ftmc.xml配置文件为tmc.xml  默认配置文件为bfcgate.xml \n");
		printf("               -q   退出 \n");
	}
	
	CBF_Tools::GetModuleNamePath(argv,g_pGWRun.g_pRes.g_sCurPath,g_pGWRun.g_pRes.g_sModulePath,g_pGWRun.g_pRes.g_sModuleName);
	
#ifdef _WINDOWS
	CBF_Md5 md5class;
	sprintf(shmname,"%s\\cgate",g_pGWRun.g_pRes.g_sCurPath);
	md5class.Update(shmname);
	sprintf(shmname,"cgate_%s",md5class.ToString().c_str());
#else
	sprintf(shmname,"%s/cgate",g_pGWRun.g_pRes.g_sCurPath);
#endif
	


	g_pExitFlag = (char *)pShare.Open(shmname,4);
	if (g_pExitFlag == NULL)
	{
		printf("打开共享内存错\n");
		return -1;
	}
#ifdef _WINDOWS
	printf("共享内存id[%d] 运行标志[%d] 缓冲大小[%ld]\n",pShare.m_shmid,g_pExitFlag[0],DREBBUFSIZE);
#else
	printf("共享内存id[%d] 文件索引ID[%s] 运行标志[%d] 缓冲大小[%ld]\n",pShare.m_shmid,pShare.m_szmsg,g_pExitFlag[0],DREBBUFSIZE);
#endif
	if (argc == 2 ) //检查是否为stop，兼容之前的情况
	{
		char para1[500];
		memset(para1,0,sizeof(para1));
		strcpy(para1,argv[1]);
		if (strcmp(para1,"stop") == 0 || strcmp(para1,"STOP") == 0 )
		{
			if (g_pExitFlag[0] == 1)
			{
				printf("退出正在运行的bfcgate...\n");
				g_pExitFlag[0] = 0;
			}
			else
			{
				printf("bfcgate已退出\n");
				g_pExitFlag[0] = 0;
			}
			return -1;
		}
	}
	//检查参数
	int i;
	bool isRunFront=false; //是否前台运行
	
	for (i=1; i< argc ; i++)
	{
		if (strncmp(argv[i],"-cf",3) == 0)
		{
			isRunFront = true;
		}
		if (strncmp(argv[i],"-cb",3) == 0)
		{
			isRunFront = false;
		}
		if (strncmp(argv[i],"-mq",3) == 0 || strncmp(argv[i],"-q",2) == 0)
		{
			if (g_pExitFlag[0]  == 1)
			{
				printf("退出正在运行的bfcgate...\n");
				g_pExitFlag[0] = 0;
			}
			else
			{
				printf("bfcgate已退出\n");
				g_pExitFlag[0] = 0;
			}
			return -1;
		}
		if (strncmp(argv[i],"-f",2) == 0)
		{
			strcpy(confile,argv[i]+2);
		}
		
		if (strncmp(argv[i],"-ml",3) == 0)
		{
			int loglevel ;
			printf("当前日志级别为%d,设置日志级别为 %d\n",g_pExitFlag[2],atoi(argv[i]+3));
			loglevel = atoi(argv[i]+3);
			g_pExitFlag[2] = loglevel;
			g_pExitFlag[1] = 2;
			return -1;
		}
		if (strncmp(argv[i],"-md",3) == 0)
		{
			int loglevel ;
			printf("当前日志级别为%d,设置日志级别为 %d\n",g_pExitFlag[3],atoi(argv[i]+3));
			loglevel = atoi(argv[i]+3);
			g_pExitFlag[3] = loglevel;
			g_pExitFlag[1] = 3;
			return -1;
		}
	}
	
	if (strlen(confile)<1)
	{
		sprintf(confile,"%s","bfcgate.xml");
	}
// 	if (g_pExitFlag[0]  == 1)
// 	{
// 		printf("程序正在运行，请先停止!\n");
// 		return -1;
// 	}
// 	else
// 	{
// 		printf("无程序正在运行，开始启动!\n");
// 	}
	if (!isRunFront) 
	{
		if (g_pExitFlag[0]  == 1)
		{
			printf("程序正在运行，请先停止!\n");
			return -1;
		}
		else
		{
			printf("无程序正在运行，开始启动!\n");
		}
	}
	else //在前台运行，不用判断共享内存标志
	{
		printf("开始启动!\n");
	}
	

	bool bisMonitor = false;
	
#ifndef _WINDOWS
	//在unix下在后台运行
	int ret;
	
	signal(SIGTTOU,SIG_IGN); 
	signal(SIGTTIN,SIG_IGN); 
	signal(SIGTSTP,SIG_IGN);
	if (!isRunFront)
	{
		if ( (ret=fork()) != 0) 
		{
			exit(0);
		}
	}
	Signal_proc(SIGHUP, sig_hup); //1  Hangup detected on controlling terminal or death of controlling process
	Signal_proc(SIGINT, sig_int); //2  当键盘按下CTRL+C从shell中发出信号，信号被传递给shell中前台运行的进程，对应该信号的默认操作是中断 (INTERRUPT) 该进程。
	Signal_proc(SIGQUIT,sig_int); //3  当键盘按下CTRL+\从shell中发出信号，信号被传递给shell中前台运行的进程，对应该信号的默认操作是退出 (QUIT) 该进程。
	Signal_proc(SIGILL,sig_int);   //4  Illegal Instruction
	signal(SIGABRT,SIG_IGN);  //6  Abort signal from abort(3)
	signal(SIGFPE,SIG_IGN);   //8 Floating point exception
	Signal_proc(SIGKILL,sig_int); //9  kill进程   Kill signal
	signal(SIGSEGV,SIG_IGN);  // 11 Invalid memory reference
	signal(SIGPIPE,SIG_IGN);  // 13 Broken pipe: write to pipe with no readers
	signal(SIGALRM, SIG_IGN); // 14 起到定时器的作用，通常是程序在一定的时间之后才生成该信号。
	Signal_proc(SIGTERM,sig_int); // 15 Termination signal
	Signal_proc(SIGUSR1, sig_usr1); // 30,10,16 User-defined signal 1
	Signal_proc(SIGUSR2, sig_usr1); // 31,12,17 User-defined signal 2
	signal(SIGCHLD,SIG_IGN);   // 20,17,18  Child stopped or terminated
	Signal_proc(SIGSTOP,sig_int);   // 17,19,23  Stop process
	Signal_proc(SIGBUS, sig_int); // 10,7,10  Bus error (bad memory access)
	signal(SIGCLD,SIG_IGN);  // -,-,18   A synonym for SIGCHLD
#endif	

    // stop、日志设置等控制命令已在上面处理，不竞争正在运行实例的锁。
    // POSIX 的 fcntl 记录锁不会由 fork 子进程继承，因此后台模式必须由子进程加锁。
    // 前台和后台统一以此锁判断单实例；不依赖可能因异常退出而残留的共享内存运行标志。
    if (!pShare.Lock())
    {
        printf("无法取得bfcgate实例锁，同一目录可能已有实例运行，errno=%d\n", errno);
        return -1;
    }
    // 锁覆盖初始化、epoch 更新、运行及 OnStop；不要在 Init 成功后提前 Unlock。
    // main 返回时 pShare 析构关闭文件描述符；进程异常退出时由操作系统释放锁。
    printf("已取得bfcgate实例锁，开始启动!\n");
 	//将PID写入到文件中
	strcat(shmname,".pid");
	FILE *fp = fopen(shmname,"w");
	if (fp != NULL)
	{
#ifdef _WINDOWS
		sprintf(shmname,"PID[%d] 共享内存id[%d] 缓冲大小[%ld]",GetPid(),pShare.m_shmid,DREBBUFSIZE);
#else
		sprintf(shmname,"PID[%d] 共享内存id[%d] 文件索引ID[%s] 缓冲大小[%ld]",GetPid(),pShare.m_shmid,pShare.m_szmsg,DREBBUFSIZE);
#endif
		fwrite(shmname,1,strlen(shmname),fp);
		fclose(fp);
	}
	//读取配置文件
	if (!g_pGWRun.Init(confile))
	{
		printf("初始化失败 %s\n",g_pGWRun.GetErrMsg().c_str());
		return -1;
	}
	if (!g_pGWRun.Start())
	{
		printf("%s\n",g_pGWRun.GetErrMsg().c_str());
		return -1;
	}

	printf("启动bfcgate成功 %d\n",g_pGWRun.g_pRes.g_nPort);
	g_pExitFlag[0] = 1;
	g_pExitFlag[2] = ((CBF_LogClient *)g_pGWRun.g_pRes.g_pLog)->GetLogLevel();
	g_pExitFlag[3] = g_pGWRun.m_pDrebapi.GetDataLogLevel();
	while (true)
	{
		if (g_pRunFlag == 0)
		{
			printf("------begin exit bfcgate by signal.......\n");
			g_pExitFlag[0] = 0;
			g_pGWRun.Stop();
			printf("------exit bfcgate by signal ok !\n");
			SLEEP_SECONDS(5);
			return 0;
		}
		if (g_pExitFlag[0] != 1)
		{
			printf("------begin exit bfcgate.......\n");
			g_pGWRun.Stop();
			printf("------exit bfcgate ok !\n");
			SLEEP_SECONDS(5);
			return 0;
		}
		if (g_pExitFlag[1] >0) //日志参数有变动
		{
			if (g_pExitFlag[1] == 2)
			{
				((CBF_LogClient*)g_pGWRun.g_pRes.g_pLog)->SetLogLevel(g_pExitFlag[2]);
			}
			else if (g_pExitFlag[1] == 3)
			{
				((CBF_LogClient*)g_pGWRun.g_pRes.g_pLog)->SetLogLevel(g_pExitFlag[3]);
				g_pGWRun.m_pDrebapi.SetDataLogLevel(g_pExitFlag[3]);
				g_pGWRun.g_pRes.g_pGateLog.SetLogLevel(g_pExitFlag[3]);
			}
			g_pExitFlag[1] =0;
		}
		g_pGWRun.Monitor();
		SLEEP_SECONDS(5);
		
	}
	return 0;
}

