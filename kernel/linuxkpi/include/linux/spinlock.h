#ifndef MOP_LINUX_SPINLOCK_H
#define MOP_LINUX_SPINLOCK_H
#include <stdint.h>
#include <linux/compiler.h>

/* Layout-compatible with the kernel's spinlock_t (one volatile u32 bit). */
#ifndef MOP_SPINLOCK_H
typedef struct { volatile uint32_t bit; } spinlock_t;
#endif
typedef uint64_t spinlock_flags_t;

void kpi_spin_init(spinlock_t *lock);
void kpi_spin_lock(spinlock_t *lock);
void kpi_spin_unlock(spinlock_t *lock);
void kpi_spin_lock_irqsave(spinlock_t *lock, spinlock_flags_t *flags);
void kpi_spin_unlock_irqrestore(spinlock_t *lock, spinlock_flags_t flags);
int  kpi_spin_trylock(spinlock_t *lock);

#define spin_lock_init(l)        kpi_spin_init((l))
#define spin_lock(l)             kpi_spin_lock((l))
#define spin_unlock(l)           kpi_spin_unlock((l))
#define spin_lock_irqsave(l, f)  kpi_spin_lock_irqsave((l), &(f))
#define spin_unlock_irqrestore(l, f) kpi_spin_unlock_irqrestore((l), (f))
#define spin_trylock(l)          kpi_spin_trylock((l))
#define spin_lock_irq(l)         kpi_spin_lock_irqsave((l), &(spinlock_flags_t){0})
#define spin_unlock_irq(l)       kpi_spin_unlock((l))
#endif
