/* MMIO accessors.  PCI BARs are in the identity-mapped low window, so
 * ioremap() is the identity map and readl/writel are volatile loads/stores. */
#include "kpi_api.h"

void *kpi_ioremap(unsigned long phys, unsigned long size)
{
    (void)size;
    return (void *)(uintptr_t)phys;
}

void kpi_iounmap(void *addr)
{
    (void)addr;                    /* identity map: nothing to tear down */
}

unsigned char kpi_readb(const volatile void *addr)
{
    return *(const volatile unsigned char *)addr;
}

unsigned short kpi_readw(const volatile void *addr)
{
    return *(const volatile unsigned short *)addr;
}

unsigned int kpi_readl(const volatile void *addr)
{
    return *(const volatile unsigned int *)addr;
}

void kpi_writeb(unsigned char v, volatile void *addr)
{
    *(volatile unsigned char *)addr = v;
}

void kpi_writew(unsigned short v, volatile void *addr)
{
    *(volatile unsigned short *)addr = v;
}

void kpi_writel(unsigned int v, volatile void *addr)
{
    *(volatile unsigned int *)addr = v;
}
