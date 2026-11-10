#include <stdint.h>
#include "pit.h"
#include "irq.h"
#include "sched.h"

extern void schedule_preempt(void);

/* ----------------------------------------------------------------------------
 *  MOP OS - 8254 PIT driver, Channel 0 (Step 3.1)
 *
 *  FREQUENCY DIVISOR MATH - why 100 Hz is a divisor of 11931:
 *
 *  The 8254's Channel-0 input clock is an oscillator-driven 1.1931818 MHz.
 *  The chip divides that clock by a 16-bit "count latch" you program: it
 *  counts DOWN from the latch to 0 and re-loads, so the OUT/IRQ pulse rate is
 *
 *        IRQ0 rate  =  PIT_BASE_FREQ / divisor
 *
 *  To hit a target frequency the divisor must be the integer ratio:
 *
 *        divisor    =  PIT_BASE_FREQ / frequency
 *
 *  e.g. 100 Hz -> 1193182 / 100 = 11931  (fraction dropped; the actual rate
 *  is 1193182/11931 = 100.006 Hz - a 0.006% error, far inside PIT tolerance).
 *
 *  The divisor byte-latch is written LOW byte FIRST to port 0x40, then HIGH:
 *    11931 decimal = 0x2E9B  ->  0x9B low, 0x2E high.
 *  (Divisor 0 is treated as 65536 by the chip - a 18.2 Hz slow-tick rate;
 *  frequencies below 18 Hz are rejected for clarity.)
 *
 *  The 0x36 command byte (written first, to 0x43) selects:
 *    bits 7-6 = 00  channel 0
 *    bits 5-4 = 11  access mode = lobyte THEN hibyte (two writes)
 *    bits 3-1 = 011 mode 3 = SQUARE WAVE GENERATOR: OUT is high for half the
 *                count and low for half, toggling at the divisor midpoint so
 *                IRQ0 fires at exactly `frequency` pulses per second.
 *    bit  0   = 0  binary countdown (not BCD)
 *
 *  The IRQ0 handler (registered on IRQ 0) simply increments timer_ticks; EOI
 *  is handled centrally by irq_common_handler after the callback returns.
 * ------------------------------------------------------------------------- */

/* Default if callers pass 0 (or outside the latchable range). */
#define PIT_DEFAULT_HZ  100

static uint32_t s_frequency = PIT_DEFAULT_HZ;
static uint16_t s_divisor   = (uint16_t)(PIT_BASE_FREQ / PIT_DEFAULT_HZ);

volatile uint64_t timer_ticks = 0;

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" :: "a"(value), "Nd"(port));
}

/* Timer ISR: one pulse per programmed period -> one tick.
 *
 * Step 3.2 PREEMPTIVE HOOK: every IRQ0 pulse also becomes a scheduling
 * opportunity.  schedule() runs with IF=0 (interrupt-gate entry), so the
 * current task cannot be raced while we pick the next one; cpu_switch_context
 * then performs the actual stack/context swap and, when the interrupted task
 * is later re-selected, its save chain resumes in the ISR and iretq unwinds
 * it exactly as if no time had passed.  The whole 15-GPR save that protects
 * the preempted task's volatile registers already lives on its OWN stack in
 * the irq_regs_t frame built by irq_stubs.asm (see docs/step_3_2).
 *
 * The `current_task` guard keeps this a no-op until the scheduler exists: if
 * IRQ0 is unmasked during early boot (the 3.1 sleep_ms() proof) with only the
 * boot task runnable, schedule() finds nothing to switch to and returns. */
static void pit_tick_handler(irq_regs_t* regs)
{
    (void)regs;
    timer_ticks++;

    if (cpu_task())
        schedule();

    /* Also drive the new MLFQ scheduler (sched_task_t*) so that user-space
     * tasks such as the GUI server get dispatched.  The LAPIC timer that
     * normally calls schedule_preempt() may not fire under OVMF (no MADT/
     * RSDP), so the PIT is our reliable scheduling source. */
    schedule_preempt();
}

void pit_init(uint32_t frequency)
{
    uint16_t divisor;

    if (frequency == 0)
        frequency = PIT_DEFAULT_HZ;
    if (frequency < (uint32_t)(PIT_BASE_FREQ / 65536))
        frequency = (uint32_t)(PIT_BASE_FREQ / 65536);   /* clamp to 18.2 Hz */

    divisor  = (uint16_t)(PIT_BASE_FREQ / frequency);
    s_frequency = frequency;
    s_divisor   = divisor;

    /* 1) command: channel 0, two-byte access, mode 3, binary. */
    outb(PIT_CMD, PIT_MODE3);
    /* 2) the counter latch, low byte first, then high byte. */
    outb(PIT_CH0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CH0, (uint8_t)(divisor >> 8));

    timer_ticks = 0;
    irq_register_handler(0, pit_tick_handler);
}

uint16_t pit_current_divisor(void)
{
    return s_divisor;
}

/* BLOCKING delay measured in PIT ticks.  Needs IRQ0 unmasked (kernel_main
 * sti + pic_unmask(0)); ticks are rounded UP so even 1 ms pauses at least one
 * tick boundary.  IF-aware: HLT naps only when interrupts can actually wake
 * the CPU - with IF clear (e.g. a fault handler, or historically syscall
 * dispatch before Step 8.1 re-enabled it there) it spins on PAUSE instead,
 * so a HLT-with-IF-clear can never park the uniprocessor forever with zero
 * diagnostics.  Note the honest limit: with IF clear no ticks advance, so
 * the target is unreachable and the caller spins - enable interrupts first
 * (syscall_dispatch does) whenever progress must be guaranteed. */
void sleep_ms(uint32_t ms)
{
    uint64_t freq   = s_frequency;
    uint64_t need   = ((uint64_t)ms * freq + 999) / 1000;
    uint64_t target = (uint64_t)timer_ticks + need;

    while ((uint64_t)timer_ticks < target) {
        uint64_t f;

        __asm__ volatile ("pushfq; pop %0" : "=r"(f));
        if (f & RFLAGS_IF)
            __asm__ volatile ("hlt");   /* wakes on each PIT IRQ; re-check */
        else
            __asm__ volatile ("pause"); /* IF clear: nap without dying     */
    }
}