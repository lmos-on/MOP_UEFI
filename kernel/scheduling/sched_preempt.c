#include "sched_preempt.h"
#include "apic.h"
#include "pit.h"
#include "irq.h"
#include "pmm_enhanced.h"
#include "vmm_enhanced.h"
#include "resource.h"
#include "heap.h"
#include "kprintf.h"
#include "spinlock.h"
#include "kernel/events/syscall_ext.h"
/* Freestanding memset replacement (no string.h available). */
static void memset_void(void* dst, uint8_t val, uint64_t n)
{
    uint8_t* p = (uint8_t*)dst;
    while (n-- > 0)
        *p++ = val;
}

/* ============================================================================
 *  Preemptive Scheduler : LAPIC Timer + MLFQ
 *
 *  The Local APIC timer fires at 1000 Hz. The handler decrements the current
 *  task's quantum, saves full state, picks the next task from MLFQ, and
 *  context-switches via switch_task.asm.
 * ========================================================================== */

static sched_task_t*  g_mlfq_queues[SCHED_MLFQ_LEVELS];
static sched_task_t*  g_mlfq_tails[SCHED_MLFQ_LEVELS];
static uint64_t       g_mlfq_quantum[SCHED_MLFQ_LEVELS] = {
    SCHED_QUANTUM_L0,
    SCHED_QUANTUM_L1,
    SCHED_QUANTUM_L2,
    SCHED_QUANTUM_L3,
};

static spinlock_t     g_sched_lock;
sched_task_t*         g_sched_current[16] = { NULL };
volatile uint64_t     sched_ticks = 0;
static uint64_t       g_sched_quantum_ticks[16];
static sched_task_t*  g_idle_task[16];

extern void switch_task(sched_task_t* old_task, sched_task_t* new_task);

/* ---- MLFQ operations ----------------------------------------------------- */

static void mlfq_enqueue(sched_task_t* t, unsigned level)
{
    if (level >= SCHED_MLFQ_LEVELS)
        level = SCHED_MLFQ_LEVELS - 1;

    t->mlfq_level = level;
    t->quantum_left = g_mlfq_quantum[level];

    if (!g_mlfq_queues[level]) {
        g_mlfq_queues[level] = t;
        g_mlfq_tails[level] = t;
        t->next = t;
    } else {
        t->next = g_mlfq_queues[level];
        g_mlfq_tails[level]->next = t;
        g_mlfq_tails[level] = t;
    }
}

static sched_task_t* mlfq_dequeue(unsigned level)
{
    if (!g_mlfq_queues[level])
        return NULL;

    sched_task_t* head = g_mlfq_queues[level];
    sched_task_t* tail = g_mlfq_tails[level];

    if (head == tail) {
        g_mlfq_queues[level] = NULL;
        g_mlfq_tails[level] = NULL;
    } else {
        tail->next = head->next;
        g_mlfq_queues[level] = head->next;
    }
    head->next = NULL;
    return head;
}

static sched_task_t* mlfq_peek(unsigned level)
{
    return g_mlfq_queues[level];
}

static void mlfq_promote(sched_task_t* t)
{
    if (t->mlfq_level > 0)
        t->mlfq_level--;
}

static void mlfq_demote(sched_task_t* t)
{
    if (t->mlfq_level < SCHED_MLFQ_LEVELS - 1)
        t->mlfq_level++;
}

/* ---- Scheduler core ------------------------------------------------------ */

static sched_task_t* sched_pick_next_locked(unsigned cpu)
{
    for (unsigned level = 0; level < SCHED_MLFQ_LEVELS; level++) {
        sched_task_t* t = mlfq_peek(level);
        if (t)
            return t;
    }
    return g_idle_task[cpu];
}

