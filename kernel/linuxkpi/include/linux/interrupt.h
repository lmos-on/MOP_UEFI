#ifndef _LINUX_INTERRUPT_H
#define _LINUX_INTERRUPT_H
#include <linux/types.h>

typedef int (*irq_handler_t)(int irq, void *dev_id);

#define IRQF_SHARED    0x00000080u
#define IRQF_ONESHOT   0x00002000u
#define IRQF_DISABLED  0x00000020u
#define IRQ_HANDLED    1
#define IRQ_NONE       0
#define IRQ_RETVAL(x)  ((x) ? IRQ_HANDLED : IRQ_NONE)

int  kpi_request_irq(unsigned int irq, irq_handler_t handler,
                     unsigned long flags, const char *name, void *dev_id);
void kpi_free_irq(unsigned int irq, void *dev_id);
void kpi_enable_irq(unsigned int irq);
void kpi_disable_irq(unsigned int irq);

#define request_irq(i, h, f, n, d) kpi_request_irq((i), (h), (f), (n), (d))
#define free_irq(i, d)             kpi_free_irq((i), (d))
#define enable_irq(i)              kpi_enable_irq((i))
#define disable_irq(i)             kpi_disable_irq((i))
#endif
