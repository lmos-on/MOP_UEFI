#ifndef RESOURCE_H
#define RESOURCE_H

#include <stdint.h>
#include <stddef.h>
#include "sched_preempt.h"
#include "spinlock.h"

/* ============================================================================
 *  Resource Quota Controller (Phase 3)
 *
 *  The kernel is the absolute dictator over CPU time and RAM. Every task
 *  carries hard quotas and running usage. Enforcement points:
 *    * RAM: pmm_alloc_page() -> resource_charge_ram(); over-quota = NULL.
 *    * CPU: scheduler calls resource_charge_cpu() at each quantum end;
 *      over-quota tasks are throttled to MLFQ level 3.
 * ========================================================================== */

/* Hard quota limits per task. Zero = unlimited. */
typedef struct resource_quota {
    uint64_t ram_pages_max;      /* max 4 KiB pages (0 = unlimited) */
    uint64_t cpu_quota_ns;       /* max CPU ns per second (0 = unlimited) */
    uint64_t max_fds;            /* max open file descriptors (0 = unlimited) */
    uint64_t max_events;         /* max pending GUI events (0 = unlimited) */
} resource_quota_t;

/* Running usage counters */
typedef struct resource_usage {
    uint64_t ram_pages_used;     /* pages currently charged */
    uint64_t cpu_time_ns;        /* CPU time consumed this period */
    uint64_t fd_count;           /* open file descriptors */
    uint64_t event_count;        /* pending GUI events */
    uint64_t period_start_tick;  /* tick when current CPU period began */
} resource_usage_t;

/* Per-task resource control block */
typedef struct resource_control {
    resource_quota_t  quota;
    resource_usage_t  usage;
    uint8_t           cpu_throttled;
    uint8_t           ram_exceeded;
    uint8_t           pad[6];
} resource_control_t;

/* Global spinlock (non-static so syscall dispatch can use it) */
extern spinlock_t g_resource_lock;

/* ---- API ----------------------------------------------------------------- */

void resource_controller_init(void);
void resource_attach(sched_task_t* task, const resource_quota_t* quota);
void resource_detach(sched_task_t* task);

int  resource_charge_ram(sched_task_t* task, uint64_t pages);
void resource_release_ram(sched_task_t* task, uint64_t pages);
int  resource_charge_cpu(sched_task_t* task, uint64_t ns);
void resource_reset_cpu_period(void);

int  resource_may_event(sched_task_t* task);
void resource_record_event(sched_task_t* task);
void resource_consume_event(sched_task_t* task);

resource_control_t* resource_get(sched_task_t* task);
void resource_dump(void);

#endif /* RESOURCE_H */