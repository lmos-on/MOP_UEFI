#ifndef _LINUX_SCHED_H
#define _LINUX_SCHED_H
#include <linux/types.h>
struct task_struct;
static inline int kpi_cond_resched(void) { return 0; }
#define cond_resched() kpi_cond_resched()
#define might_sleep()  do { } while (0)
#define current ((struct task_struct *)0)
#define set_current_state(s) do { } while (0)
#define TASK_RUNNING 0
#define TASK_INTERRUPTIBLE 1
#define MAX_SCHEDULE_TIMEOUT ((long)0x7fffffff)
#endif
