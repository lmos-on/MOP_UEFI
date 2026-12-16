#include <stdint.h>
#include "keyboard.h"
#include "irq.h"
#include "pic.h"
#include "sched.h"
#include "serial.h"
#include "kernel_events.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - PS/2 keyboard driver (Step 3.1)
 *
 *  HARDWARE PATH OF A KEYSTROKE
 *  The keyboard (or QEMU's emulated one) produces scan codes on its PS/2
 *  port 1 as Set 1 bytes: a MAKE code on press (e.g. 0x1E = 'a') and a BREAK
 *  code = MAKE | 0x80 on release (0x9E).  The 8042 controller raises its data
 *  line: with IRQ1 unmasked, the PIC drives INTR, the CPU takes the gate at
 *  IDT vector 33, and irq_common_stub runs the handler registered below.
 *
 *  The handler then reads DATA PORT 0x60 (which clears the 8042's output
 *  buffer flag in the status port), classifies the byte, and queues it.
 *
 *  PREFIXES: 0xE0 marks an EXTENDED key (numpad/arrows - ignored here);
 *  shift is tracked from MAKES (0x2A left / 0x36 right) and BREAKS (0xAA /
 *  0xB6) so the two lookup tables flip smoothly without re-reading the port.
 *
 *  INPUT ROUTING (Phase 13.0):
 *  When g_gui_mode == 0, decoded bytes go to the Ring-0 shell FIFO (current
 *  behaviour).  The shell's line editor owns all screen/serial echo - the
 *  ISR never paints a glyph.  When g_gui_mode == 1, decoded events go
 *  to the universal event queue for Ring-3 consumption via sys_get_event();
 *  no screen echo occurs in GUI mode.
 * ------------------------------------------------------------------------- */

#define KB_DATA   0x60            /* PS/2 data port (read = scancode)   */
#define KB_STATUS 0x64            /* 8042 status register                */
#define KB_CMD    0x64            /* 8042 command register (write side)  */
#define PS2_CTRL_ENABLE_PORT1 0xAE

/* ------------------------------------------------------------------------- */
/*  Set 1 scan-code -> ASCII tables (indexed by make code). 0 = no glyph.     */
/* ------------------------------------------------------------------------- */
static const char s_scancode_ascii[128] = {
    /* 0x00-0x0F */
    0, 0x1B /*Esc*/, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
    '-', '=', '\b', '\t',
    /* 0x10-0x1F */
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']',
    '\n' /*Enter*/, 0 /*Ctrl-L*/, 'a', 's',
    /* 0x20-0x2F */
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    0 /*Shift-L*/, '\\', 'z', 'x', 'c', 'v',
    /* 0x30-0x3F */
    'b', 'n', 'm', ',', '.', '/',
    0 /*Shift-R*/, '*', 0 /*Alt-L*/, ' ', 0 /*Caps*/,
    0, 0, 0, 0, 0
};

/* Shifted column for the same make codes (digit row becomes symbols). */
static const char s_scancode_shift_ascii[128] = {
    /* 0x00-0x0F */
    0, 0x1B, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+',
    '\b', '\t',
    /* 0x10-0x1F */
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}',
    '\n', 0, 'A', 'S',
    /* 0x20-0x2F */
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
    0, '|', 'Z', 'X', 'C', 'V',
    /* 0x30-0x3F */
    'B', 'N', 'M', '<', '>', '?',
    0, '*', 0, ' ', 0, 0, 0, 0, 0, 0
};

static volatile uint8_t s_shift;     /* Shift pressed across MAKE/BREAK pairs */
static volatile uint8_t s_extended;  /* 0xE0 prefix pending (ignore the rest) */

/* "[KBD] Scancode: 0xXX -> ASCII: Y" on COM1 for every decoded key.
 * Serial-only (serial_puts): no VGA echo, so it is safe in GUI mode
 * and is the clean, parseable line a host log can grep for. */
static void kbd_serial_log(uint8_t scancode, char ch)
{
    static const char hexd[] = "0123456789ABCDEF";
    char shown = (ch >= 0x20 && ch <= 0x7E) ? ch : '?';
    char buf[36];
    int n = 0;
    const char* pre = "[KBD] Scancode: 0x";
    while (*pre) buf[n++] = *pre++;
    buf[n++] = hexd[(scancode >> 4) & 0xF];
    buf[n++] = hexd[scancode & 0xF];
    const char* mid = " -> ASCII: ";
    while (*mid) buf[n++] = *mid++;
    buf[n++] = shown;
    buf[n++] = '\r';
    buf[n++] = '\n';
    buf[n] = '\0';
    serial_puts(buf);
}

/* Even-length producer/consumer FIFO for the shell.  The keyboard ISR (the
 * producer) writes s_fifo_head; the shell task (the consumer) advances
 * s_fifo_tail.  Modulo arithmetic keeps both indices in [0, KB_FIFO_SIZE). */
static char              s_fifo[KB_FIFO_SIZE];
static volatile unsigned s_fifo_head;   /* next free slot (ISR writes here)   */
static volatile unsigned s_fifo_tail;   /* next byte to read (shell reads)    */

