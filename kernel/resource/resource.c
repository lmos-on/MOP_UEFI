#include "resource.h"
#include "sched_preempt.h"
#include "heap.h"
#include "pmm_enhanced.h"
#include "kprintf.h"
#include "spinlock.h"

/* Freestanding memset replacement. */
static void memset_void(void* dst, uint8_t val, uint64_t n)
{
    uint8_t* p = (uint8_t*)dst;
    while (n-- > 0)
        *p++ = val;
}

/* ============================================================================
 *  Resource Quota Controller
 * ========================================================================== */

spinlock_t g_resource_lock;
static resource_control_t* g_resource_table = NULL;
static uint32_t g_resource_max_pids = 1024;
static uint64_t g_last_reset_tick = 0;

static resource_control_t* resource_find_locked(sched_task_t* task)
{
    if (!task || !g_resource_table)
        return NULL;
    uint32_t pid = task->pid;
    if (pid >= g_resource_max_pids)
        return NULL;
    resource_control_t* rc = &g_resource_table[pid];
    if (!rc->quota.ram_pages_max && !rc->quota.cpu_quota_ns &&
        !rc->usage.ram_pages_used && !rc->usage.cpu_time_ns)
        return NULL;
    return rc;
}

void resource_controller_init(void)
{
    spinlock_init(&g_resource_lock);
    g_resource_table = (resource_control_t*)kmalloc(
        g_resource_max_pids * sizeof(resource_control_t));
    if (!g_resource_table) {
        kprintf("RESOURCE: OOM allocating control table\r\n");
        for (;;) __asm__ volatile ("hlt");
    }
    memset_void(g_resource_table, 0,
           g_resource_max_pids * sizeof(resource_control_t));
    g_last_reset_tick = sched_ticks;
    kprintf("RESOURCE: quota controller initialized (%u max PIDs)\r\n",
            g_resource_max_pids);
}

void resource_attach(sched_task_t* task, const resource_quota_t* quota)
{
    if (!task || !g_resource_table)
        return;
    uint64_t f;
    spinlock_acquire(&g_resource_lock, &f);
    uint32_t pid = task->pid;
    if (pid < g_resource_max_pids) {
        resource_control_t* rc = &g_resource_table[pid];
        if (quota) {
            rc->quota = *quota;
        } else {
            rc->quota.ram_pages_max = 256;
            rc->quota.cpu_quota_ns  = 0;
            rc->quota.max_fds       = 64;
            rc->quota.max_events    = 1024;
        }
        rc->usage.ram_pages_used    = 0;
        rc->usage.cpu_time_ns       = 0;
        rc->usage.fd_count          = 0;
        rc->usage.event_count       = 0;
        rc->usage.period_start_tick = sched_ticks;
        rc->cpu_throttled           = 0;
        rc->ram_exceeded            = 0;

        task->ram_pages_max = rc->quota.ram_pages_max;
        task->ram_pages_used = 0;
        task->cpu_quota_ns = rc->quota.cpu_quota_ns;
        task->cpu_used_ns = 0;
    }
    spinlock_release(&g_resource_lock, f);
}

void resource_detach(sched_task_t* task)
{
    if (!task || !g_resource_table)
        return;
    uint64_t f;
    spinlock_acquire(&g_resource_lock, &f);
    uint32_t pid = task->pid;
    if (pid < g_resource_max_pids) {
        memset_void(&g_resource_table[pid], 0, sizeof(resource_control_t));
        task->ram_pages_max = 0;
        task->ram_pages_used = 0;
        task->cpu_quota_ns = 0;
        task->cpu_used_ns = 0;
    }
    spinlock_release(&g_resource_lock, f);
}

int resource_charge_ram(sched_task_t* task, uint64_t pages)
{
    if (!task || pages == 0)
        return 0;
    uint64_t f;
    spinlock_acquire(&g_resource_lock, &f);
    int ret = 0;
    uint32_t pid = task->pid;
    if (pid < g_resource_max_pids) {
        resource_control_t* rc = &g_resource_table[pid];
        if (rc->quota.ram_pages_max &&
            rc->usage.ram_pages_used + pages > rc->quota.ram_pages_max)
        {
            rc->ram_exceeded = 1;
            ret = -1;
        } else {
            rc->usage.ram_pages_used += pages;
            rc->ram_exceeded = 0;
            task->ram_pages_used = rc->usage.ram_pages_used;
            ret = 0;
        }
    }
    spinlock_release(&g_resource_lock, f);
    return ret;
}

