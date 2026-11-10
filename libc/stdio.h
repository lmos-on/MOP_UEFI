#ifndef LIBC_STDIO_H
#define LIBC_STDIO_H

#include <stddef.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - userspace libc: console I/O (Step 5.3)
 *
 *  printf/putchar/puts render into a static buffer and hand the whole line to
 *  SYS_WRITE in ONE syscall, so the kernel-side [SYS] log stamp appears once
 *  per printf call instead of once per character.  The kernel write handler
 *  converts '\n'/'\r' to spaces, mirroring what fork_test saw; 5.3 binaries
 *  terminate each logical line with "\r\n" so the serial log stays legible.
 * ------------------------------------------------------------------------- */

int  putchar(int c);
int  puts(const char* s);
void printf(const char* fmt, ...);
int  snprintf(char* buf, size_t size, const char* fmt, ...);

/* Thin stdio-side syscall bindings (fd 0 = stdin, fd 1 = console). */
long read(int fd, void* buf, long len);
long write(int fd, const void* buf, long len);

#endif /* LIBC_STDIO_H */