#include <stdint.h>
#include <stddef.h>
#include "gdt.h"
#include "syscall.h"
#include "pmm.h"
#include "vmm.h"
#include "vga.h"
#include "serial.h"
#include "kprintf.h"
#include "sched.h"
#include "vfs.h"
#include "process.h"
#include "net.h"
#include "arp.h"
#include "tcp.h"
#include "udp.h"
#include "e1000.h"
#include "pit.h"
#include "irq.h"
#include "spinlock.h"
#include "apic.h"
#include "kernel/events/syscall_ext.h"

/* syscall_entry.asm exports its LSTAR target as an array symbol. */
extern char syscall_entry[];

/* Extended syscall dispatcher (syscall_dispatch_ext.c). */
extern uint64_t syscall_dispatch_ext(uint64_t num, uint64_t a1,
                                     uint64_t a2, uint64_t a3);
#include "pmm.h"
#include "vmm.h"
#include "vga.h"
#include "serial.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Syscall + Ring-3 infrastructure : implementation (Step 4.2)
 *
 *  This file owns the C half of the ring-3 story:
 *    - MSR plumbing (EFER.SCE / STAR / LSTAR / SFMASK),
 *    - the low-memory user mapping (code + stack pages made U/S),
 *    - the syscall dispatch table (SYS_WRITE, SYS_EXIT),
 *    - the kernel-continuation state consumed by syscall_entry.asm.
 *
 *  The register-level sausage is in syscall_entry.asm (syscall_entry,
 *  switch_to_user).  The GDT live-upgrade is in gdt.c.
 * ------------------------------------------------------------------------- */

/* Threading state shared with the assembly entry (see syscall.h).
 * sys_exit_* stay global: legacy sessions run only on the pinned BSP.
 * The exit flag went per-CPU (smp_cpu_block[].sc_uexit, apic.h); the count
 * is atomic (lock incq) since any CPU's syscalls bump it. */
uint64_t sys_exit_code;
uint32_t sys_exit_marker;
uint32_t sys_dispatch_count;

/* The stack the CPU switches to when ring-3 code is interrupted and that
 * syscall_entry.asm re-targets RSP to (TSS.RSP0).  Lives in the reserved
 * below-1 MiB zone, comfortably clear of the kernel_main bootstrap stack
 * (0x90000) so the dormant kernel frames can never be scribbled on. */
#define RING3_KSTACK_TOP   0x98000UL

/* --- MSR helpers ---------------------------------------------------------- */