int keyboard_read(void)
{
    if (s_fifo_tail == s_fifo_head)
        return -1;
    {
        const int c = (int)(unsigned char)s_fifo[s_fifo_tail];
        s_fifo_tail = (s_fifo_tail + 1u) % KB_FIFO_SIZE;
        return c;
    }
}

/* Blocking read: yields via schedule() until a decoded byte is available.
 * The IRQ1 handler deposits bytes into s_fifo; when the FIFO is empty we
 * give up the CPU so other tasks (workers) can run while we wait for the
 * next keystroke.  The PIT timer (100 Hz) keeps preemption alive so we are
 * guaranteed to be rescheduled. */
int keyboard_read_blocking(void)
{
    int c;
    while ((c = keyboard_read()) < 0)
        schedule();
    return c;
}

/* Ring of decoded printable ASCII, newest-first overwrite; keyboard_typed()
 * returns it 0-terminated. Volatile because the ISR writes it. */
static char              s_typed[KB_TYPED_RING];
static volatile unsigned s_typed_len;

const char* keyboard_typed(void)
{
    s_typed[s_typed_len % KB_TYPED_RING] = 0;   /* NUL at the current head    */
    return s_typed;
}

/* ------------------------------------------------------------------------- */
/*  Port helpers                                                              */
/* ------------------------------------------------------------------------- */
static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" :: "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

/* Drain any bytes queued in the 8042 output buffer before arming IRQ1 so the
 * first real keystroke is not mistaken for stale boot noise. */
static void keyboard_flush(void)
{
    while ((inb(KB_STATUS) & 0x01) != 0)   /* output buffer full bit set?    */
        (void)inb(KB_DATA);                /*   read + discard one old byte  */
}

/* ------------------------------------------------------------------------- */
/*  IRQ 1 handler                                                             */
/* ------------------------------------------------------------------------- */
static void keyboard_irq_handler(irq_regs_t* regs)
{
    uint8_t status = inb(KB_STATUS);
    if (status & 0x20u) {
        return; /* AUX byte (bit5=1) belongs to mouse IRQ12, leave it */
    }
    if (!(status & 0x01u)) {
        return; /* OBF empty: spurious IRQ1 */
    }
    uint8_t scancode = inb(KB_DATA);       /* consumes the 8042 byte        */
    char    ch;
    (void)regs;

    /* Raw hardware debug: 'K' on COM1 so we can confirm IRQ1 is firing. */
    serial_putc('K');

    if (scancode == 0xE0) {                /* extended prefix (arrows, ...)  */
        s_extended = 1;
        return;
    }
    if (s_extended) {                      /* non-extended key already done; */
        s_extended = 0;                    /* extended keys are ignored here  */
        return;
    }

    if (scancode & 0x80) {                 /* BREAK code = MAKE | 0x80        */
        if (scancode == 0xAA || scancode == 0xB6)
            s_shift = 0;                   /* shift released                  */
        return;
    }

    if (scancode == 0x2A || scancode == 0x36) {   /* Shift pressed           */
        s_shift = 1;
        return;
    }

    ch = s_shift ? s_scancode_shift_ascii[scancode]
                 : s_scancode_ascii[scancode];
    if (ch) {
        kbd_serial_log(scancode, ch);
        if (kernel_events_gui_mode()) {
            /* GUI mode: push to universal event queue, no VGA echo. */
            kernel_events_key_event(scancode, s_shift, 1);
        } else {
            /* Text mode: NO screen echo here.  The line editor is the single
             * writer of echoed glyphs to the screen (vga_putc -> fb_putc in
             * GOP text mode) AND to COM1, so a keystroke can never interleave
             * with command output or land on top of the "mop_8> " prompt.
             * The ISR only queues the byte for the shell and mirrors it into
             * the typed ring. */
            if (ch >= 0x20 && ch <= 0x7E) {    /* mirror printable bytes into the ring */
                s_typed[s_typed_len % KB_TYPED_RING] = ch;
                s_typed_len++;
            }
            /* Push the byte into the shell FIFO (Step 5.1).  The shell's
             * line_editor() echoes it to both sinks, handles Enter and owns
             * the backspace erase. */
            s_fifo[s_fifo_head] = ch;
            s_fifo_head = (s_fifo_head + 1u) % KB_FIFO_SIZE;
            if (s_fifo_head == s_fifo_tail)          /* full: drop the oldest    */
                s_fifo_tail = (s_fifo_tail + 1u) % KB_FIFO_SIZE;
        }
    }
}

void keyboard_init(void)
{
    keyboard_flush();                      /* clear queued boot bytes        */
    s_fifo_head = 0;                       /* empty shell FIFO               */
    s_fifo_tail = 0;
    outb(KB_CMD, PS2_CTRL_ENABLE_PORT1);   /* 0xAE: enable first PS/2 port   */
    irq_register_handler(1, keyboard_irq_handler);
    pic_unmask(1);                         /* unmask IRQ1 so keystrokes reach the CPU */
}