void schedule_preempt(void)
{
    unsigned cpu = apic_current_cpu();
    uint64_t f;
    sched_task_t* cur = g_sched_current[cpu];
    sched_task_t* next;

    if (!cur) {
        next = sched_pick_next_locked(cpu);
        if (next) {
            g_sched_current[cpu] = next;
            mlfq_dequeue(next->mlfq_level);
            g_sched_quantum_ticks[cpu] = next->quantum_left;
            /* Switch to the new task's address space before entering Ring 3.
             * switch_task() does not touch CR3 (unlike cpu_switch_context()),
             * so we must load the task's PML4 here. */
            __asm__ volatile ("mov %0, %%cr3" :: "r"(next->cr3) : "memory");
            switch_task(NULL, next);
        }
        return;
    }

    spinlock_acquire(&g_sched_lock, &f);

    if (cur->state == TASK_RUNNING && g_sched_quantum_ticks[cpu] > 0) {
        cur->state = TASK_READY;
        cur->quantum_left = g_sched_quantum_ticks[cpu];
        mlfq_enqueue(cur, cur->mlfq_level);
    } else if (cur->state == TASK_RUNNING) {
        cur->state = TASK_READY;
        mlfq_demote(cur);
        cur->quantum_left = g_mlfq_quantum[cur->mlfq_level];
        mlfq_enqueue(cur, cur->mlfq_level);
    }

    next = sched_pick_next_locked(cpu);
    if (!next) {
        spinlock_release(&g_sched_lock, f);
        return;
    }

    mlfq_dequeue(next->mlfq_level);
    next->state = TASK_RUNNING;
    next->ticks++;
    g_sched_current[cpu] = next;
    g_sched_quantum_ticks[cpu] = next->quantum_left;

    spinlock_release(&g_sched_lock, f);

    /* Switch to the new task's address space before entering Ring 3. */
    __asm__ volatile ("mov %0, %%cr3" :: "r"(next->cr3) : "memory");
    switch_task(cur, next);
}

void sched_yield(void)
{
    unsigned cpu = apic_current_cpu();
    uint64_t f;
    sched_task_t* cur = g_sched_current[cpu];

    if (!cur)
        return;

    spinlock_acquire(&g_sched_lock, &f);
    cur->state = TASK_READY;
    mlfq_promote(cur);
    cur->quantum_left = g_mlfq_quantum[cur->mlfq_level];
    mlfq_enqueue(cur, cur->mlfq_level);

    sched_task_t* next = sched_pick_next_locked(cpu);
    if (next && next != cur) {
        mlfq_dequeue(next->mlfq_level);
        next->state = TASK_RUNNING;
        next->ticks++;
        g_sched_current[cpu] = next;
        g_sched_quantum_ticks[cpu] = next->quantum_left;
        spinlock_release(&g_sched_lock, f);
        switch_task(cur, next);
    } else {
        spinlock_release(&g_sched_lock, f);
    }
}

/* ---- LAPIC timer tick (called from apic.c's IRQ handler) ----------------- */

void lapic_timer_tick(void)
{
    unsigned cpu = apic_current_cpu();
    sched_ticks++;

    sched_task_t* cur = g_sched_current[cpu];
    if (cur && cur->state == TASK_RUNNING) {
        if (g_sched_quantum_ticks[cpu] > 0)
            g_sched_quantum_ticks[cpu]--;
    }

    schedule_preempt();
}

/* ---- Task creation ------------------------------------------------------- */

sched_task_t* task_create_preempt(void (*entry)(void))
{
    sched_task_t* t = (sched_task_t*)kmalloc(sizeof(sched_task_t));
    if (!t)
        return NULL;

    t->stack_base = kmalloc(16384);
    if (!t->stack_base) {
        kfree(t);
        return NULL;
    }

    static uint32_t next_pid = 1;
    static spinlock_t pid_lock;
    uint64_t f;
    spinlock_acquire(&pid_lock, &f);
    t->pid = next_pid++;
    spinlock_release(&pid_lock, f);

    t->state      = TASK_READY;
    t->ticks      = 0;
    t->next       = NULL;
    t->cr3        = BOOT_PML4_PA;
    t->kstack_top = (uint64_t)t->stack_base + 16384;
    t->u_rsp      = 0;
    t->u_rip      = 0;
    t->u_flags    = 0;
    t->has_user   = 0;
    t->proc       = NULL;
    t->mlfq_level = 0;
    t->quantum_left = g_mlfq_quantum[0];
    t->cpu_time_ns  = 0;
    t->last_run_tick = 0;
    t->cpu_affinity = -1;
    t->last_cpu     = -1;
    t->parked       = 0;

    memset_void(&t->ctx, 0, sizeof(cpu_state_t));
    t->ctx.fpu_valid = 0;

    t->ram_pages_max   = 0;
    t->ram_pages_used  = 0;
    t->cpu_quota_ns    = 0;
    t->cpu_used_ns     = 0;

    /* Seed initial context: first switch enters entry directly */
    uint64_t top = (uint64_t)t->stack_base + 16384;
    uint64_t rsp = top - sizeof(cpu_state_t);
    cpu_state_t* cs = (cpu_state_t*)rsp;
    memset_void(cs, 0, sizeof(*cs));
    cs->rflags = 0x202ULL;
    cs->rip    = (uint64_t)entry;
    t->rsp     = rsp;

    mlfq_enqueue(t, 0);
    return t;
}

