#ifndef SCHED_PREEMPT_H
#define SCHED_PREEMPT_H

#include <stdint.h>
#include <stddef.h>
#include "task.h"
#include "kern_arch.h"
#include "apic.h"
#include "vmm.h"

/* ============================================================================
 *  Preemptive Scheduler with Multi-Level Feedback Queue (MLFQ)
 *
 *  The Local APIC timer fires at 1000 Hz on every CPU. On each tick the
 *  current task is preempted: its full state (GPRs + XSAVEOPT FPU/SSE) is
 *  saved, and the highest-priority READY task is selected from the MLFQ.
 *
 *  MLFQ levels: 0 = highest priority (interactive), 3 = lowest (CPU-bound).
 *  New tasks start at level 0. Exhausting quantum demotes; yielding promotes.
 * ========================================================================== */

#define SCHED_MLFQ_LEVELS   4
#define SCHED_QUANTUM_L0    1    /* 1 ms   - interactive (GUI, shell) */
#define SCHED_QUANTUM_L1    4    /* 4 ms   - normal user apps */
#define SCHED_QUANTUM_L2    16   /* 16 ms  - background tasks */
#define SCHED_QUANTUM_L3    64   /* 64 ms  - CPU-bound / low priority */

/* Full CPU state saved on preemption. Matches switch_task.asm frame layout. */
typedef struct cpu_state {
    uint64_t r15, r14, r13, r12;
    uint64_t rbp, rbx;
    uint64_t rflags;
    uint64_t rip;
    uint64_t rdi, rsi, rdx, rcx;
    uint64_t r8, r9, r10, r11;
    uint64_t rax;
    uint8_t  fpu_state[512] __attribute__((aligned(64)));
    uint8_t  fpu_valid;
    uint8_t  pad[7];
} cpu_state_t;

/* Extended TCB with resource quotas and scheduling metadata */
typedef struct sched_task {
    uint64_t     rsp;            /* +0 : saved RSP (cpu_state frame base) */
    uint8_t      state;          /* +8 */
    uint8_t      pad1[7];
    uint32_t     pid;            /* +16 */
    uint64_t     ticks;          /* +24 */
    void*        stack_base;     /* +32 */
    struct sched_task* next;     /* +40 : MLFQ linkage */
    uint64_t     cr3;            /* +48 : PML4 root */
    uint64_t     kstack_top;     /* +56 : TSS.RSP0 while running */

    uint64_t     u_rsp;          /* +64 */
    uint64_t     u_rip;          /* +72 */
    uint64_t     u_flags;        /* +80 */
    uint8_t      has_user;       /* +88 */
    uint8_t      pad2[7];
    void*        proc;           /* +96 */

    uint8_t      mlfq_level;     /* +104 */
    uint8_t      pad3[3];
    uint64_t     quantum_left;   /* +112 */
    uint64_t     cpu_time_ns;    /* +120 */
    uint64_t     last_run_tick;  /* +128 */
    int          cpu_affinity;   /* +136 */
    int          last_cpu;       /* +140 */
    volatile uint8_t parked;     /* +144 */
    uint8_t      pad5[7];

    cpu_state_t  ctx;            /* +152 : full register context */

    /* Resource quotas (Phase 3) */
    uint64_t     ram_pages_max;  /* +664 */
    uint64_t     ram_pages_used; /* +672 */
    uint64_t     cpu_quota_ns;   /* +680 */
    uint64_t     cpu_used_ns;    /* +688 */
} sched_task_t;

/* ---- Scheduler API ------------------------------------------------------ */

extern volatile uint64_t sched_ticks;
extern sched_task_t* g_sched_current[16];

void sched_preempt_init(void);
sched_task_t* task_create_preempt(void (*entry)(void));
sched_task_t* task_create_user(void (*entry)(void), uint64_t user_stack,
                               uint64_t user_entry, uint64_t cr3);
void sched_yield(void);
void lapic_timer_tick(void);
sched_task_t* sched_pick_next(void);
void schedule_preempt(void);
void task_set_quota(sched_task_t* t, uint64_t ram_pages, uint64_t cpu_quota_ns);

static inline sched_task_t* sched_current(void)
{
    return g_sched_current[apic_current_cpu()];
}

#endif /* SCHED_PREEMPT_H */