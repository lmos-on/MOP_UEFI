#include <stdint.h>
#include "syscall.h"
#include "socket.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - userspace libc: socket wrappers (Step 8.1)
 * ------------------------------------------------------------------------- */

int socket(int domain, int type, int protocol)
{
    return (int)syscall4(SYS_SOCKET, domain, type, protocol);
}

int connect(int sockfd, struct sockaddr* addr, socklen_t addrlen)
{
    return (int)syscall4(SYS_CONNECT, sockfd, (long)addr, addrlen);
}

long send(int sockfd, const void* buf, unsigned long len, int flags)
{
    (void)flags;
    return syscall4(SYS_SEND, sockfd, (long)buf, (long)len);
}

long recv(int sockfd, void* buf, unsigned long len, int flags)
{
    (void)flags;
    return syscall4(SYS_RECV, sockfd, (long)buf, (long)len);
}

int close(int fd)
{
    return (int)syscall4(SYS_CLOSE, fd, 0, 0);
}