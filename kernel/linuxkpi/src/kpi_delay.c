/* Delay helpers.  msleep uses the PIT tick counter, so jiffies advance while
 * the caller waits (required by the KPI_JIFFIES_OK self-test). */
#include "kpi_api.h"
#include "linux/delay.h"
#include "pit.h"

void kpi_udelay(unsigned long usec)
{
    while (usec--) {
        unsigned i;
        for (i = 0; i < 24u; i++)
            __asm__ volatile ("pause" ::: "memory");
    }
}

void kpi_mdelay(unsigned long msec)
{
    while (msec--)
        kpi_udelay(1000ul);
}

void kpi_msleep(unsigned long msec)
{
    sleep_ms((uint32_t)msec);
}