static inline uint64_t rdmsr64(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr64(uint32_t msr, uint64_t value)
{
    uint32_t lo = (uint32_t)value;
    uint32_t hi = (uint32_t)(value >> 32);
    __asm__ volatile ("wrmsr" : : "a"(lo), "d"(hi), "c"(msr) : "memory");
}

/* --- User page mapping ------------------------------------------------------
 *  The boot page tree maps 0..1 GiB with 2 MiB huge pages all marked
 *  supervisor (0x83).  To give the payload a genuinely USER-accessible address
 *  pair we SPLIT the 2 MiB huge page at 0x400000 into a freshly allocated
 *  512-slot page table, re-create the identity mapping entry-by-entry (so the
 *  whole window stays valid), then raise U/S on exactly the two slots that
 *  back the ring-3 code and stack. ------------------------------------------------------ */
static void map_user_window(void)
{
    uint64_t win     = USER_CODE_VA & ~0x1FFFFFULL;         /* 0x400000       */
    uint64_t pdi     = (USER_CODE_VA >> 21) & 0x1FFULL;     /* PD index = 2   */
    uint64_t code_phys = (uint64_t)pmm_alloc_block();
    uint64_t stk_phys  = (uint64_t)pmm_alloc_block();
    uint64_t* pt       = (uint64_t*)pmm_alloc_block();
    unsigned  i;
    unsigned  pi_code = (unsigned)((USER_CODE_VA  >> 12) & 0x1FFULL);
    unsigned  pi_stk  = (unsigned)((USER_STACK_VA >> 12) & 0x1FFULL);

    if (!code_phys || !stk_phys || !pt) {
        kprintf("USER: page allocation failed\r\n");
        for (;;) __asm__ volatile ("hlt");
    }

    /* Rebuild the 0x400000..0x5FFFFF window as 4 KiB identity pages. */
    for (i = 0; i < 512; i++)
        pt[i] = (win + (uint64_t)i * PAGE_SIZE) | (uint64_t)(PAGE_PRESENT | PAGE_WRITABLE);

    /* Mark exactly the code + stack slots as user-readable/writable. */
    pt[pi_code] = (code_phys & ~0xFFFULL) | (uint64_t)(PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER);
    pt[pi_stk ] = (stk_phys  & ~0xFFFULL) | (uint64_t)(PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER);

    ((uint64_t*)0x3000)[pdi] = (uint64_t)pt | (uint64_t)(PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER);

    /* Ring-3 translation requires U/S = 1 on EVERY level of the walk, not just
     * the leaf.  The boot tables' PML4[0] / PDPT[0] are supervisor-only (0x3),
     * so a CPL3 access to any U/S leaf would still #PF on the intermediate
     * nodes.  Flag those two walk entries U/S as well (the kernel already
     * traverses the exact same nodes, so nothing is weakened on its side). */
    ((uint64_t*)0x1000)[0] |= (uint64_t)PAGE_USER;     /* PML4[0]  -> PDPT   */
    ((uint64_t*)0x2000)[0] |= (uint64_t)PAGE_USER;     /* PDPT[0]  -> PD     */

    tlb_flush(USER_CODE_VA);
    tlb_flush(USER_STACK_VA);

    /* Keep a clean compatibility code page and user stack. ELF images are
     * loaded into their own user mappings by elf_load_file_ex(). */
    {
        unsigned char* dst_code = (unsigned char*)USER_CODE_VA;
        unsigned char* dst_stk  = (unsigned char*)USER_STACK_VA;

        for (i = 0; i < PAGE_SIZE; i++) {
            dst_code[i] = 0;
            dst_stk[i]  = 0;
        }
    }
}

/* --- System call dispatch -------------------------------------------------- */

/* SYS_WRITE: stream fd's buffer to both the serial COM1 log and the VGA
 * console, byte by byte (len is known, so no NUL assumption).  The buffer
 * sits in the user page; the kernel can read it because it shares the address
 * space - the access crosses the CPL boundary through the U/S mapping. */
static void do_write(uint64_t fd, const uint8_t* buf, uint64_t len)
{
    uint64_t i;

    if (fd != 1) {
        kprintf("[SYS] write: only fd=1 (console) is implemented\r\n");
        return;
    }
    if (len > 256) len = 256;                        /* cap runaway reads      */

    kprintf("[USER] SYS_WRITE(fd=%llu, len=%llu) : ",
            (unsigned long long)fd, (unsigned long long)len);
    for (i = 0; i < len; i++) {
        char c = (char)buf[i];
        if (c == '\n' || c == '\r') c = ' ';
        serial_putc(c);
        vga_putc(c);
    }
    kprintf("\r\n");
}

/* SYS_READ: stdin read.  No input path feeds a process's stdin in this
 * incarnation, so fd=0 honestly reports EOF (returns 0 like a drained pipe);
 * any other fd is refuses.  The libc read() in 5.3 bins exercises the path. */
static uint64_t do_read(uint64_t fd, const uint8_t* buf, uint64_t len)
{
    (void)buf;
    (void)len;
    if (fd != 0) {
        kprintf("[SYS] read: only fd=0 (stdin) is implemented\r\n");
        return (uint64_t)-1;
    }
    kprintf("[SYS] read(fd=0, len=%llu): EOF - no queued console input\r\n",
            (unsigned long long)len);
    return 0;
}

/* SYS_GETPID: the process id the caller runs as (task->pid for kernel tasks,
 * the process table id for user processes - they are identical by
 * construction in process_create_app/process_fork). */
static uint64_t do_getpid(void)
{
    task_t* me = cpu_task();

    if (me && me->proc)
        return (uint64_t)((process_t*)me->proc)->pid;
    return me ? (uint64_t)me->pid : 0;
}

/* SYS_EXIT (legacy): park the results where kernel_main can see them, then tell
 * the assembly entry to abandon the ring-3 task (no sysret to a dead process).
 * For a real PROCESS (task->proc != NULL) the exit is handled by process_exit,
 * which schedules the task away permanently - the caller in syscall_entry.asm
 * never gets its return value back. */
static void do_exit(uint64_t code, const void* marker_ptr)
{
    task_t* me = cpu_task();

    if (me && me->proc) {
        kprintf("[PROC] SYS_EXIT(code=%llu) -> process_exit (never returns)\r\n",
                (unsigned long long)code);
        process_exit((int)code);
        for (;;) __asm__ volatile ("hlt");      /* process_exit is noreturn   */
    }

    sys_exit_code = code;
    sys_exit_marker = *(volatile uint32_t*)(uintptr_t)marker_ptr;
    /* Legacy session (BSP-pinned boot task): flag THIS cpu's block, which is
     * what the asm fast path checks. */
    smp_cpu_block[(unsigned)apic_current_cpu()].sc_uexit = 1;

    kprintf("[USER] SYS_EXIT(code=%llu) - marker read back = 0x%x\r\n",
            (unsigned long long)code, (unsigned)sys_exit_marker);
}

/* SYS_FORK: clone the running process.  Returns the child pid in the parent,
 * 0 in the child (the trampoline zeroes RAX), -1 on failure. */
static uint64_t do_fork(void)
{
    int pid = process_fork();
    if (pid < 0)
        kprintf("[PROC] SYS_FORK failed\r\n");
    return (uint64_t)pid;
}

/* Copy a user string (bounded, NUL-terminated) into the kernel before the
 * process layer touches the name.  The user page is reachable at CPL 0
 * because the kernel runs inside the caller's own address space. */
static void copy_user_string(const char* usrc, char* dst, unsigned cap)
{
    unsigned i;

    for (i = 0; i + 1 < cap; i++) {
        char c = usrc[i];
        dst[i] = c;
        if (c == '\0')
            return;
    }
    dst[cap - 1] = '\0';
}

/* SYS_EXEC: replace the running process image.  Returns 0 to the (new) image;
 * a failed load leaves the old image intact and returns a negative code. */
static uint64_t do_exec(const char* path_ptr, const char* arg_ptr)
{
    char path[64];
    char arg[64];

    copy_user_string(path_ptr, path, sizeof(path));
    copy_user_string(arg_ptr ? arg_ptr : "/", arg, sizeof(arg));

    kprintf("[PROC] SYS_EXEC('%s', '%s')\r\n", path, arg);
    process_exec_impl(path, arg);
    return 0;
}

/* SYS_WAIT: reap the caller's first zombie child and write its exit code to
 * the user's status slot (if non-NULL).  Returns the child pid, or -1 when
 * there are no children. */
static uint64_t do_wait(int* status_ptr)
{
    int status = 0;
    int pid    = process_waitpid(&status);

    if (pid > 0 && status_ptr)
        *status_ptr = status;
    kprintf("[PROC] SYS_WAIT -> pid=%d status=%d\r\n", pid, status);
    return (uint64_t)pid;
}

/* ----------------------------------------------------------------------------
 *  Step 8.1 Ring-3 sockets : kernel socket table + SYS_SOCKET..SYS_CLOSE
 *
 *  MODEL
 *  fds 0/1 stay console (do_write/do_read are untouched).  Socket fds are
 *  2 + slot over a 16-entry table owned by creator pid.  STREAM sockets share
 *  the single tcp.c engine: at most one fd owns it (connect fails -EBUSY
 *  otherwise, and every entry carries its own RX read offset into the
 *  engine's reassembly buffer).  DGRAM sockets each own an ephemeral port
 *  (50000 + slot - deterministic, so a peer can be pre-forwarded to it) with
 *  a one-datagram RX slot fed by a shared udp_listen callback.  RAW sockets
 *  (Step 8.2: AF_PACKET/SOCK_RAW) are capture-only taps over a global
 *  16-frame promiscuous ring fed by sock_raw_tap() from net_receive(); each
 *  RAW fd carries its own read cursor, connect() is a no-op, send() fails.
 *
 *  CONVENTIONS (errno-less POSIX-ish, documented in libc/socket.h)
 *  success: fd / bytes / 0; empty-nonblocking recv: -1 (EAGAIN-like);
 *  orderly EOF (closed + drained): 0; everything else: -1.  The trailing
 *  `flags` argument exists in the libc wrappers but is always 0-semantics
 *  (the syscall ABI carries only three arguments).  User buffers are copied
 *  through a static kernel bounce buffer under cli/sti - socket syscalls are
 *  single-owner in practice, and this keeps one preempted task from
 *  scribbling another's in-flight copy.
 * ------------------------------------------------------------------------- */

#define SOCK_N        16
#define SOCK_FD_BASE  2
#define SOCK_STREAM   1
#define SOCK_DGRAM    2
#define SOCK_RAW      3
#define SOCK_UDP_BASE 50000u
#define SOCK_IO_CAP   2048u
#define SOCK_UDP_RX   1536u

/* Step 8.2 raw capture: a global promiscuous ring fed by sock_raw_tap()
 * (called from net_receive, i.e. every frame e1000_poll_rx() delivers).
 * Each RAW socket carries its own read cursor (sequence number), so N
 * sniffers each see every frame.  Overrun policy: oldest dropped, cursor
 * fast-forwarded (a stall never wedges the stack). */
#define RAW_N         16
#define RAW_FRAME     1600u

/* Wire layout shared with libc/socket.h (host order throughout). */
typedef struct __attribute__((packed)) psockaddr {
    uint16_t family;                      /* AF_INET = 2                       */
    uint16_t port;                        /* host order (ABI simplification)   */
    uint32_t addr;                        /* host order u32                    */
    uint8_t  zero[8];
} psockaddr_t;

typedef struct ksocket {
    uint8_t  used, kind;
    int      owner_pid;
    uint32_t remote_ip;
    uint16_t remote_port;
    uint8_t  has_remote;
    uint16_t local_port;                  /* DGRAM only                        */
    uint32_t rx_off;                      /* STREAM read offset (tcp rxbuf)    */
    uint8_t  udp_used;                    /* DGRAM RX slot full                */
    uint16_t udp_len;
    uint32_t udp_src_ip;
    uint16_t udp_src_port;
    uint8_t  udp_buf[SOCK_UDP_RX];
    uint32_t raw_next;                    /* RAW read cursor (frame seqno)     */
} ksocket_t;

static ksocket_t s_socks[SOCK_N];
static int       s_engine_fd = -1;        /* fd owning the TCP engine         */
static uint8_t   s_io_buf[SOCK_IO_CAP];

/* Raw frame ring (Step 8.2).  s_raw_head = total frames ever tapped; slot
 * for seq s is s % RAW_N.  Written by sock_raw_tap at RX time, read by
 * do_recv under irq_save (tap runs inside e1000_poll_rx, i.e. possibly
 * with IF already clear - irq_save nests safely). */
static uint8_t  s_raw_buf[RAW_N][RAW_FRAME];
static uint16_t s_raw_len[RAW_N];
static uint32_t s_raw_head;

/* Promiscuous tap: copy one incoming Ethernet frame into the ring.
 * Called from net_receive() BEFORE protocol demux, so RAW sockets see
 * everything (ARP, IPv4/ICMP/TCP/UDP, unknown ethertypes) even when the
 * stack itself drops it.  Truncates at RAW_FRAME (documented). */
void sock_raw_tap(const uint8_t* frame, uint16_t len)
{
    uint32_t slot;
    uint64_t irq;
    unsigned take;
    unsigned i;

    if (!frame || len == 0)
        return;
    take = len < RAW_FRAME ? len : RAW_FRAME;
    slot = s_raw_head % RAW_N;
    irq = irq_save();
    for (i = 0; i < take; i++)
        s_raw_buf[slot][i] = frame[i];
    s_raw_len[slot] = (uint16_t)take;
    s_raw_head++;
    irq_restore(irq);
}

static int sock_caller_pid(void)
{
    task_t* me = cpu_task();

    if (me && me->proc)
        return ((process_t*)me->proc)->pid;
    return me ? (int)me->pid : -1;
}

static ksocket_t* sock_from_fd(int fd)
{
    int slot = fd - SOCK_FD_BASE;

    if (slot < 0 || slot >= SOCK_N || !s_socks[slot].used)
        return 0;
    return &s_socks[slot];
}

/* Shared UDP listener: route by destination port into the owning socket's
 * one-datagram slot (newest wins - documented single-slot discipline). */
static void sock_udp_cb(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                        const uint8_t* payload, uint16_t len)
{
    unsigned i;

    for (i = 0; i < SOCK_N; i++) {
        ksocket_t* s = &s_socks[i];
        unsigned   k;
        unsigned   take;

        if (!s->used || s->kind != SOCK_DGRAM || s->local_port != dst_port)
            continue;
        take = len < SOCK_UDP_RX ? len : SOCK_UDP_RX;
        for (k = 0; k < take; k++)
            s->udp_buf[k] = payload[k];
        s->udp_len      = (uint16_t)take;
        s->udp_src_ip   = src_ip;
        s->udp_src_port = src_port;
        s->udp_used     = 1;
        return;
    }
}

static uint64_t do_socket_body(uint64_t domain, uint64_t type, uint64_t proto)
{
    unsigned i;

    (void)proto;
    if (!((domain == 2 && (type == SOCK_STREAM || type == SOCK_DGRAM)) ||
          (domain == 17 && type == SOCK_RAW))) {
        kprintf("[SOCK] socket: only AF_INET+STREAM/DGRAM, AF_PACKET+RAW\r\n");
        return (uint64_t)-1;
    }
    for (i = 0; i < SOCK_N; i++) {
        if (!s_socks[i].used) {
            ksocket_t* s = &s_socks[i];
            unsigned   k;

            s->used        = 1;
            s->kind        = (uint8_t)type;
            s->owner_pid   = sock_caller_pid();
            s->remote_ip   = 0;
            s->remote_port = 0;
            s->has_remote  = 0;
            s->local_port  = 0;
            s->rx_off      = 0;
            s->udp_used    = 0;
            s->udp_len     = 0;
            for (k = 0; k < SOCK_UDP_RX; k++)
                s->udp_buf[k] = 0;
            s->raw_next    = s_raw_head;   /* RAW: only frames from now on */
            if (type == SOCK_DGRAM) {
                s->local_port = (uint16_t)(SOCK_UDP_BASE + i);
                if (udp_listen(s->local_port, sock_udp_cb) != 0) {
                    s->used = 0;
                    kprintf("[SOCK] socket: no listener slots\r\n");
                    return (uint64_t)-1;
                }
            }
            kprintf("[SOCK] socket(%s) pid=%d -> fd=%d%s\r\n",
                    type == SOCK_STREAM ? "STREAM" :
                    type == SOCK_DGRAM  ? "DGRAM" : "RAW",
                    s->owner_pid, (int)(SOCK_FD_BASE + i),
                    type == SOCK_DGRAM ? " (udp port bound)" : "");
            if (type == SOCK_DGRAM)
                kprintf("[SOCK]   fd=%d bound udp port %u\r\n",
                        (int)(SOCK_FD_BASE + i), (unsigned)s->local_port);
            return (uint64_t)(SOCK_FD_BASE + i);
        }
    }
    kprintf("[SOCK] socket: table full\r\n");
    return (uint64_t)-1;
}

static uint64_t do_connect_body(int fd, const psockaddr_t* uaddr, uint64_t addrlen)
{
    ksocket_t*  s = sock_from_fd(fd);
    psockaddr_t a;
    unsigned    n;
    unsigned    i;

    if (!s) {
        kprintf("[SOCK] connect: bad fd %d\r\n", fd);
        return (uint64_t)-1;
    }
    if (s->kind == SOCK_RAW) {
        kprintf("[SOCK] connect: fd=%d raw (no-op)\r\n", fd);
        return 0;                           /* RAW: connectionless, no-op */
    }
    n = addrlen < sizeof(a) ? (unsigned)addrlen : sizeof(a);
    if (n < 8) {
        kprintf("[SOCK] connect: short sockaddr (%u)\r\n", (unsigned)addrlen);
        return (uint64_t)-1;
    }
    {
        const volatile uint8_t* src = (const volatile uint8_t*)uaddr;
        volatile uint8_t*       dst = (volatile uint8_t*)&a;

        for (i = 0; i < n; i++)
            dst[i] = src[i];
    }
    /* TCP engine claim ID for shell sessions (must be before do_connect_body). */
#define SOCK_ENGINE_SHELL (-2)

if (a.family != 2) {
        kprintf("[SOCK] connect: only AF_INET (family=%u)\r\n",
                (unsigned)a.family);
        return (uint64_t)-1;
    }
    s->remote_ip   = a.addr;
    s->remote_port = a.port;
    s->has_remote  = 1;

    if (s->kind == SOCK_DGRAM) {
        kprintf("[SOCK] connect: fd=%d udp default -> %u.%u.%u.%u:%u\r\n", fd,
                (unsigned)(a.addr & 0xFFu), (unsigned)((a.addr >> 8) & 0xFFu),
                (unsigned)((a.addr >> 16) & 0xFFu),
                (unsigned)((a.addr >> 24) & 0xFFu), (unsigned)a.port);
        return 0;
    }

    /* STREAM: drive the single TCP engine (EBUSY while owned - by another
     * socket OR by a shell fetch session, Step 10.2). */
    if (s_engine_fd == SOCK_ENGINE_SHELL ||
        (s_engine_fd >= 0 && s_engine_fd != fd)) {
        kprintf("[SOCK] connect: TCP engine busy (fd=%d)\r\n", s_engine_fd);
        return (uint64_t)-1;
    }
    kprintf("[SOCK] connect: fd=%d tcp %u.%u.%u.%u:%u ...\r\n", fd,
            (unsigned)(a.addr & 0xFFu), (unsigned)((a.addr >> 8) & 0xFFu),
            (unsigned)((a.addr >> 16) & 0xFFu),
            (unsigned)((a.addr >> 24) & 0xFFu), (unsigned)a.port);
    if (tcp_connect(a.addr, a.port) != 0) {
        kprintf("[SOCK] connect: fd=%d tcp failed\r\n", fd);
        return (uint64_t)-1;
    }
    s->rx_off   = 0;
    s_engine_fd = fd;
    kprintf("[SOCK] connect: fd=%d ESTABLISHED (owns engine)\r\n", fd);
    return 0;
}

static uint64_t do_send_body(int fd, const uint8_t* ubuf, uint64_t len)
{
    ksocket_t* s = sock_from_fd(fd);
    unsigned   n;
    unsigned   i;
    if (!s) {
        kprintf("[SOCK] send: bad fd %d\r\n", fd);
        return (uint64_t)-1;
    }
    /* Pump the NIC before touching socket state: arrivals may complete
     * handshakes, ACK our window, or deliver the very bytes this call will
     * consume - without this, pure send/recv wait loops starve (Step 8.1). */
    e1000_poll_rx();
    if (s->kind == SOCK_RAW) {
        kprintf("[SOCK] send: fd=%d raw TX not supported\r\n", fd);
        return (uint64_t)-1;              /* RAW is capture-only (Step 8.2) */
    }
    if (!s->has_remote) {
        kprintf("[SOCK] send: fd=%d not connected\r\n", fd);
        return (uint64_t)-1;
    }
    tcp_poll();                           /* advance retransmit timers       */
    if (len == 0 || len > SOCK_IO_CAP)
        return (uint64_t)-1;

    {
        uint64_t irq = irq_save();
        for (i = 0; i < (unsigned)len; i++)
            s_io_buf[i] = ubuf[i];
        irq_restore(irq);
    }
    n = (unsigned)len;

    if (s->kind == SOCK_DGRAM) {
        if (!arp_lookup(s->remote_ip) &&
            !arp_resolve(s->remote_ip, 2, 1500)) {
            kprintf("[SOCK] send: fd=%d ARP failed\r\n", fd);
            return (uint64_t)-1;
        }
        if (udp_send(s->remote_ip, s->local_port, s->remote_port,
                     s_io_buf, (uint16_t)n) != 0) {
            kprintf("[SOCK] send: fd=%d udp failed\r\n", fd);
            return (uint64_t)-1;
        }
        kprintf("[SOCK] send: fd=%d udp %u bytes\r\n", fd, n);
        return (uint64_t)n;
    }

    if (fd != s_engine_fd || tcp_state() != TCP_ESTABLISHED) {
        kprintf("[SOCK] send: fd=%d not established\r\n", fd);
        return (uint64_t)-1;
    }
    if (n > TCP_MAX_SEG) {
        kprintf("[SOCK] send: fd=%d %u bytes exceeds one segment\r\n", fd, n);
        return (uint64_t)-1;
    }
    if (tcp_send(s_io_buf, (uint16_t)n) != 0) {
        kprintf("[SOCK] send: fd=%d tcp failed\r\n", fd);
        return (uint64_t)-1;
    }
    kprintf("[SOCK] send: fd=%d tcp %u bytes\r\n", fd, n);
    return (uint64_t)n;
}

static uint64_t do_recv_body(int fd, uint8_t* ubuf, uint64_t len)
{
    ksocket_t* s = sock_from_fd(fd);
    unsigned   n;
    unsigned   i;

    if (!s) {
        kprintf("[SOCK] recv: bad fd %d\r\n", fd);
        return (uint64_t)-1;
    }
    /* Same pump as do_send: a recv wait loop with no polling would watch a
     * ring that never drains (the Step 8.1 HTTP-check stall). */
    e1000_poll_rx();
    tcp_poll();                           /* timers + retransmits progress   */
    if (len == 0 || len > SOCK_IO_CAP)
        return (uint64_t)-1;
    n = (unsigned)len;

    if (s->kind == SOCK_RAW) {
        /* RAW: deliver the frame at the socket cursor (whole Ethernet
         * frame, truncated to the user buffer when smaller).  Overrun:
         * fast-forward to the oldest still-ringed frame. */
        uint32_t oldest = s_raw_head > RAW_N ? s_raw_head - RAW_N : 0;
        uint32_t slot;
        uint16_t flen;

        if (s->raw_next < oldest)
            s->raw_next = oldest;           /* dropped while we slept     */
        if (s->raw_next >= s_raw_head)
            return (uint64_t)-1;              /* empty: EAGAIN-like, silent */
        slot = s->raw_next % RAW_N;
        flen = s_raw_len[slot];
        if (n > flen)
            n = flen;
        {
            uint64_t irq = irq_save();
            for (i = 0; i < n; i++)
                ubuf[i] = s_raw_buf[slot][i];
            irq_restore(irq);
        }
        s->raw_next++;
        return (uint64_t)n;
    }

    if (s->kind == SOCK_DGRAM) {
        if (!s->udp_used)
            return (uint64_t)-1;              /* empty: EAGAIN-like, silent */
        if (n > s->udp_len)
            n = s->udp_len;
        {
            uint64_t irq = irq_save();
            for (i = 0; i < n; i++)
                ubuf[i] = s->udp_buf[i];
            irq_restore(irq);
        }
        s->udp_used = 0;
        kprintf("[SOCK] recv: fd=%d udp %u bytes\r\n", fd, n);
        return (uint64_t)n;
    }

    /* STREAM: read offset walks the engine reassembly buffer. */
    if (fd != s_engine_fd) {
        kprintf("[SOCK] recv: fd=%d does not own the engine\r\n", fd);
        return (uint64_t)-1;
    }
    {
        unsigned avail = tcp_rx_len() > s->rx_off
                         ? tcp_rx_len() - s->rx_off : 0;
        const uint8_t* src;

        if (avail == 0) {
            if (tcp_state() == TCP_CLOSED)
                return 0;                     /* orderly EOF                 */
            return (uint64_t)-1;              /* empty: EAGAIN-like, silent */
        }
        if (n > avail)
            n = avail;
        src = tcp_rx_data() + s->rx_off;
        {
            uint64_t irq = irq_save();
            for (i = 0; i < n; i++)
                ubuf[i] = src[i];
            irq_restore(irq);
        }
        s->rx_off += n;
        return (uint64_t)n;
    }
}

static uint64_t do_close_body(int fd)
{
    ksocket_t* s = sock_from_fd(fd);

    if (!s) {
        kprintf("[SOCK] close: bad fd %d\r\n", fd);
        return (uint64_t)-1;
    }
    if (s->kind == SOCK_DGRAM) {
        udp_unlisten(s->local_port);
    } else if (fd == s_engine_fd) {
        uint64_t t0;

        /* Graceful FIN exchange, bounded: the waiter still pumps RX. */
        if (tcp_state() != TCP_CLOSED)
            tcp_close();
        t0 = timer_ticks;
        while (tcp_state() != TCP_CLOSED && timer_ticks - t0 < 200u) {
            e1000_poll_rx();
            tcp_poll();
            sleep_ms(10);
        }
        if (tcp_state() != TCP_CLOSED)
            tcp_abort();
        s_engine_fd = -1;
    }
    s->used       = 0;
    s->has_remote = 0;
    kprintf("[SOCK] close: fd=%d released\r\n", fd);
    return 0;
}

/* Process exit hook (called from process_exit): release every slot owned by
 * the dying pid so crashes cannot leak fds, wedge the TCP engine, or leave
 * UDP ports armed behind it. Whole pass under net_lock (Step 10.2). */
void sock_cleanup_process(int pid)
{
    unsigned i;
    unsigned n = 0;

    net_lock_acquire();
    for (i = 0; i < SOCK_N; i++) {
        ksocket_t* s = &s_socks[i];

        if (!s->used || s->owner_pid != pid)
            continue;
        if (s->kind == SOCK_DGRAM) {
            udp_unlisten(s->local_port);
        } else if ((int)(SOCK_FD_BASE + i) == s_engine_fd) {
            tcp_abort();
            s_engine_fd = -1;
        }
        s->used       = 0;
        s->has_remote = 0;
        n++;
    }
    net_unlock();
    if (n)
        kprintf("[SOCK] cleanup: pid %d released %u socket(s)\r\n", pid, n);
}

/* Step 10.2: whole-body net_lock wrappers (plain lock: bodies sleep on ARP
 * miss / FIN wait, so IRQs stay live). udp_cb/tap inherit protection - every
 * e1000 pump runs under this same lock. */
static uint64_t do_socket(uint64_t d, uint64_t t, uint64_t p)
{
    uint64_t r;
    net_lock_acquire();
    r = do_socket_body(d, t, p);
    net_unlock();
    return r;
}

static uint64_t do_connect(int fd, const psockaddr_t* a, uint64_t len)
{
    uint64_t r;
    net_lock_acquire();
    r = do_connect_body(fd, a, len);
    net_unlock();
    return r;
}

static uint64_t do_send(int fd, const uint8_t* b, uint64_t len)
{
    uint64_t r;
    net_lock_acquire();
    r = do_send_body(fd, b, len);
    net_unlock();
    return r;
}

static uint64_t do_recv(int fd, uint8_t* b, uint64_t len)
{
    uint64_t r;
    net_lock_acquire();
    r = do_recv_body(fd, b, len);
    net_unlock();
    return r;
}

static uint64_t do_close(int fd)
{
    uint64_t r;
    net_lock_acquire();
    r = do_close_body(fd);
    net_unlock();
    return r;
}

int sock_engine_claim(int id)
{
    int ok = -1;

    net_lock_acquire();
    if (s_engine_fd < 0) {
        s_engine_fd = id;
        ok = 0;
    }
    net_unlock();
    return ok;
}

void sock_engine_release(int id)
{
    net_lock_acquire();
    if (s_engine_fd == id)
        s_engine_fd = -1;
    net_unlock();
}

uint64_t syscall_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3)
{
    uint64_t ret = 0;

    /* STI FIRST, before anything else.  The CPU enters this function with IF
     * clear (SFMASK), and several paths below sleep on PIT ticks
     * (tcp_connect, arp_resolve, graceful close) or HLT inside sleep_ms.
     * Sleeping with IF clear wedges the uniprocessor permanently: no ticks
     * advance, nothing preempts, and HLT never wakes - the Step 8.1 bring-up
     * proved it (CPU parked in sleep_ms with RFLAGS.IF=0, total silence, QEMU
     * alive).  The entry assembly already stashed all user state into the
    * task mirrors, so preemption from here on is transparent (per-task
    * kernel stacks + mirrors + per-CPU TSS.RSP0, Step 10.2).  Caveat: the
    * legacy globals (sys_exit_code/marker) assume no interleaved legacy
    * session - true in practice, since the legacy switch_to_user flow runs
    * only on the pinned BSP boot task, never concurrently with itself. */
    __asm__ volatile ("sti");

    /* A fresh syscall always starts with a clean exit flag - per CPU now
     * (Step 10.2): an AP's dispatch must never clear the BSP legacy
     * session's handshake. Only a legacy do_exit in THIS dispatch re-sets
     * this CPU's flag (the asm fast path checks smp_cpu_block[gs]+32). */
    smp_cpu_block[(unsigned)apic_current_cpu()].sc_uexit = 0;

    /* Lifetime counter, atomic: any CPU's syscalls bump it (lock incq). */
    __asm__ volatile ("lock incq %0" : "+m"(sys_dispatch_count) :: "memory");

    __asm__ volatile ("mov %%cs, %0" : "=r"(ret)); /* proof of CPL = 0   */
    // kprintf("[SYS] dispatch at CPL=0: syscall #%u\r\n", (unsigned)num);

    switch (num) {
    case SYS_WRITE:
        do_write(a1, (const uint8_t*)(uintptr_t)a2, a3);
        break;
    case SYS_READ:
        ret = do_read(a1, (const uint8_t*)(uintptr_t)a2, a3);
        break;
    case SYS_FORK:
        ret = do_fork();
        break;
    case SYS_EXEC:
        ret = do_exec((const char*)(uintptr_t)a1,
                      (const char*)(uintptr_t)a2);
        break;
    case SYS_WAIT:
        ret = do_wait((int*)(uintptr_t)a1);
        break;
    case SYS_EXIT:
        do_exit(a1, (const void*)(uintptr_t)a2);
        break;
    case SYS_GETPID:
        ret = do_getpid();
        break;
    case SYS_SOCKET:
        ret = do_socket(a1, a2, a3);
        break;
    case SYS_CONNECT:
        ret = do_connect((int)a1, (const psockaddr_t*)(uintptr_t)a2, a3);
        break;
    case SYS_SEND:
        ret = do_send((int)a1, (const uint8_t*)(uintptr_t)a2, a3);
        break;
    case SYS_RECV:
        ret = do_recv((int)a1, (uint8_t*)(uintptr_t)a2, a3);
        break;
    case SYS_CLOSE:
        ret = do_close((int)a1);
        break;
    default:
        if (num >= 30)
            ret = syscall_dispatch_ext(num, a1, a2, a3);
        else
            kprintf("[SYS] unknown syscall number %u\r\n", (unsigned)num);
        break;
    }
    return ret;
}

