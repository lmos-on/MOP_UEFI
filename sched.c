#include <stdint.h>
#include "task.h"
#include "sched.h"
#include "vmm.h"
#include "apic.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Round-Robin scheduler : implementation (Step 2.4, SMP 10.2)
 *
 *  PER-CPU RUNQUEUES (Step 10.2): each live CPU owns a circular task ring
 *  anchored at a pinned task (cpu 0: the boot task; APs: their idle task).
 *  schedule() on a CPU touches ONLY its own ring, so two CPUs can never
 *  enter the same kernel stack: a task becomes unpickable the instant it is
 *  marked RUNNING under sched_lock, and only the owning CPU's switch path
 *  parks/resumes it. Cross-CPU interactions are state-only (wakeups flip
 *  READY; steal moves a parked READY task between rings under the same
 *  lock; reap frees only ZOMBIEs nobody can resume).
 *
 *  LOAD BALANCING: new tasks join the least-loaded LIVE cpu's ring
 *  (sched_enqueue), and an otherwise-idling CPU steals one READY unpinned
 *  task from the most-loaded ring before parking in idle. Affinity pins
 *  (boot task -> 0, idle[i] -> i) are never stolen.
 *
 *  LOCKING: sched_lock (irq-safe spinlock) covers every pick/mark/link/
 *  count mutation. It is never held across cpu_switch_context: the RUNNING
 *  mark under the lock IS the atomic commit. Interrupts stay disabled between
 *  publishing smp_cur[cpu] and entering cpu_switch_context; otherwise a timer
 *  IRQ could schedule again while the old task is still on the CPU.
 * ------------------------------------------------------------------------- */

extern void cpu_switch_context(task_t* old_task, task_t* new_task,
                               uint64_t resume_flags);
/* Per-CPU TSS sync after every switch (apic.c owns the TSS tables). */
extern void smp_enter_task(task_t* t);

/* Anchor task: kernel_main itself, pid 0, running on the bootstrap stack. */
static task_t s_boot_task;

spinlock_t sched_lock;
volatile int sched_ready;           /* 1 once smp_cur[0] is valid           */

static task_t*  smp_anchor[APIC_MAX_CPUS];  /* ring head per cpu            */
static uint32_t smp_qcount[APIC_MAX_CPUS];  /* members per ring (lock)      */
static uint32_t s_count;        /* number of tasks in all queues            */

static int cpu_live(unsigned cpu)
{
    if (cpu >= (unsigned)APIC_MAX_CPUS)
        return 0;
    return (smp_live_mask & (1u << cpu)) != 0;
}

void sched_enqueue(task_t* t)
{
    uint64_t f;
    unsigned cpu, best = 0;
    uint32_t best_n = 0xFFFFFFFFu;
    unsigned i;

    if (!t)
        return;
    spinlock_acquire(&sched_lock, &f);
    if (t->cpu_affinity >= 0) {
        best = (unsigned)t->cpu_affinity;   /* pinned: home ring, no choice */
    } else {
        /* Least-loaded LIVE ring (BSP-only before APs: cpu 0 trivially). */
        for (i = 0; i < (unsigned)APIC_MAX_CPUS; i++) {
            if (!cpu_live(i) || !smp_anchor[i])
                continue;
            if (smp_qcount[i] < best_n) {
                best_n = smp_qcount[i];
                best   = i;
            }
        }
    }
    {
        task_t* last;

        if (!smp_anchor[best]) {
            /* Home ring does not exist yet (AP idle enqueued pre-live):
             * the task founds it as its own anchor. */
            smp_anchor[best] = t;
            t->next          = t;
            smp_qcount[best] = 1;
            s_count++;
            spinlock_release(&sched_lock, f);
            return;
        }
        last = smp_anchor[best];
        while (last->next != smp_anchor[best])
            last = last->next;
        t->next = smp_anchor[best];
        last->next = t;
        smp_qcount[best]++;
        s_count++;
    }
    spinlock_release(&sched_lock, f);
}

