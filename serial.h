#ifndef MOP_SERIAL_H
#define MOP_SERIAL_H

/* ----------------------------------------------------------------------------
 *  MOP OS - 16550 UART Serial driver, COM1 (Step 3.2)
 *
 *  serial_init() programs the classic NS16550A register block at legacy ISA
 *  port 0x3F8 (COM1) for 38400 baud, 8N1, with FIFOs enabled.  serial_putc /
 *  serial_puts are the low-level TX routines kprintf() duplicates VGA output
 *  to.  The UART is polled (no IRQ4 registered): the Flag-Full bits of the
 *  Line Status Register gate each transmission.
 * ------------------------------------------------------------------------- */

/* COM1 = 0x3F8 (standard PC serial port #1, fixed EISA/ISA address). */
#define SERIAL_COM1  0x3F8

/* 16550 register map, PORT offset base 0x3F8.  NOTE: the first two registers
 * are only reachable while DLAB (bit 7 of the LCR) is set - the baud-rate
 * divisor splits into DLL/DLM there. */
#define SER_TX_BUF   (SERIAL_COM1 + 0)   /* THR  : TX holding register       */
#define SER_RX_BUF   (SERIAL_COM1 + 0)   /* RBR  : RX buffer register (read) */
#define SER_DLL      (SERIAL_COM1 + 0)   /* baud divisor (low) when DLAB=1   */
#define SER_IER      (SERIAL_COM1 + 1)   /* interrupt enable register        */
#define SER_DLM      (SERIAL_COM1 + 1)   /* baud divisor (high) when DLAB=1  */
#define SER_FCR      (SERIAL_COM1 + 2)   /* FIFO control register            */
#define SER_LCR      (SERIAL_COM1 + 3)   /* line control register            */
#define SER_MCR      (SERIAL_COM1 + 4)   /* modem control register           */
#define SER_LSR      (SERIAL_COM1 + 5)   /* line status register             */

/* Line Status Register bits.  Bit 5 = TRANSMIT HOLDING REGISTER EMPTY: the
 * THR has swallowed the last byte and taken another - the poll target below.
 * Bit 0 = DATA READY: at least one received byte is sitting in the RX FIFO,
 * which is the gate for the shell's serial input path (serial_getc). */
#define SER_LSR_THRE 0x20                /* THR empty, safe to write next     */
#define SER_LSR_DR   0x01                /* data ready (RX), safe to read now */

/* Line Control Register: 0x80 = DLAB (Divisor Latch Access Bit) on, 0x03 =
 * 8 data bits + no parity + 1 stop bit.  Sent in that order in serial_init. */
#define SER_LCR_DLAB 0x80
#define SER_LCR_8N1  0x03

/* FIFO Control Register: 0xC7 = enable FIFOs, clear (flush) RX+TX, and set
 * the RX interrupt trigger at 14 bytes.  The trigger matters only if the
 * UART's interrupts were used - we keep IER == 0 and poll instead. */
#define SER_FCR_CFG  0xC7

/* Modem Control Register: 0x0B = DTR + RTS asserted (the PC knows the cable
 * is "ready", which most terminal emulators require) + OUT2 high so the
 * UART can drive IRQ4 at all. */
#define SER_MCR_CFG  0x0B

void serial_init(void);
void serial_putc(char c);
void serial_puts(const char* s);
void serial_print(const char* str);

/* Polling RX for the interactive shell (Step 5.1).  Returns one received byte
 * when the LSR Data-Ready flag is set, or -1 when the receive FIFO is empty.
 * The UART stays NMI/IRQ-free (IER == 0), so the caller must drain fast and
 * often - the 16550 RX FIFO triggers at 14 bytes - which the shell loop's
 * drain-while-available polling does naturally. */
int serial_getc(void);

#endif /* MOP_SERIAL_H */