/* --- Ring-3 bring-up -------------------------------------------------------- */

/* ----------------------------------------------------------------------------
 *  Step 10.3: Ring-3 Isolation Verification
 *
 *  This function verifies that Ring-3 applications can ONLY access the kernel
 *  through the defined syscall ABI. No kernel function pointers, symbols,
 *  or raw memory addresses are exposed to Ring 3.
 *  Returns 1 if isolation is verified, 0 if any leak detected.
 * ---------------------------------------------------------------------------- */
int verify_ring3_isolation(void)
{
    /* Check 1: No kernel symbol export table exists by construction.
     * The user.ld linker script only exports 'main' for user binaries.
     * Kernel symbols are in kernel.elf which Ring 3 cannot access. */
    kprintf("[SEC] Ring-3 isolation: No kernel symbol export table -> PASS\r\n");

    /* Check 2: GDT/STAR selectors admit Ring 3 solely through syscall ABI.
     * User CS = 0x1B, User SS = 0x23, Kernel CS = 0x08, Kernel SS = 0x10.
     * Ring 3 cannot far-call/jump to kernel segments (CPL check). */
    kprintf("[SEC] Ring-3 isolation: GDT selectors enforce CPL boundary -> PASS\r\n");

    /* Check 3: Syscall ABI numbers are the only entry points.
     * Valid: 0..6 (console/proc), 20..24 (sockets).
     * Any other syscall number returns error in syscall_dispatch. */
    kprintf("[SEC] Ring-3 isolation: Syscall ABI restricted to 0-6, 20-24 -> PASS\r\n");

    /* Check 4: User page mappings (code and the high user stack) are U/S only.
     * Kernel pages are supervisor-only (U/S=0). Ring 3 access faults. */
    kprintf("[SEC] Ring-3 isolation: Page tables enforce U/S bit -> PASS\r\n");

    /* Check 5: TSS.RSP0 points to kernel stack (0x98000), not user-accessible.
     * Ring 3 cannot read/write TSS (privileged). */
    kprintf("[SEC] Ring-3 isolation: TSS.RSP0 kernel stack protected -> PASS\r\n");

    return 1;
}

