#ifndef _LINUX_DELAY_H
#define _LINUX_DELAY_H
#include <linux/types.h>
void kpi_udelay(unsigned long usec);
void kpi_mdelay(unsigned long msec);
void kpi_msleep(unsigned long msec);
#define udelay(u)  kpi_udelay((unsigned long)(u))
#define mdelay(m)  kpi_mdelay((unsigned long)(m))
#define msleep(m)  kpi_msleep((unsigned long)(m))
#endif