sched_task_t* task_create_user(void (*entry)(void), uint64_t user_stack,
                               uint64_t user_entry, uint64_t cr3)
{
    sched_task_t* t = task_create_preempt(NULL);
    if (!t)
        return NULL;

    t->cr3 = cr3;
    t->has_user = 1;
    t->u_rip = user_entry;
    t->u_rsp = user_stack;
    t->u_flags = 0x202ULL;

    /* Phase 10.12: seed the kernel stack pointer explicitly so the first
     * context switch loads a valid RSP instead of garbage.  gui_server_entry
     * (t->ctx.rip) uses this stack to push the iretq frame (SS/RSP/RFLAGS/CS/RIP)
     * that drops the task into Ring 3.  kstack_top is 16 KiB above stack_base;
     * subtracting sizeof(cpu_state_t) leaves ample room for the iretq push
     * sequence plus the System V 128-byte red zone. */
    t->rsp = t->kstack_top - sizeof(cpu_state_t);

    /* cpu_switch_context() pops RIP from [t->rsp + 56], NOT from t->ctx.rip.
     * task_create_preempt() seeded cs->rip = 0 (entry was NULL); override it
     * with the real user entry point so the first context switch lands in
     * gui_server_entry, not at address 0. */
    ((cpu_state_t*)(uintptr_t)t->rsp)->rip = (uint64_t)entry;

    t->ctx.rip = (uint64_t)entry;
    t->ctx.rflags = 0x202ULL;

    /* Enqueue the task in the MLFQ so schedule_preempt() can pick it up.
     * Without this, the task exists but is never selected by the scheduler. */
    mlfq_enqueue(t, t->mlfq_level);

    return t;
}

/* ---- Resource quotas ----------------------------------------------------- */

void task_set_quota(sched_task_t* t, uint64_t ram_pages, uint64_t cpu_quota_ns)
{
    if (!t)
        return;
    t->ram_pages_max   = ram_pages;
    t->cpu_quota_ns    = cpu_quota_ns;
}

int task_charge_ram(sched_task_t* t, uint64_t pages)
{
    if (!t)
        return 0;
    if (t->ram_pages_max && t->ram_pages_used + pages > t->ram_pages_max)
        return -1;
    t->ram_pages_used += pages;
    return 0;
}

void task_release_ram(sched_task_t* t, uint64_t pages)
{
    if (!t)
        return;
    if (t->ram_pages_used >= pages)
        t->ram_pages_used -= pages;
    else
        t->ram_pages_used = 0;
}

/* ---- Initialization ------------------------------------------------------ */

void sched_preempt_init(void)
{
    unsigned cpu;
    spinlock_init(&g_sched_lock);

    for (cpu = 0; cpu < 16; cpu++) {
        g_sched_current[cpu] = NULL;
        g_sched_quantum_ticks[cpu] = 0;
        g_idle_task[cpu] = NULL;
    }

    for (unsigned i = 0; i < SCHED_MLFQ_LEVELS; i++) {
        g_mlfq_queues[i] = NULL;
        g_mlfq_tails[i] = NULL;
    }

    kprintf("SCHED: preemptive MLFQ initialized (LAPIC timer 1000 Hz)\r\n");
}

static void idle_entry(void)
{
    for (;;) {
        __asm__ volatile ("hlt");
        sched_yield();
    }
}

void sched_start_idle(unsigned cpu)
{
    if (!g_idle_task[cpu]) {
        g_idle_task[cpu] = task_create_preempt(idle_entry);
        if (g_idle_task[cpu]) {
            g_idle_task[cpu]->cpu_affinity = (int)cpu;
            g_idle_task[cpu]->mlfq_level = SCHED_MLFQ_LEVELS - 1;
            g_idle_task[cpu]->quantum_left = g_mlfq_quantum[SCHED_MLFQ_LEVELS - 1];
        }
    }
}

/* LAPIC timer vector 0xE0 is installed by apic.c's existing IRQ setup.
 * sched_register_lapic_timer is not needed; apic.c's lapic_timer_handler
 * calls lapic_timer_tick() defined above. */
