#include "public.h"
#include "minilzo.h"
#include <stdlib.h>
#include "BF_Zip.h"

#ifdef _DEBUG
#undef THIS_FILE
static char THIS_FILE[] = __FILE__;
#define new DEBUG_NEW
#endif

#define HEAP_ALLOC(var,size) long __LZO_MMODEL var [ ((size) + (sizeof(long) - 1)) / sizeof(long) ]

namespace
{
// 压缩和解压共享同一个初始化入口；C++11 保证局部 static 只初始化一次，
// 其余线程等待初始化完成，避免 lzo_init() 内部的全局自检数据发生竞争。
bool EnsureLzoInitialized()
{
    static const bool initialized = (lzo_init() == LZO_E_OK);
    return initialized;
}
}

// 函数名: BF_Compress
// 编程  : 王明松 2012-4-20 16:18:10
// 返回  : bool  true：成功，false压缩失败。
// 参数  : unsigned char * destbuf 压缩后的数据，
// 参数  : unsigned int * destlen  压缩前为destbuf 的容量，必须 >= srbuflen + srbuflen/16 + 64 + 3
// 参数  : unsigned char * srbuf   压缩前的数据  
// 参数  : int srbuflen            srbuf中数据的长度
// 描述  : 压缩数据
bool BF_Compress(unsigned char* destbuf, unsigned int* destlen, unsigned char* srbuf, int srbuflen)
{
    static_assert(sizeof(lzo_uint) == sizeof(unsigned int), "lzo_uint 必须是 32 位");
    if (!destbuf || !destlen || !srbuf || srbuflen <= 0 || !EnsureLzoInitialized())
        return false;

    const lzo_uint bound = (lzo_uint)srbuflen + (lzo_uint)srbuflen / 16 + 64 + 3;

    if (*destlen < bound)
        return false;
    // LZO 压缩会修改字典；工作区由当前线程独占，并在该线程内重复使用。
    // long 数组维持原有对齐方式，避免每个报文分配内存或争用全局互斥锁。
    static thread_local HEAP_ALLOC(wrkmem, LZO1X_1_MEM_COMPRESS);
    if (lzo1x_1_compress(srbuf, (lzo_uint)srbuflen, destbuf, destlen, wrkmem) != LZO_E_OK)
        return false;

    return true;
}

// 函数名: BF_Uncompress
// 编程  : 王明松 2012-4-20 16:18:15
// 返回  : bool  true：成功，false解压缩失败。
// 参数  : unsigned char* destbuf   解压缩后的数据
// 参数  : unsigned int * destlen   解压缩前为destbuf的大小，必须大于srbuflen，解压缩后为解压缩的长度
// 参数  : unsigned char* srbuf     解压缩前的数据
// 参数  : int srbuflen             srbuf中数据的长度
// 描述  : 解压缩数据
bool BF_Uncompress(unsigned char *destbuf, unsigned int *destlen, unsigned char *srbuf, int srbuflen)
{
	if (destbuf == NULL || destlen == NULL || srbuf == NULL || srbuflen <= 0 || *destlen == 0 ||
	    !EnsureLzoInitialized())
	{
		return false;
	}
	// Input length is unrelated to destination capacity; do not memset by srbuflen.
	// Publish the output length only on success, so a failed retry keeps its capacity.
	lzo_uint outlen = *destlen;
	if (lzo1x_decompress_safe(srbuf, (lzo_uint)srbuflen, destbuf, &outlen, NULL) != LZO_E_OK)
	{
		return false;
	}
	*destlen = (unsigned int)outlen;
	return true;
}
