#ifndef SCHED_H
#define SCHED_H

#include "task.h"
#include "apic.h"
#include "spinlock.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Round-Robin scheduler (Step 2.4, SMP in Step 10.2)
 *
 *  Cooperative RR: the running task calls schedule() (a "yield") whenever it
 *  is ready to give up the CPU. schedule() walks the circular task queue from
 *  the CURRENT task's ->next link and switches to the first READY task found.
 *  Preemption is one step away: an IRQ0 handler that runs this same schedule()
 *  would make it time-sliced (see docs/step_2_4).
 *
 *  STEP 10.2 SMP MODEL (giant-lock + per-CPU current):
 *  One global RR queue guarded by sched_lock; each CPU tracks its own running
 *  task in smp_cur[cpu]. schedule() picks the next READY task whose affinity
 *  allows this CPU, marks it RUNNING *under the lock* (so two CPUs can never
 *  enter the same task), releases, then switches. The lock is never held
 *  across a switch - a CPU inside a timeslice never blocks its siblings.
 *  Tasks also stamp last_cpu at pick time (multi-core telemetry).
 * ------------------------------------------------------------------------- */

/* Giant scheduler lock (defined in sched.c). */
extern spinlock_t sched_lock;
extern volatile int sched_ready;

/* This CPU's running task (NULL before sched_init). Replaces the old UP
 * `current_task` global everywhere, including asm-adjacent C paths. */
static inline task_t* cpu_task(void)
{
    if (!sched_ready)
        return 0;
    return smp_cur[apic_current_cpu()];
}

/* Prime the scheduler: current_task becomes the anchor "boot" task (pid 0,
 * running on the bootstrap stack at 0x90000, NOT on a kmalloc'd stack). */
void sched_init(void);

/* Register a live secondary CPU's pinned idle task as its runqueue anchor. */
void sched_add_cpu(unsigned cpu, task_t* anchor);

/* Insert a created task at the tail of the round-robin queue (READY). Called
 * automatically by task_create(), kept public for exotic queues. */
void sched_enqueue(task_t* t);

/* Yield the CPU: mark current READY, pick the next READY task round-robin,
 * switch to it. Blocks? None of the tasks block yet, so this never returns
 * pending - instead it resumes the caller's own context when its turn comes
 * back around. */
void schedule(void);

/* Detach t from the round-robin queue (used by process_wait to reap a ZOMBIE
 * child). t must NOT be the current task. The anchor boot task is never
 * removed. */
void sched_remove(task_t* t);

/* Retire a dead CPU's ring: re-home survivors, drop the anchor (AP cleanup).
 * Never called for cpu 0. */
void sched_retire_cpu(unsigned cpu);

/* PID / queue statistics for diagnostics. */
uint32_t sched_task_count(void);

/* Per-CPU queue depth accessor (telemetry). */
uint32_t sched_cpu_qcount(unsigned cpu);

#endif /* SCHED_H */
