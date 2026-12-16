#ifndef _LINUX_SLAB_H
#define _LINUX_SLAB_H
#include <linux/types.h>

#define GFP_KERNEL   0u
#define GFP_ATOMIC   1u
#define GFP_NOWAIT   2u
#define GFP_DMA      4u
#define GFP_USER     0u
#define __GFP_ZERO   8u
#define __GFP_WAIT   0u

void *kpi_kmalloc(unsigned long size, unsigned int flags);
void *kpi_kzalloc(unsigned long size, unsigned int flags);
void kpi_kfree(void *p);

#define kmalloc(size, flags) kpi_kmalloc((unsigned long)(size), (flags))
#define kzalloc(size, flags) kpi_kzalloc((unsigned long)(size), (flags))
#define kfree(p)             kpi_kfree((p))
#define kzfree(p)            kpi_kfree((p))
#define kmalloc_array(n, s, f) kpi_kmalloc((unsigned long)(n) * (s), (f))
#define kcalloc(n, s, f)       kpi_kzalloc((unsigned long)(n) * (s), (f))
#endif