void resource_release_ram(sched_task_t* task, uint64_t pages)
{
    if (!task || pages == 0)
        return;
    uint64_t f;
    spinlock_acquire(&g_resource_lock, &f);
    uint32_t pid = task->pid;
    if (pid < g_resource_max_pids) {
        resource_control_t* rc = &g_resource_table[pid];
        if (rc->usage.ram_pages_used >= pages) {
            rc->usage.ram_pages_used -= pages;
            rc->ram_exceeded = 0;
            task->ram_pages_used = rc->usage.ram_pages_used;
        }
    }
    spinlock_release(&g_resource_lock, f);
}

int resource_charge_cpu(sched_task_t* task, uint64_t ns)
{
    if (!task || ns == 0)
        return 0;
    uint64_t f;
    spinlock_acquire(&g_resource_lock, &f);
    int throttled = 0;
    uint32_t pid = task->pid;
    if (pid < g_resource_max_pids) {
        resource_control_t* rc = &g_resource_table[pid];
        if (sched_ticks - rc->usage.period_start_tick >= 1000) {
            rc->usage.cpu_time_ns = 0;
            rc->usage.period_start_tick = sched_ticks;
            rc->cpu_throttled = 0;
        }
        rc->usage.cpu_time_ns += ns;
        task->cpu_used_ns = rc->usage.cpu_time_ns;
        if (rc->quota.cpu_quota_ns &&
            rc->usage.cpu_time_ns > rc->quota.cpu_quota_ns)
        {
            rc->cpu_throttled = 1;
            task->cpu_quota_ns = rc->quota.cpu_quota_ns;
            throttled = 1;
        }
    }
    spinlock_release(&g_resource_lock, f);
    return throttled;
}

void resource_reset_cpu_period(void)
{
    uint64_t f;
    spinlock_acquire(&g_resource_lock, &f);
    for (uint32_t i = 0; i < g_resource_max_pids; i++) {
        resource_control_t* rc = &g_resource_table[i];
        if (rc->usage.cpu_time_ns || rc->quota.cpu_quota_ns) {
            rc->usage.cpu_time_ns = 0;
            rc->usage.period_start_tick = sched_ticks;
            rc->cpu_throttled = 0;
        }
    }
    spinlock_release(&g_resource_lock, f);
}

int resource_may_event(sched_task_t* task)
{
    if (!task)
        return 1;
    uint64_t f;
    spinlock_acquire(&g_resource_lock, &f);
    int may = 1;
    uint32_t pid = task->pid;
    if (pid < g_resource_max_pids) {
        resource_control_t* rc = &g_resource_table[pid];
        if (rc->quota.max_events &&
            rc->usage.event_count >= rc->quota.max_events)
            may = 0;
    }
    spinlock_release(&g_resource_lock, f);
    return may;
}

void resource_record_event(sched_task_t* task)
{
    if (!task)
        return;
    uint64_t f;
    spinlock_acquire(&g_resource_lock, &f);
    uint32_t pid = task->pid;
    if (pid < g_resource_max_pids)
        g_resource_table[pid].usage.event_count++;
    spinlock_release(&g_resource_lock, f);
}

void resource_consume_event(sched_task_t* task)
{
    if (!task)
        return;
    uint64_t f;
    spinlock_acquire(&g_resource_lock, &f);
    uint32_t pid = task->pid;
    if (pid < g_resource_max_pids) {
        resource_control_t* rc = &g_resource_table[pid];
        if (rc->usage.event_count > 0)
            rc->usage.event_count--;
    }
    spinlock_release(&g_resource_lock, f);
}

resource_control_t* resource_get(sched_task_t* task)
{
    if (!task || !g_resource_table)
        return NULL;
    uint32_t pid = task->pid;
    if (pid >= g_resource_max_pids)
        return NULL;
    return &g_resource_table[pid];
}

void resource_dump(void)
{
    kprintf("RESOURCE: per-process usage:\r\n");
    for (uint32_t i = 0; i < g_resource_max_pids; i++) {
        resource_control_t* rc = &g_resource_table[i];
        if (!rc->usage.ram_pages_used && !rc->usage.cpu_time_ns &&
            !rc->quota.ram_pages_max)
            continue;
        kprintf("  pid=%u: ram=%llu/%llu pages, cpu=%llu ns, "
                "throttled=%d, ram_exceeded=%d\r\n",
                i,
                (unsigned long long)rc->usage.ram_pages_used,
                (unsigned long long)rc->quota.ram_pages_max,
                (unsigned long long)rc->usage.cpu_time_ns,
                rc->cpu_throttled,
                rc->ram_exceeded);
    }
}