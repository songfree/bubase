#ifndef BUBASE_AIO_SOCKET_IO_H
#define BUBASE_AIO_SOCKET_IO_H

#include "BF_Socket.h"
#include <errno.h>

// Private to the AIO implementation. Keep CBF_SocketTcp's public contract unchanged.
// Sockets must already be nonblocking. Retry EINTR, distinguish EOF from would-block.
namespace aioio
{
enum
{
	IO_ERROR = -1,
	IO_WOULDBLOCK = -2,
	IO_CLOSED = 0
};

inline int Receive(SOCKET_HANDLE socket, char *buffer, unsigned int size)
{
	if (buffer == NULL || size == 0 || socket == INVALID_SOCKET)
	{
		return IO_ERROR;
	}
	while (true)
	{
		const int length = recv(socket, buffer, size, 0);
		if (length >= 0)
		{
			return length;
		}
#ifdef _WINDOWS
		const int error = WSAGetLastError();
		if (error == WSAEINTR)
#else
		const int error = errno;
		if (error == EINTR)
#endif
		{
			continue;
		}
#ifdef _WINDOWS
		if (error == WSAEWOULDBLOCK)
#else
		if (error == EWOULDBLOCK || error == EAGAIN)
#endif
		{
			return IO_WOULDBLOCK;
		}
		return IO_ERROR;
	}
}

inline int Send(SOCKET_HANDLE socket, const char *buffer, unsigned int size)
{
	if (buffer == NULL || size == 0 || socket == INVALID_SOCKET)
	{
		return IO_ERROR;
	}
	while (true)
	{
		int flags = 0;
#ifdef MSG_NOSIGNAL
		flags = MSG_NOSIGNAL;
#endif
		const int length = send(socket, buffer, size, flags);
		if (length >= 0)
		{
			return length;
		}
#ifdef _WINDOWS
		const int error = WSAGetLastError();
		if (error == WSAEINTR)
#else
		const int error = errno;
		if (error == EINTR)
#endif
		{
			continue;
		}
#ifdef _WINDOWS
		if (error == WSAEWOULDBLOCK)
#else
		if (error == EWOULDBLOCK || error == EAGAIN)
#endif
		{
			return IO_WOULDBLOCK;
		}
		return IO_ERROR;
	}
}
} // namespace aioio
#endif
