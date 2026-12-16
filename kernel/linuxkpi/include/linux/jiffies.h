#ifndef _LINUX_JIFFIES_H
#define _LINUX_JIFFIES_H
#include <linux/types.h>

#define HZ 100u
/* jiffies is a function call in the bridge so every read is live. */
uint64_t kpi_jiffies(void);
unsigned int kpi_hz(void);
#define jiffies kpi_jiffies()

#define time_before(a, b)     ((int64_t)((a) - (b)) < 0)
#define time_after(a, b)      ((int64_t)((b) - (a)) < 0)
#define time_before_eq(a, b)  ((int64_t)((a) - (b)) <= 0)
#define time_after_eq(a, b)   ((int64_t)((b) - (a)) <= 0)
#define jiffies_to_msecs(j)   ((unsigned int)((j) * (1000u / HZ)))
#define msecs_to_jiffies(m)   ((unsigned int)((m) / (1000u / HZ)))
#endif
