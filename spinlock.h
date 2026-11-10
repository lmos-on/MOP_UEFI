#ifndef MOP_SPINLOCK_H
#define MOP_SPINLOCK_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - SMP spinlocks (Step 10.2)
 *
 *  A test-and-set bit lock for short kernel critical sections shared across
 *  CPUs.  The primitive is `lock bts` (atomic test-and-set, bit 0 = held);
 *  waiters issue `pause` so sibling hyperthreads (and QEMU-TCG dasher
 *  scheduling) are not starved by a tight read loop.
 *
 *  IRQ DISCIPLINE: every acquire snapshots RFLAGS and clears IF, every
 *  release restores the snapshot (the irq_save/irq_restore pattern from
 *  irq.h).  Rationale: schedule() and the allocator paths run in BOTH task
 *  context (IF=1) and IRQ context (IF=0, e.g. PIT/LAPIC tick -> schedule).
 *  Without the guard, an IRQ handler spinning on a lock its own preempted
 *  task context holds would deadlock that CPU forever.  With it, critical
 *  sections are atomic against local IRQs AND remote CPUs.
 *
 *  LOCK ORDER (global, must never invert - see docs/step_10_2):
 *      sched_lock -> proc_lock -> net_lock -> {heap_lock, pmm_lock, ahci_lock}
 *      -> print_lock (innermost leaf; kprintf never acquires anything else)
 *  heap/pmm/ahci never acquire each other or anything above them.  net_lock
 *  may be held across bounded sleeps (ARP miss, TCP FIN wait): the waiter
 *  spins on `pause` with IF=0 while the holder progresses on PIT ticks, so
 *  this cannot deadlock - only contend, briefly and rarely.
 * ------------------------------------------------------------------------- */

typedef struct {
    volatile uint32_t bit;        /* bit 0: 0 = free, 1 = held               */
} spinlock_t;

void spinlock_init(spinlock_t* l);

/* Acquire (spin on `pause` until the bit flips) with IRQs masked; the prior
 * RFLAGS word lands in *flags for release. */
void spinlock_acquire(spinlock_t* l, uint64_t* flags);

/* Try once, no waiting: 1 = acquired (IRQs masked, flags stored), 0 = busy
 * (flags untouched, interrupts unchanged). */
int spinlock_try_acquire(spinlock_t* l, uint64_t* flags);

/* Release a lock taken by _acquire/_try_acquire; restores the saved IF. */
void spinlock_release(spinlock_t* l, uint64_t flags);

/* Plain (non-IRQ-masking) acquire/release for critical sections that SLEEP
 * (sleep_ms needs PIT ticks, which an irqsave lock would freeze on the
 * holder's CPU).  CORRECT ONLY when no IRQ handler on any CPU ever takes the
 * same lock: an IRQ preempting the holder must never spin on it, or the
 * holder (preempted, IF=0 in the handler) can never release.  In this kernel
 * that holds for net_lock (PIT/keyboard/LAPIC handlers never touch net).
 * Spinners keep IF=1, stay preemptible, and always make progress. */
void spinlock_acquire_plain(spinlock_t* l);
void spinlock_release_plain(spinlock_t* l);

#endif /* MOP_SPINLOCK_H */