void sched_init(void)
{
    unsigned i;

    spinlock_init(&sched_lock);
    s_boot_task.rsp        = 0;         /* filled lazily by the first switch */
    s_boot_task.state      = TASK_RUNNING;
    s_boot_task.pid        = 0;
    s_boot_task.ticks      = 0;
    s_boot_task.stack_base = 0;         /* runs on the bootstrap stack       */
    s_boot_task.next       = &s_boot_task;
    s_boot_task.cr3        = VMM_PML4_BASE;          /* boot page tables      */
    s_boot_task.kstack_top = KERNEL_RING3_KSTACK_TOP;/* first ring-3 session   */
    s_boot_task.u_rsp      = 0;
    s_boot_task.u_rip      = 0;
    s_boot_task.u_flags    = 0;
    s_boot_task.has_user   = 0;
    s_boot_task.proc       = 0;
    s_boot_task.cpu_affinity = 0;       /* shell + legacy sessions stay BSP  */
    s_boot_task.last_cpu     = 0;

    for (i = 0; i < APIC_MAX_CPUS; i++) {
        smp_anchor[i]  = 0;
        smp_qcount[i]  = 0;
        smp_cur[i]     = 0;
    }
    smp_anchor[0]  = &s_boot_task;      /* cpu 0 ring anchored at boot     */
    smp_qcount[0]  = 1;
    smp_cur[0]     = &s_boot_task;

    s_count                = 1;
    sched_ready            = 1;
}

/* Register an AP's ring from its entry path; the anchor is its pinned idle
 * task, already RUNNING as smp_cur there. */
void sched_add_cpu(unsigned cpu, task_t* anchor)
{
    uint64_t f;

    if (cpu >= (unsigned)APIC_MAX_CPUS || !anchor)
        return;
    spinlock_acquire(&sched_lock, &f);
    if (!smp_anchor[cpu]) {
        smp_anchor[cpu] = anchor;
        smp_qcount[cpu] = 1;
        s_count++;
    }
    spinlock_release(&sched_lock, f);
}

/* Steal one READY unpinned task from the fullest live ring into this CPU's
 * ring. Caller holds sched_lock. Returns the stolen task or 0. */
static task_t* sched_steal(unsigned cpu)
{
    unsigned i, victim = 0;
    uint32_t most = 1;                  /* need strictly more than idle    */
    task_t*  it;
    task_t*  got = 0;

    for (i = 0; i < (unsigned)APIC_MAX_CPUS; i++) {
        if (i == cpu || !cpu_live(i) || !smp_anchor[i])
            continue;
        if (smp_qcount[i] > most) {
            most   = smp_qcount[i];
            victim = i;
        }
    }
    if (!most || most <= 1)
        return 0;
    /* First READY, unpinned, non-anchor member of the victim ring. */
    it = smp_anchor[victim];
    do {
        it = it->next;
        if (it != smp_anchor[victim] && it->state == TASK_READY && it->parked &&
            it->cpu_affinity < 0) {
            got = it;
            break;
        }
    } while (it != smp_anchor[victim]);
    if (!got)
        return 0;
    /* Unlink from victim ... */
    {
        task_t* p = smp_anchor[victim];

        while (p->next != got && p->next != smp_anchor[victim])
            p = p->next;
        if (p->next != got)
            return 0;                   /* raced out (shouldn't happen)    */
        p->next = got->next;
        smp_qcount[victim]--;
    }
    /* ... and append to our tail. */
    {
        task_t* last = smp_anchor[cpu];

        while (last->next != smp_anchor[cpu])
            last = last->next;
        got->next  = smp_anchor[cpu];
        last->next = got;
        smp_qcount[cpu]++;
    }
    return got;
}

