#ifndef LIBC_SYSCALL_H
#define LIBC_SYSCALL_H

/* ----------------------------------------------------------------------------
 *  MOP OS - userspace libc: syscall layer (Step 5.3)
 *
 *  The same register convention the kernel documents in syscall.h: the call
 *  number travels in RAX, arguments in RDI/RSI/RDX (System V), and RCX/R11
 *  are clobbered by the `syscall` instruction itself.  Kernel native numbers
 *  are re-exported here so the libc and the 5.3 binaries never hand-encode
 *  magic numbers.
 * ------------------------------------------------------------------------- */

#define SYS_WRITE   0     /* sys_write(fd, buf, len)   -> printf engine        */
#define SYS_READ    1     /* sys_read(fd, buf, len)    -> 0 = EOF (stdin)      */
#define SYS_FORK    2     /* sys_fork()                -> child pid / 0 / -1   */
#define SYS_EXEC    3     /* sys_exec(path, argv, env)-> run a new image       */
#define SYS_EXIT    4     /* sys_exit(code)            -> terminate the process*/
#define SYS_WAIT    5     /* sys_wait(&status)         -> reaped child pid     */
#define SYS_GETPID  6     /* sys_getpid()              -> this process id      */

/* Step 8.1 Ring-3 sockets (see libc/socket.h for the wrappers). */
#define SYS_SOCKET  20    /* socket(domain, type, proto) -> fd >= 2            */
#define SYS_CONNECT 21    /* connect(fd, sockaddr*, len) -> 0 / -1             */
#define SYS_SEND    22    /* send(fd, buf, len, flags)   -> bytes / -1         */
#define SYS_RECV    23    /* recv(fd, buf, len, flags)   -> bytes / 0 EOF / -1 */
#define SYS_CLOSE   24    /* close(fd)                   -> 0 / -1              */

/* Step 13.0 GUI-agnostic HAL/DRI (Ring-0 infrastructure only) */
#define SYS_MAP_FRAMEBUFFER  33   /* sys_map_framebuffer(fb_info*) -> user VA or -1 */
#define SYS_GET_EVENT        34   /* sys_get_event(event_t*) -> 0 or -1 (empty)     */
#define SYS_SET_GUI_MODE     35   /* sys_set_gui_mode(0|1) -> 0                     */

/* Ring-3 file access: dm.elf reads /hello.ko.signed from the initrd and
 * delivers it to SYS_LOAD_MODULE (kernel/events/syscall_ext.h). */
#define SYS_OPEN_FILE    38   /* long sys_open_file(const char* path) -> fd / -1 */
#define SYS_READ_FILE    39   /* long sys_read_file(int fd, void* buf, uint64_t len) -> bytes / 0 EOF / -1 */
#define SYS_CLOSE_FILE   40   /* long sys_close_file(int fd) -> 0 / -1 */

/* One argument-passing syscall trampoline (num=a1=a2=a3-style callers). */
long syscall4(long num, long a1, long a2, long a3);

#endif /* LIBC_SYSCALL_H */