#ifndef MOP_KPI_API_H
#define MOP_KPI_API_H
/* Single declaration point for the KPI implementations.  Public Linux-facing
 * declarations live in include/linux/*.h; this header is kernel-internal. */
#include <stdint.h>
#include <stddef.h>
#include "spinlock.h"          /* MOP spinlock_t (root) */
#include "linux/list.h"
#include "linux/interrupt.h"
#include "linux/types.h"

/* slab */
void *kpi_kmalloc(unsigned long size, unsigned int flags);
void *kpi_kzalloc(unsigned long size, unsigned int flags);
void  kpi_kfree(void *p);

/* spinlocks */
void kpi_spin_init(spinlock_t *lock);
void kpi_spin_lock(spinlock_t *lock);
void kpi_spin_unlock(spinlock_t *lock);
void kpi_spin_lock_irqsave(spinlock_t *lock, uint64_t *flags);
void kpi_spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags);
int  kpi_spin_trylock(spinlock_t *lock);

/* lists */
void kpi_list_init(struct list_head *head);
void kpi_list_add(struct list_head *n, struct list_head *head);
void kpi_list_add_tail(struct list_head *n, struct list_head *head);
void kpi_list_del(struct list_head *entry);
int  kpi_list_empty(const struct list_head *head);

/* time */
uint64_t kpi_jiffies(void);
unsigned int kpi_hz(void);
void kpi_udelay(unsigned long usec);
void kpi_mdelay(unsigned long msec);
void kpi_msleep(unsigned long msec);

/* PCI config space */
unsigned short kpi_pci_read16(unsigned int bus, unsigned int slot,
                              unsigned int func, unsigned int off);
unsigned int kpi_pci_read32(unsigned int bus, unsigned int slot,
                            unsigned int func, unsigned int off);
void kpi_pci_write16(unsigned int bus, unsigned int slot, unsigned int func,
                     unsigned int off, unsigned short val);
void kpi_pci_write32(unsigned int bus, unsigned int slot, unsigned int func,
                     unsigned int off, unsigned int val);

/* MMIO */
void *kpi_ioremap(unsigned long phys, unsigned long size);
void kpi_iounmap(void *addr);
unsigned char kpi_readb(const volatile void *addr);
unsigned short kpi_readw(const volatile void *addr);
unsigned int kpi_readl(const volatile void *addr);
void kpi_writeb(unsigned char v, volatile void *addr);
void kpi_writew(unsigned short v, volatile void *addr);
void kpi_writel(unsigned int v, volatile void *addr);

/* string + console */
void *kpi_memset(void *dst, int c, unsigned long n);
void *kpi_memcpy(void *dst, const void *src, unsigned long n);
unsigned long kpi_strlen(const char *s);
int kpi_strcmp(const char *a, const char *b);
void kpi_puts(const char *s);
void kpi_print_u64(uint64_t v);

/* interrupts */
int  kpi_request_irq(unsigned int irq, irq_handler_t handler,
                     unsigned long flags, const char *name, void *dev_id);
void kpi_free_irq(unsigned int irq, void *dev_id);

/* work */
struct work_struct;
int kpi_schedule_work(struct work_struct *work);

#endif /* MOP_KPI_API_H */
