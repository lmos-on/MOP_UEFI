/* Small console helpers.  The variadic printk() macro maps directly to the
 * kernel's exported kprintf(), so no va_list shim is needed here. */
#include "kpi_api.h"
#include "kprintf.h"

void kpi_puts(const char *s)
{
    if (s) kprintf("%s", s);
}

void kpi_print_u64(uint64_t v)
{
    kprintf("%llu", (unsigned long long)v);
}
