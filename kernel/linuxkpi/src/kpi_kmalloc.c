/* Linux slab wrappers.  Constraint [ص7]: no new allocator - every allocation
 * goes through heap.c::kmalloc/kfree. */
#include "kpi_api.h"
#include "linux/string.h"
#include "heap.h"

/* Value of linux/slab.h's __GFP_ZERO.  The slab header is deliberately NOT
 * included here: its kmalloc(size, flags) macro would shadow heap.h's
 * kmalloc(size_t) declaration (the cause of the first build failure). */
#define KPI_GFP_ZERO 8u

void *kpi_kmalloc(unsigned long size, unsigned int flags)
{
    void *p = kmalloc((size_t)size);   /* heap.c (16-byte aligned payload) */
    if (p && (flags & KPI_GFP_ZERO))
        kpi_memset(p, 0, size);
    return p;
}

void *kpi_kzalloc(unsigned long size, unsigned int flags)
{
    return kpi_kmalloc(size, flags | KPI_GFP_ZERO);
}

void kpi_kfree(void *p)
{
    if (p)
        kfree(p);                      /* heap.c */
}
