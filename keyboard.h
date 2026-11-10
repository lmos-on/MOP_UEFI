#ifndef MOP_KEYBOARD_H
#define MOP_KEYBOARD_H

/* ----------------------------------------------------------------------------
 *  MOP OS - PS/2 keyboard driver (Step 3.1)
 *
 *  keyboard_init() enables the first PS/2 port and claims IRQ 1.  Each IRQ1
 *  reads one scancode from data port 0x60, decodes it with a Set 1 lookup
 *  table (with a Shift state), and echoes the printable character to the VGA
 *  text buffer.  Pressing Enter advances the line.
 * ------------------------------------------------------------------------- */

void keyboard_init(void);

/* Ring of the last KB_TYPED_RING printable characters echoed (0-safe): lets
 * the boot task prove raw PS/2 input reached the decoded handler even when
 * the rolling VGA stream would otherwise scroll an echoed keystroke away. */
#define KB_TYPED_RING 40
const char* keyboard_typed(void);

/* ISR-fed FIFO bound to the interactive shell (Step 5.1).  The IRQ1 handler
 * pushes every decoded non-zero byte - prints, '\b' (scan 0x0E), '\n'
 * (scan 0x1C) - so the editor can reconstruct a line and echo it.  On
 * overrun the OLDEST byte is dropped (keystrokes never stall the ISR). */
#define KB_FIFO_SIZE 128
int keyboard_read(void);              /* next decoded byte, or -1 when empty */

/* Blocking read: pops the next decoded ASCII byte from the FIFO.  If the
 * buffer is empty, yields the CPU via schedule() and retries until a key is
 * pressed (IRQ1 deposits a byte into the FIFO).  Safe to call from task
 * context (e.g. the shell boot task).  This is the text-mode equivalent of
 * sys_getc. */
int keyboard_read_blocking(void);

#endif /* MOP_KEYBOARD_H */