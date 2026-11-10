/* Migrated to UEFI on Friday, October 30, 2026 */
#ifndef MOP_SHELL_H
#define MOP_SHELL_H

/* ----------------------------------------------------------------------------
 *  MOP OS - Interactive kernel shell / CLI (Step 5.1)
 *
 *  shell_init() prints a small banner and the first 'mopos:# ' prompt on
 *  both the VGA console and COM1.  shell_run() then enters the shell's input-
 *  poll loop and NEVER returns: the BOOT TASK takes the shell role, wedged
 *  into the same preemptive round-robin as the two worker threads, so the
 *  100 Hz PIT still slices it and the workers keep spinning beside it.
 *
 *  INPUT SOURCES (both polled, both echoed exactly once per sink):
 *    * PS/2 keyboard - IRQ1 decoder prints the byte into the VGA buffer and
 *      pushes it into a FIFO (keyboard_read/Step 5.1 FIFO).
 *    * Serial COM1    - serial_getc() polls the 16550 Rx-FIFO (LSR bit 0).
 * ------------------------------------------------------------------------- */

#define SHELL_LINE_MAX   256   /* line editor capacity (bytes, excl. NUL) */

void shell_init(void);         /* banner + first prompt (kernel_main)       */
void shell_run(void);          /* never-returning editor + dispatch loop    */

#endif /* MOP_SHELL_H */