#ifndef MOP_PROCESS_H
#define MOP_PROCESS_H

#include <stdint.h>
#include "task.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - User Process Table (Step 5.2)
 *
 *  PROCESS MODEL
 *  A "process" is a task_t (it participates in the round-robin queue exactly
 *  like a kernel thread) PLUS a private address space and a PCB:
 *
 *      process_t   (this file)     pid / ppid / state / exit_code / cr3 ...
 *      task_t      (task.h)        schedules + carries the u_rip/u_rsp/u_flags
 *                                  mirrors the syscall path works against
 *
 *  The task's KERNEL stack (task->stack_base, a 4 KiB physical block) holds
 *  the manufactured switch frame + synthetic IRETQ frame that the first
 *  context switch unrolls into user mode (process_stack_seed).  The process's
 *  USER stack is a separately mapped page at PROC_STACK_VA.
 *
 *  MEMORY OWNERSHIP
 *  The PMM frames backing the process's app + stack pages are tracked in
 *  process_t.frames[] (captured by vmm_collect_user_frames) so they can be
 *  released by LIST on exit/exec - never by walking PTEs, which would double
 *  free after a fork poisoned an address space mid-teardown.  The page
 *  TABLE pages themselves are owned by the clone's PML4 and torn down by
 *  vmm_destroy_pml4() at reap; slots 1..511 (kernel memory) are shared with
 *  every other address space by construction.
 * ------------------------------------------------------------------------- */

/* 4096 ELF pages plus the cloned bootstrap user pages and user stack. */
#define PROC_MAX_FRAMES   4100

/* User stack placement for every process: a single 4 KiB page mapped at
 * PROC_STACK_VA; PROC_STACK_TOP is its exclusive top (initial user RSP points
 * just below it). It is near the top of the user PML4[0] range so larger ELF
 * segments cannot collide with the stack, while fork still deep-copies it. */
#define PROC_STACK_VA     0x0000007FFFE00000ULL
#define PROC_STACK_TOP    0x0000007FFFE01000ULL

/* Life cycle mirrors task_state_t but is owned by the process table. */
enum proc_state {
    PROC_RUNNABLE = 0,      /* executing or eligible                              */
    PROC_SLEEPING,          /* blocked in wait() until a child exits              */
    PROC_ZOMBIE,            /* exit()'d, awaiting reap by the parent              */
};

typedef struct process process_t;

struct process
{
    int          pid;            /* process id (also stamped on task->pid)      */
    int          ppid;           /* parent process id (0 = kernel spawn)        */
    int          state;          /* PROC_* state                                */
    int          exit_code;      /* SYS_EXIT argument  (PROC_ZOMBIE only)       */
    uint64_t     cr3;            /* this process's private PML4 root            */
    task_t*      task;           /* its scheduler task (opposite link)          */
    uint64_t     frames[PROC_MAX_FRAMES]; /* owned user frames (exit/exec free) */
    int          nframes;
    uint64_t     app_va_start;   /* page-aligned load range of the current ELF  */
    uint64_t     app_va_end;
    process_t*   next;           /* process-table list                          */
};

/* ---- process table life cycle --------------------------------------------- */
void        process_init(void);
void        process_reset_pids(void);       /* reseed pid allocator at 1      */
process_t*  process_create_app(const char* name, uint64_t* out_entry);
process_t*  process_create_app_on_cpu(const char* name, uint64_t* out_entry,
                                      int cpu);
int         process_fork(void);
void        process_exec_impl(const char* path, const char* arg);
void        process_exit(int code) __attribute__((noreturn));
int         process_waitpid(int* status);
process_t*  process_current(void);
void        process_free_frames(process_t* p);

/* ---- Step 8.1 spawn-args ABI -------------------------------------------------
 * A process image cannot take argv (the entry trampoline lands in main() with
 * no argument registers), so the shell passes small structured arguments
 * through a fixed user-VA block instead: the spawner copies the struct to
 * SCAN_ARG_VA inside the fresh address space, and Ring 3 reads it there.
 * Ring 3 mirrors this layout + VA + magic (see bin/scan.c); both sides must
 * match.  Only spawn variants that take an explicit args pointer plant the
 * block - plain create_app leaves the page zeroed (magic mismatch). */
#define SCAN_ARG_VA     (PROC_STACK_TOP - 256u)
#define SCAN_ARG_MAGIC  0x5343414Eu          /* "SCAN"                          */

typedef struct scan_args {
    uint32_t magic;                           /* SCAN_ARG_MAGIC when valid     */
    uint32_t ip;                              /* target IPv4, host order       */
    uint16_t start_port, end_port;            /* inclusive probe range         */
} scan_args_t;

process_t*  process_create_app_args(const char* name, uint64_t* out_entry,
                                    const scan_args_t* args);

/* Reap ANY zombie by pid (kernel-side waiter, e.g. the shell): frees frames,
 * destroys the PML4, detaches/frees task+PCB.  Returns pid, or -1 when no
 * such zombie exists. */
int         process_reap_pid(int pid, int* status);

/* Socket-table cleanup for a dying owner (implemented in syscall.c, called
 * from process_exit so crashed holders cannot leak slots or listeners). */
void        sock_cleanup_process(int pid);

/* Build task t's manufactured first-run context: the callee-saved frame whose
 * RIP is process_user_restart (see syscall_entry.asm), followed by a 5-slot
 * IRETQ frame that sends it to user mode at u_rip/u_rsp/flags. */
void        process_stack_seed(task_t* t, uint64_t u_rsp, uint64_t u_rip);

/* ---- Step 5.2 verification hooks (kernel.c waits on these) ----------------- */
extern volatile int process_test_done;
extern int          process_test_reaped_status;
extern process_t*   g_test_proc;

/* ---- Step 5.3 hooks: /bin/init runs to completion and the kernel waits ------ */
extern volatile int process_init_done;
extern process_t*   g_init_proc;

/* ---- Step 8.1 hooks: the shell-spawned scanner ------------------------------ */
extern volatile int process_scan_done;
extern process_t*   g_scan_proc;

#endif /* MOP_PROCESS_H */