#ifndef _LINUX_IO_H
#define _LINUX_IO_H
#include <linux/types.h>
#include <linux/compiler.h>

/* PCI BARs live in the low identity-mapped physical window. */
void __iomem *kpi_ioremap(unsigned long phys, unsigned long size);
void kpi_iounmap(void __iomem *addr);
unsigned char  kpi_readb(const volatile void __iomem *addr);
unsigned short kpi_readw(const volatile void __iomem *addr);
unsigned int   kpi_readl(const volatile void __iomem *addr);
void kpi_writeb(unsigned char v, volatile void __iomem *addr);
void kpi_writew(unsigned short v, volatile void __iomem *addr);
void kpi_writel(unsigned int v, volatile void __iomem *addr);

#define ioremap(p, s)      kpi_ioremap((unsigned long)(p), (unsigned long)(s))
#define iounmap(a)         kpi_iounmap((a))
#define readb(a)           kpi_readb((const volatile void __iomem *)(a))
#define readw(a)           kpi_readw((const volatile void __iomem *)(a))
#define readl(a)           kpi_readl((const volatile void __iomem *)(a))
#define writeb(v, a)       kpi_writeb((v), (volatile void __iomem *)(a))
#define writew(v, a)       kpi_writew((v), (volatile void __iomem *)(a))
#define writel(v, a)       kpi_writel((v), (volatile void __iomem *)(a))
#endif