void schedule(void)
{
    uint64_t f;
    unsigned cpu;
    task_t*  anchor;
    task_t*  cur;
    task_t*  next;

    if (!sched_ready)
        return;
    cpu = (unsigned)apic_current_cpu();
    if (cpu >= (unsigned)APIC_MAX_CPUS)
        return;

    spinlock_acquire(&sched_lock, &f);
    anchor = smp_anchor[cpu];
    cur    = smp_cur[cpu];
    if (!anchor || !cur) {
        spinlock_release(&sched_lock, f);
        return;
    }

    if (cur->state == TASK_RUNNING)
        cur->state = TASK_READY;

    /* Round-robin over OUR ring from cur->next. */
    next = cur->next;
    while (next != cur &&
           (next->state != TASK_READY || (next->cpu_affinity >= 0 &&
                                          next->cpu_affinity != (int)cpu)))
        next = next->next;

    /* Nothing but us (or we are blocked)? Try to steal real work before
     * settling for idling; a blocked cur with an empty ring just returns
     * (the waiter loops back into schedule). */
    if ((next == cur || next->state != TASK_READY ||
         (next->cpu_affinity >= 0 && next->cpu_affinity != (int)cpu))) {
        if (cur->state == TASK_READY || cur->state == TASK_RUNNING) {
            task_t* stolen = sched_steal(cpu);

            if (stolen)
                next = stolen;
        }
    }

    if (next == cur || next->state != TASK_READY ||
        (next->cpu_affinity >= 0 && next->cpu_affinity != (int)cpu)) {
        /* Stay put (RUNNING if we were). SLEEPING/ZOMBIE cur stays parked;
         * its waiter/waker drives the next event, not us. */
        if (cur->state == TASK_READY)
            cur->state = TASK_RUNNING;
        spinlock_release(&sched_lock, f);
        return;
    }

    next->state    = TASK_RUNNING;
    next->ticks++;
    next->last_cpu = (int)cpu;
    smp_cur[cpu]   = next;
    smp_enter_task(next);               /* this CPU's TSS.RSP0 <- new kstack */

    /* Keep IRQs off through the stack swap, but preserve the caller's IF in
     * the saved context. An IRQ-originated schedule must not nest another IRQ
     * before its interrupt stub has restored the interrupted frame. */
    spinlock_release(&sched_lock, f & ~0x200ULL);

    cpu_switch_context(cur, next, f & 0x200ULL); /* <-- may return much later */

    /* Resumed: we are smp_cur[cpu] again (whoever picked us set it). Mark
     * RUNNING under the lock; a ZOMBIE/SLEEPING resume (exit/wait paths
     * never resume - they schedule away) keeps its parked state. */
    spinlock_acquire(&sched_lock, &f);
    if (smp_cur[cpu]->state == TASK_READY)
        smp_cur[cpu]->state = TASK_RUNNING;
    spinlock_release(&sched_lock, f);
}

void sched_remove(task_t* t)
{
    uint64_t f;
    unsigned i;

    if (!t)
        return;

    spinlock_acquire(&sched_lock, &f);
    for (i = 0; i < (unsigned)APIC_MAX_CPUS; i++) {
        task_t* it;

        if (!smp_anchor[i] || t == smp_anchor[i])
            continue;                   /* never unlink a ring anchor      */
        it = smp_anchor[i];
        while (it->next != smp_anchor[i]) {
            if (it->next == t) {
                it->next = t->next;     /* unlink; never selected again    */
                if (smp_qcount[i])
                    smp_qcount[i]--;
                if (s_count)
                    s_count--;
                t->next = smp_anchor[i];
                spinlock_release(&sched_lock, f);
                return;
            }
            it = it->next;
        }
    }
    spinlock_release(&sched_lock, f);
}

uint32_t sched_task_count(void)
{
    return s_count;
}

uint32_t sched_cpu_qcount(unsigned cpu)
{
    if (cpu >= (unsigned)APIC_MAX_CPUS)
        return 0;
    return smp_qcount[cpu];
}

/* Retire a dead CPU's ring (Step 10.2 AP cleanup): re-home every surviving
 * member (affinity permitting, else cpu 0) and drop the anchor. Only used
 * for CPUs that will never schedule again. */
void sched_retire_cpu(unsigned cpu)
{
    uint64_t f;
    task_t*  anchor;
    task_t*  it;

    if (cpu >= (unsigned)APIC_MAX_CPUS || cpu == 0)
        return;
    spinlock_acquire(&sched_lock, &f);
    anchor = smp_anchor[cpu];
    if (!anchor) {
        spinlock_release(&sched_lock, f);
        return;
    }
    it = anchor->next;
    while (it != anchor) {
        task_t*  nx = it->next;
        task_t*  last;
        unsigned home = 0;

        if (it->cpu_affinity >= 0)
            home = (unsigned)it->cpu_affinity;
        if (home == cpu || home >= (unsigned)APIC_MAX_CPUS ||
            !smp_anchor[home])
            home = 0;
        last = smp_anchor[home];
        while (last->next != smp_anchor[home])
            last = last->next;
        it->next   = smp_anchor[home];
        last->next = it;
        smp_qcount[home]++;
        smp_qcount[cpu]--;
        it = nx;
    }
    /* The anchor itself is freed by the caller: drop the ring + one count. */
    if (s_count)
        s_count--;
    smp_anchor[cpu]  = 0;
    smp_qcount[cpu]  = 0;
    smp_cur[cpu]     = 0;
    spinlock_release(&sched_lock, f);
}
