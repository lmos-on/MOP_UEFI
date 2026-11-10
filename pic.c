#include <stdint.h>
#include "pic.h"

#define PIC1_CMD  0x20
#define PIC1_DATA 0x21
#define PIC2_CMD  0xA0
#define PIC2_DATA 0xA1

#define PIC_ICW1_INIT      0x11   /* ICW4 needed + cascade mode             */
#define PIC_ICW4_8086      0x01   /* 8086/88 mode (not 8080)                */

/* Singleton: switches the PIC to the chosen vector offsets. */
static int pic_initialized;
static uint8_t pic1_imr_saved;
static uint8_t pic2_imr_saved;

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" :: "a"(val), "Nd"(port));
}

void pic_remap(uint8_t master_offset, uint8_t slave_offset)
{
    /* Stash current masks so pic_mask_all() restores them instead of nuking
     * a device BIOS left armed. */
    __asm__ volatile ("inb %1, %0" : "=a"(pic1_imr_saved) : "Nd"(PIC1_DATA));
    __asm__ volatile ("inb %1, %0" : "=a"(pic2_imr_saved) : "Nd"(PIC2_DATA));
    pic_initialized = 1;

    /* ICW1: begin init sequence. */
    outb(PIC1_CMD, PIC_ICW1_INIT);
    outb(PIC2_CMD, PIC_ICW1_INIT);
    /* ICW2: vector base offsets. */
    outb(PIC1_DATA, master_offset);
    outb(PIC2_DATA, slave_offset);
    /* ICW3: cascade wiring - slave attached to master IR2. */
    outb(PIC1_DATA, 0x04);   /* bitmask: IR2 has a slave                  */
    outb(PIC2_DATA, 0x02);   /* slave cascade id = 2                     */
    /* ICW4: 8086 mode. */
    outb(PIC1_DATA, PIC_ICW4_8086);
    outb(PIC2_DATA, PIC_ICW4_8086);
}

void pic_mask_all(void)
{
    outb(PIC1_DATA, 0xFF);
    outb(PIC2_DATA, 0xFF);
}

/* Flip a single IRQ line's bit in the correct IMR (Interrupt Mask Register):
 * IRQ 0-7  -> master PIC at port 0x21,   IRQ 8-15 -> slave PIC at port 0xA1.
 * The IMR is one bit per IRQ; bit = 1 MASKS (silences) that line, bit = 0 lets
 * it through to the CPU's INTR.  Reading then writing the port keeps every
 * other line's mask untouched (read-modify-write). */
static void pic_set_mask(uint8_t irq, int masked)
{
    uint16_t port;
    uint8_t  bit;
    uint8_t  imr;
    uint8_t  master_imr;

    if (!pic_initialized || irq >= 16)
        return;

    if (irq < 8) {
        port = PIC1_DATA;
        bit  = (uint8_t)(1u << irq);
    } else {
        port = PIC2_DATA;
        bit  = (uint8_t)(1u << (irq - 8));
    }

    __asm__ volatile ("inb %1, %0" : "=a"(imr) : "Nd"(port));
    imr = (uint8_t)(masked ? (imr | bit) : (imr & (uint8_t)~bit));
    outb(port, imr);

    /* Slave IRQs can reach the CPU only through the master's IRQ2 cascade. */
    if (irq >= 8 && !masked) {
        __asm__ volatile ("inb %1, %0" : "=a"(master_imr) : "Nd"(PIC1_DATA));
        master_imr &= (uint8_t)~(1u << 2);
        outb(PIC1_DATA, master_imr);
    }
}

void pic_mask(uint8_t irq)
{
    pic_set_mask(irq, 1);
}

void pic_unmask(uint8_t irq)
{
    pic_set_mask(irq, 0);
}