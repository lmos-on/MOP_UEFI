#ifndef LIBC_SOCKET_H
#define LIBC_SOCKET_H

/* ----------------------------------------------------------------------------
 *  MOP OS - userspace libc: POSIX-ish sockets (Step 8.1)
 *
 *  Thin wrappers over SYS_SOCKET..SYS_CLOSE (kernel numbers 20..24).  The
 *  ABI is errno-less and deliberately small:
 *    AF_INET = 2, SOCK_STREAM = 1, SOCK_DGRAM = 2 (host byte order
 *    throughout the sockaddr - ports and addresses are NOT byte-swapped by
 *    these wrappers, unlike BSD).
 *    socket()  -> fd >= 2, or -1.  (0/1 stay console stdin/stdout.)
 *    connect() -> 0, or -1 (TCP: handshake incl. ARP; UDP: store default;
 *                RAW: no-op 0).
 *    send()    -> bytes, or -1.  `flags` is accepted but always 0-semantics.
 *                RAW TX is unsupported (always -1: capture-only).
 *    recv()    -> bytes; 0 = orderly EOF (TCP, closed+drained); -1 = empty
 *                (poll again) or error.  `flags` likewise ignored.
 *                RAW recv returns the oldest unread Ethernet frame
 *                (truncated to the buffer when smaller).
 *    close()   -> 0, or -1.  TCP close runs a bounded graceful FIN exchange.
 * ------------------------------------------------------------------------- */

#define AF_INET      2
#define AF_PACKET    17
#define SOCK_STREAM  1
#define SOCK_DGRAM   2
#define SOCK_RAW     3

typedef unsigned int socklen_t;

struct sockaddr {
    unsigned short sa_family;
    char           sa_data[14];
};

struct sockaddr_in {
    unsigned short sin_family;   /* AF_INET (host order)                      */
    unsigned short sin_port;     /* host order (ABI simplification, see above)*/
    unsigned int   sin_addr;     /* host order u32                            */
    char           sin_zero[8];
};

int     socket(int domain, int type, int protocol);
int     connect(int sockfd, struct sockaddr* addr, socklen_t addrlen);
long    send(int sockfd, const void* buf, unsigned long len, int flags);
long    recv(int sockfd, void* buf, unsigned long len, int flags);
int     close(int fd);

#endif /* LIBC_SOCKET_H */