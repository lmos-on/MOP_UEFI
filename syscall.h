#ifndef MOP_SYSCALL_H
#define MOP_SYSCALL_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Syscall + Ring-3 infrastructure (Step 4.2)
 *
 *  x86-64 SYSTEM CALL CONVENTIONS (what the CPU does on SYSCALL / SYSRET)
 *
 *  The user program requests a kernel service with the `syscall` instruction.
 *  The hardware does the rest:
 *
 *    ENTRY (SYSCALL, long mode):
 *      RCX  <- RIP of the *next* user instruction (the return point)
 *      R11  <- RFLAGS                        (the flags to restore)
 *      CS   <- STAR[47:32] & ~3   = kernel code  -> CPL 0
 *      SS   <- STAR[47:32] + 8    = kernel data
 *      RIP  <- LSTAR              = syscall_entry (this module's asm)
 *      RFLAGS.IF <- 0              (via SFMASK)
 *      RAX  <- the syscall NUMBER (chosen by the caller)
 *
 *    ARGUMENTS are passed exactly like the System V function ABI:
 *      RDI = arg0      RSI = arg1      RDX = arg2      R10 = arg3
 *      R8  = arg4      R9  = arg5
 *
 *    RETURN (SYSRET, long mode):
 *      RFLAGS <- R11              (the user's flags come back, IF included)
 *      RIP    <- RCX              (one instruction past the `syscall`)
 *      CS     <- STAR[63:48] | 3  = user code  -> CPL 3
 *      SS     <- STAR[63:48] + 8  = user data
 *
 *  Only RCX and R11 are clobbered by the instruction; all registers that the
 *  System V convention calls "caller-saved" are preserved modulo the return
 *  value in RAX.  The kernel keeps user RSP in a scratch slot (the CPU does
 *  NOT save it), preserves every GPR across the handler, and hands the result
 *  back in RAX.
 * ------------------------------------------------------------------------- */

/* System call numbers (Step 4.2 + 5.2 process mgmt + 5.3 libc services).
 * SYS_READ sits in the historical slot 1 left empty by the original table. */
#define SYS_WRITE   0     /* sys_write(fd, buf, len)   -> prints to the console */
#define SYS_READ    1     /* sys_read(fd, buf, len)    -> 0 = EOF (stdin quiet) */
#define SYS_FORK    2     /* sys_fork()                -> child pid / 0 / -1    */
#define SYS_EXEC    3     /* sys_exec(path, argv, env)-> new image (no return)  */
#define SYS_EXIT    4     /* sys_exit(code, marker)    -> terminate (process)   */
#define SYS_WAIT    5     /* sys_wait(&status)         -> reaped child pid      */
#define SYS_GETPID  6     /* sys_getpid()              -> this task's process id */

/* Step 8.1 Ring-3 sockets (POSIX-ish, errno-less: 0/bytes on success, -1).
 * Step 8.2 adds AF_PACKET(17)/SOCK_RAW(3): capture-only promiscuous tap
 * (connect = no-op 0, send = -1, recv = oldest unread Ethernet frame). */
#define SYS_SOCKET  20    /* socket(domain, type, proto) -> fd >= 2            */
#define SYS_CONNECT 21    /* connect(fd, sockaddr*, len) -> 0 / -1             */
#define SYS_SEND    22    /* send(fd, buf, len, flags)   -> bytes / -1         */
#define SYS_RECV    23    /* recv(fd, buf, len, flags)   -> bytes / 0 EOF / -1 */
#define SYS_CLOSE   24    /* close(fd)                   -> 0 / -1              */

/* Step 13.0 GUI-agnostic HAL/DRI (Ring-0 infrastructure only) */
#define SYS_MAP_FRAMEBUFFER  33   /* sys_map_framebuffer(fb_info*) -> user VA or -1 */
#define SYS_GET_EVENT        34   /* sys_get_event(event_t*) -> 0 or -1 (empty)     */
#define SYS_SET_GUI_MODE     35   /* sys_set_gui_mode(0|1) -> 0                     */
#define SYS_PRESENT_FRAMEBUFFER 36 /* sys_present_framebuffer(rgba, size) -> 0/-1  */

/* Ring-3 file access (10/12): dm.elf reads /hello.ko.signed from the initrd
 * and delivers it to SYS_LOAD_MODULE.  Mirrored verbatim in
 * kernel/events/syscall_ext.h (identical token sequences - a translation
 * unit that includes both headers sees no macro redefinition). */
#define SYS_OPEN_FILE    38   /* long sys_open_file(const char* path) -> fd / -1 */
#define SYS_READ_FILE    39   /* long sys_read_file(int fd, void* buf, uint64_t len) -> bytes / 0 EOF / -1 */
#define SYS_CLOSE_FILE   40   /* long sys_close_file(int fd) -> 0 / -1 */

/* Model-Specific Registers driving the fast syscall path. */
#define MSR_EFER    0xC0000080ULL   /* Extended Feature Enable Register         */
#define MSR_STAR    0xC0000081ULL   /* SYSCALL/SYSRET segment bases             */
#define MSR_LSTAR   0xC0000082ULL   /* SYSCALL entry RIP                        */
#define MSR_SFMASK  0xC0000084ULL   /* RFLAGS bits cleared on SYSCALL entry     */
#define EFER_SCE    0x1ULL          /* bit 0 : System Call Extensions (enables  */
                                    /*   `syscall`/`sysret` in long mode)      */

/* User-mode compatibility code + stack pages at 0x400000 are marked U/S = 1.
 * Executables are loaded from VFS into their ELF PT_LOAD mappings. */
#define USER_CODE_VA   0x400000ULL
#define USER_STACK_VA  0x401000ULL
#define USER_STACK_TOP (USER_STACK_VA + 0x1000ULL)   /* 0x402000               */

/* Results left by the user task when it existed, read by kernel_main after
 * switch_to_user() returns. Legacy-session only (boot task is pinned to
 * cpu 0), so these stay global. */
extern uint64_t sys_exit_code;
extern uint32_t sys_exit_marker;
extern uint32_t sys_dispatch_count; /* lifetime syscall_dispatch() invocations */
/* Set to 1 by the exception handler when a CPL=3 fault was recovered
 * (ring-3 crash); the shell's exec/gui paths read it to report crashes
 * accurately.  Lives in panic.c. */
extern volatile uint8_t g_ring3_fault;

/* Step 8.2 promiscuous tap: net_receive() hands every incoming Ethernet
 * frame here before protocol demux; RAW sockets read it back via recv(). */
void sock_raw_tap(const uint8_t* frame, uint16_t len);

/* Process exit hook (called from process_exit): release every slot owned by
 * the dying pid so crashes cannot leak fds, wedge the TCP engine, or leave
 * UDP ports armed behind a dead owner. */
void sock_cleanup_process(int pid);

/* Step 10.2: the legacy exit flag went per-CPU (smp_cpu_block[cpu].sc_uexit;
 * switch_to_user clears block[0], the fast path checks its own) so an AP
 * syscall can never clobber the BSP legacy session's exit handshake. The
 * old global is gone - a link error here means a stale reference. */

/* Initialize the ring-3 ABI: GDT(user segs + TSS), syscall MSRs, and the
 * compatibility user code/stack mappings. */
void syscall_init(void);

/* C dispatch for the assembly stub.  ABI: num=RAX, a1=RDI, a2=RSI, a3=RDX.
 * Returns the syscall result in RAX (SYS_FORK/SYS_WAIT -> pid, SYS_EXEC -> 0
 * or negative error, SYS_WRITE -> 0). */
uint64_t syscall_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3);

/* Ring-0 -> Ring-3 handoff (syscall_entry.asm).  Builds a user iretq frame and
 * jumps to user_rip with RSP = user_rsp.  Only "returns" when the ring-3 task
 * calls SYS_EXIT (the syscall path then jumps back to the caller directly). */
void switch_to_user(void* user_rip, void* user_rsp);

#endif /* MOP_SYSCALL_H */