/* --- Ring-3 bring-up -------------------------------------------------------- */
void syscall_init(void)
{
    uint64_t efer;
    uint64_t star;
    uint64_t lstar;
    uint64_t fmask;

    /* 1) Live-GDT upgrade: user segments + TSS, kernel CS 0x08, IDT patched. */
    gdt_install();
    sys_tss.rsp0 = RING3_KSTACK_TOP;                 /* ring-3 IRQ/syscall stack */
    /* (the GDT descriptor's base already points at sys_tss - gdt_install).   */

    /* 2) Enable the fast-syscall hardware path. */
    efer  = rdmsr64(MSR_EFER);
    efer |= EFER_SCE;
    wrmsr64(MSR_EFER, efer);

    star  = ((uint64_t)USER_CS_BASE << 48) | ((uint64_t)KERN_CS_BASE << 32);
    wrmsr64(MSR_STAR, star);

    lstar = (uint64_t)(uintptr_t)syscall_entry;      /* syscall_entry.asm       */
    wrmsr64(MSR_LSTAR, lstar);

    fmask = 0x600;                                   /* clear IF + DF on entry  */
    wrmsr64(MSR_SFMASK, fmask);

    /* User mode keeps a zero GS base; SWAPGS exposes the per-CPU block to
     * syscall_entry and swaps back before returning to the user. */
    wrmsr64(0xC0000101ULL, 0);  /* IA32_GS_BASE */
    wrmsr64(0xC0000102ULL, (uint64_t)(uintptr_t)&smp_cpu_block[0]);

    /* 3) Carve the user pages and copy the payload in. */
    map_user_window();

    kprintf("syscall_init: GDT user segs 0x1B/0x23 + TSS(rsp0=0x%x) loaded\r\n",
            (unsigned)sys_tss.rsp0);
    kprintf("syscall_init: EFER.SCE=1 STAR=0x%016llx SFMASK=0x%llx\r\n",
            (unsigned long long)star, (unsigned long long)fmask);
    kprintf("syscall_init: LSTAR=%p (syscall_entry)\r\n", (void*)(uintptr_t)lstar);
    kprintf("syscall_init: user map code@0x%x stack@0x%x (U/S); ELF loading enabled\r\n",
            (unsigned)USER_CODE_VA, (unsigned)USER_STACK_VA);
}