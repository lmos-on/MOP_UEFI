#include <stdint.h>
#include "serial.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - 16550 UART COM1 driver : implementation (Step 3.2)
 *
 *  BAUD-RATE DIVISOR MATH (why 38400 baud == divisor 3):
 *
 *  A 16550 fed by the PC's standard 1.8432 MHz reference oscillator derives
 *  its symbol clock through an internal 16x divider - i.e. "115200 baud" is a
 *  magic constant that falls out of the chip, not a 9600/38400 coincidence:
 *
 *        baud        = 1.8432 MHz / 16 / divisor  =  115200 / divisor
 *        divisor     = 115200 / baud
 *
 *  For 38400 baud:
 *        divisor     = 115200 / 38400 = 3.0        (whole number, exact rate)
 *
 *  The divisor is a 16-bit latch split across DLL (low byte) and DLM (high
 *  byte).  Both are aliased on top of the normal THR/IER registers, so they
 *  are only writable with the DLAB bit (LCR bit 7) up:
 *
 *        serial_init step                port/register     value
 *        -------------------------------- ----------------- -----
 *        IER = 0  (no UART interrupts)   0x3F9 (IER, DLAB=0)  0x00
 *        LCR = 80 (DLAB on)              0x3FB (LCR)          0x80
 *        DLL = 3, DLM = 0                0x3F8/0x3F9 (with DLAB) 0x03/0x00
 *        LCR = 03 (8N1, DLAB off)        0x3FB (LCR)          0x03
 *        FCR = C7 (FIFO on, 14-byte trig) 0x3FA (FCR)         0xC7
 *        MCR = 0B (DTR|RTS|OUT2)         0x3FC (MCR)          0x0B
 *
 *  After this, any write to THR (0x3F8) is shifted out at 38400 8N1; polling
 *  the LSR's THR-empty bit (bit 5) waits for the chip to take the byte.
 * ------------------------------------------------------------------------- */

/* Safe guard: if the UART were ever wedged (unplugged/emulated dead), the
 * THR poll would hang the whole kernel (kprintf runs with IRQs masked).  A
 * bounded spin lets the driver drop the byte instead of freezing forever. */
#define SERIAL_PUT_TIMEOUT  1000000u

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

void serial_init(void)
{
    outb(SER_IER, 0x00);                 /* 1) no IRQ4 - pure polling driver   */

    outb(SER_LCR, SER_LCR_DLAB);         /* 2) raise DLAB to reach the latch   */
    outb(SER_DLL, 0x03);                 /*    divisor low  byte = 3           */
    outb(SER_DLM, 0x00);                 /*    divisor high byte = 0           */
    outb(SER_LCR, SER_LCR_8N1);          /* 3) 8N1, DLAB back down             */

    outb(SER_FCR, SER_FCR_CFG);          /* 4) FIFOs on, 14-byte RX trigger    */
    outb(SER_MCR, SER_MCR_CFG);          /* 5) DTR/RTS asserted + OUT2         */
}

/* Wait until the transmit holding register is empty, then write one byte. */
void serial_putc(char c)
{
    uint32_t guard = SERIAL_PUT_TIMEOUT;

    while (!(inb(SER_LSR) & SER_LSR_THRE)) {
        if (guard-- == 0)
            return;
    }

    outb(SER_TX_BUF, (uint8_t)c);
}

void serial_puts(const char* s)
{
    while (*s)
        serial_putc(*s++);
}

/* Write a NUL-terminated string to COM1 (port 0x3F8).  Thin wrapper around
 * serial_puts for use as a named debug checkpoint in kernel_main(). */
void serial_print(const char* str)
{
    serial_puts(str);
}

/* Polling RX: gate the read on the LSR Data-Ready bit so we never mis-read a
 * stale byte.  The FCR bit-7 (FIFO) setup means up to 14 bytes can queue; the
 * shell drains them one Reader per call until LSR.DR drops. */
int serial_getc(void)
{
    if (inb(SER_LSR) & SER_LSR_DR)
        return (int)(inb(SER_RX_BUF) & 0xFF);
    return -1;
}