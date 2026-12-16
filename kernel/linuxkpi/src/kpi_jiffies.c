/* Linux jiffies/HZ bridge.  timer_ticks is the PIT tick counter (pit.c). */
#include "kpi_api.h"
#include "linux/jiffies.h"
#include "pit.h"

uint64_t kpi_jiffies(void)
{
    return timer_ticks;
}

unsigned int kpi_hz(void)
{
    return HZ;
}
