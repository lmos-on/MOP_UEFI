#include <stdint.h>
#include "spinlock.h"
#include "irq.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - SMP spinlocks : implementation (Step 10.2)
 *
 *  `lock bts dword [mem], 0` atomically sets bit 0 and reports the OLD bit in
 *  CF: CF=0 means this CPU won the race.  Losers spin reading the word and
 *  issuing `pause` (re-testing only after observing 0 keeps the bus quiet -
 *  textbook test-and-test-and-set).  All paths are -O2/-mno-sse clean scalar
 *  code; `volatile` + `memory` clobbers keep the compiler out of the protocol.
 * ------------------------------------------------------------------------- */

void spinlock_init(spinlock_t* l)
{
    l->bit = 0;
}

void spinlock_acquire(spinlock_t* l, uint64_t* flags)
{
    uint64_t f = irq_save();      /* snapshot RFLAGS, IF <- 0               */
    uint8_t  old;

    for (;;) {
        /* Fast path: atomic test-and-set. */
        __asm__ volatile ("lock btsl $0, %1; setc %0"
                          : "=r"(old), "+m"(l->bit) :: "memory", "cc");
        if (!old) {
            *flags = f;
            return;               /* won: bit was 0, now 1, we hold it      */
        }
        /* Slow path: poll the word until it LOOKS free, then re-race. */
        while (l->bit & 1u)
            __asm__ volatile ("pause" ::: "memory");
    }
}

int spinlock_try_acquire(spinlock_t* l, uint64_t* flags)
{
    uint64_t f = irq_save();
    uint8_t  old;

    __asm__ volatile ("lock btsl $0, %1; setc %0"
                      : "=r"(old), "+m"(l->bit) :: "memory", "cc");
    if (!old) {
        *flags = f;
        return 1;
    }
    irq_restore(f);               /* lost: leave everything exactly as found */
    return 0;
}

void spinlock_release(spinlock_t* l, uint64_t flags)
{
    __asm__ volatile ("" ::: "memory");
    l->bit = 0;                   /* plain store releases (we own the bit)  */
    irq_restore(flags);
}

void spinlock_acquire_plain(spinlock_t* l)
{
    uint8_t old;

    for (;;) {
        __asm__ volatile ("lock btsl $0, %1; setc %0"
                          : "=r"(old), "+m"(l->bit) :: "memory", "cc");
        if (!old)
            return;
        while (l->bit & 1u)
            __asm__ volatile ("pause" ::: "memory");
    }
}

void spinlock_release_plain(spinlock_t* l)
{
    __asm__ volatile ("" ::: "memory");
    l->bit = 0;
}
