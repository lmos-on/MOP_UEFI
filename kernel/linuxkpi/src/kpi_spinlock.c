/* Linux spinlock wrappers over spinlock.c (test-and-set + IRQ-safe flags).
 * No locking primitive is reimplemented here. */
#include "kpi_api.h"
#include "linux/spinlock.h"
#include "spinlock.h"

void kpi_spin_init(spinlock_t *lock)
{
    if (lock) spinlock_init(lock);
}

void kpi_spin_lock(spinlock_t *lock)
{
    if (lock) spinlock_acquire_plain(lock);
}

void kpi_spin_unlock(spinlock_t *lock)
{
    if (lock) spinlock_release_plain(lock);
}

int kpi_spin_trylock(spinlock_t *lock)
{
    uint8_t old = 1;
    if (!lock) return 0;
    __asm__ volatile("lock btsl $0, %1; setc %0"
                     : "=r"(old), "+m"(lock->bit) :: "memory", "cc");
    return old ? 0 : 1;
}

void kpi_spin_lock_irqsave(spinlock_t *lock, uint64_t *flags)
{
    if (lock && flags) spinlock_acquire(lock, flags);
}

void kpi_spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags)
{
    if (lock) spinlock_release(lock, flags);
}
