#ifndef TASK_H
#define TASK_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Kernel Threads (Step 2.4) : task control blocks
 *
 *  The scheduler turns each kernel thread into a task_t whose ONLY mutable
 *  CPU state is the saved stack pointer. The stack itself holds a CONTEXT
 *  FRAME produced by cpu_switch_context (see switch.asm). A thread that has
 *  never run yet gets a MANUFACTURED frame (task_create) so the same restore
 *  path starts it straight into its entry point.
 *
 *  task_t layout notes for switch.asm:
 *    - rsp is layout offset 0, so the assembly can use  [rdi]  /  [rsi]
 *      directly (rdi=old task, rsi=new task) with no offset math.
 *    - rsp points AT the saved context frame (top  = r15 slot, +56 = RIP).
 * ------------------------------------------------------------------------- */

#define TASK_STACK_SIZE   4096UL   /* one 4 KiB stack per kernel thread       */

/* Ring-0 stack the CPU switches to when a CPL-3 session (legacy boot session
 * or a USER PROCESS) is interrupted or issues `syscall`: TSS.RSP0.  For
 * processes it is replaced per-task at every context switch; this is the
 * value for the boot task (and initial TSS.RSP0 set by syscall_init). */
#define KERNEL_RING3_KSTACK_TOP  0x98000UL

typedef enum task_state {
    TASK_READY    = 0,   /* enqueued, waiting for a CPU                        */
    TASK_RUNNING  = 1,   /* currently executing (exactly one at any time)      */
    TASK_ZOMBIE   = 2,   /* exited but not yet reaped                          */
    TASK_SLEEPING = 3,   /* blocked (process_wait); woken by the child's exit  */
    TASK_BLOCKED  = 4    /* blocked on event/queue; woken by scheduler         */
} task_state_t;

typedef struct task task_t;

struct task
{
    uint64_t     rsp;         /* +0 : saved/current RSP (points at frame)    */
    uint8_t      state;       /* +8 : TASK_READY / RUNNING / ZOMBIE / SLEEP  */
    uint8_t      pad[7];
    uint32_t     pid;         /* +16: unique process/thread id               */
    uint64_t     ticks;       /* +24: number of times scheduled (stats)      */
    void*        stack_base;  /* +32: base of this thread's 4 KiB stack      */
    task_t*      next;        /* +40: next in the circular scheduler queue   */
    uint64_t     cr3;         /* +48: PML4 root this task runs under         */
    uint64_t     kstack_top;  /* +56: TSS.RSP0 value used while this runs     */
    uint64_t     u_rsp;       /* +64: mirror of the user RSP (syscall entry) */
    uint64_t     u_rip;       /* +72: mirror of the user return RIP          */
    uint64_t     u_flags;     /* +80: mirror of the user RFLAGS              */
    uint8_t      has_user;    /* +88: nonzero once user state was mirrored   */
    uint8_t      pad2[7];
    void*        proc;        /* +96: owning process_t (NULL for kernel task)*/
    uint64_t     u_rbx;       /* +104: user callee-saved mirror (fork resume)*/
    uint64_t     u_rbp;       /* +112: user RBP kept live across `syscall`   */
    uint64_t     u_r12;       /* +120                                        */
    uint64_t     u_r13;       /* +128                                        */
    uint64_t     u_r14;       /* +136                                        */
    uint64_t     u_r15;       /* +144                                        */
    int          cpu_affinity;/* +152: -1 = any CPU, else pinned cpu index   */
    int          last_cpu;    /* +156: cpu that last ran this task (telemetry)*/
    volatile uint8_t parked;  /* +160: 1 = switched out (rsp saved), SMP reap */
    uint8_t      pad3[7];
};                              /* sizeof = 168 (heap-friendly)                */

/* u_* field offsets, mirrored in switch.asm / syscall_entry.asm (KEEP IN SYNC). */
#define TASK_OFF_CR3           48
#define TASK_OFF_KSTACK_TOP    56
#define TASK_OFF_U_RSP         64
#define TASK_OFF_U_RIP         72
#define TASK_OFF_U_FLAGS       80
#define TASK_OFF_HAS_USER      88
#define TASK_OFF_PROC          96
#define TASK_OFF_U_RBX         104
#define TASK_OFF_U_RBP         112
#define TASK_OFF_U_R12         120
#define TASK_OFF_U_R13         128
#define TASK_OFF_U_R14         136
#define TASK_OFF_U_R15         144
#define TASK_OFF_PARKED        160   /* switch.asm sets/clears (SMP reap) */

/* Create a new kernel thread. The 4 KiB stack is kmalloc'd; its top holds a
 * manufactured frame with RFLAGS = 0x202 (IF set) and RIP = entry, so the
 * very first switch into this task seams into `entry` as if it had just been
 * called. Returns the new task (state READY) or NULL on heap exhaustion. */
task_t* task_create(void (*entry)(void));

/* Step 10.2: same, but pinned to one CPU before it is first eligible (no
 * migrate-before-pin race: affinity is set prior to sched_enqueue). */
task_t* task_create_on(void (*entry)(void), int cpu);

/* Called from the entry point when a kernel thread returns (see switch.asm
 * docs). Marks this task ZOMBIE and hands the CPU to the scheduler. A zombie
 * is skipped by round-robin forever; kernel threads should simply never
 * return - this is the safety net if they do. */
void    task_exit(void) __attribute__((noreturn));

#endif /* TASK_H */