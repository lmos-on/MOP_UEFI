#ifndef MOP_PIT_H
#define MOP_PIT_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - 8254 Programmable Interval Timer, Channel 0 (Step 3.1)
 *
 *  pit_init(frequency) arms the PIT at the requested IRQ0 rate (default 100 Hz)
 *  and registers the tick-accumulator handler on IRQ 0.  After irq.c + PIC
 *  unmask + sti, timer_ticks increments once per PIT period; sleep_ms(ms) spins
 *  on it.  The frequency is bounded below by the PIT's max divisor (65535):
 *      f_min = 1193182 / 65535 = 18.2 Hz  (the BIOS default tick rate).
 * ------------------------------------------------------------------------- */

/* PIT I/O map (legacy ISA). */
#define PIT_CH0        0x40   /* Channel 0 counter data (readback/latch or write) */
#define PIT_CH1        0x41   /* Channel 1 (DRAM refresh, must stay untouched)    */
#define PIT_CH2        0x42   /* Channel 2 (PC speaker)                           */
#define PIT_CMD        0x43   /* Command/mode-control register                    */

/* The 8254 Channel-0 input clock: 1.1931816 MHz (PIT oscillator / 12). */
#define PIT_BASE_FREQ  1193182UL

/* Command byte for "channel 0, lobyte then hibyte, mode 3 (square wave),
 * binary counting":  0b00 11 011 0  =  0x36. */
#define PIT_MODE3      0x36

void pit_init(uint32_t frequency);
void sleep_ms(uint32_t ms);

/* Global tick counter, bumped once per PIT period from the IRQ0 handler.
 * Read from any context (threads, boot task loop, device drivers). */
extern volatile uint64_t timer_ticks;

/* The current 16-bit counter divisor (for diagnostics). */
uint16_t pit_current_divisor(void);

#endif /* MOP_PIT_H */