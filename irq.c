#include <stdint.h>
#include <stddef.h>
#include "irq.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Hardware Interrupt dispatcher (Step 3.1)
 *
 *  8259A EOI SIGNALING (the "end of interrupt" handshake):
 *
 *  After a device's IRQ handler runs, the PIC must be told the interrupt has
 *  been serviced or it will not re-assert the processor's INTR line.  The EOI
 *  is an OUT of 0x20 to the PIC's command port (0x20 master / 0xA0 slave).
 *
 *      IRQ 0-7   (master)  :  outb(0x20, 0x20)          - one command
 *      IRQ 8-15  (slave)   :  outb(0xA0, 0x20) THEN     - EOI the slave
 *                             outb(0x20, 0x20)          - EOI the master too
 *
 *  The slave rides INTA through the master's IR2 line, so it needs BOTH EOIs;
 *  finishing the slave first avoids a window where a second slave IRQ grabs
 *  the cascade before the master releases it.  Doing EOI unconditionally also
 *  recovers from SPURIOUS/unregistered IRQs instead of wedging the PIC.
 *
 *  PIT FREQUENCY DIVISOR MATH (see pit.c for the full text):
 *  The 8254 Channel-0 clock is 1.1931818 MHz; writing (1193182 / Hz) as a
 *  16-bit latch to port 0x40 makes the counter reload to that divider each
 *  cycle, producing one IRQ0 every divisor ticks of the base clock.
 * ------------------------------------------------------------------------- */

#define IRQ_COUNT         16
#define IRQ_VECTOR_BASE   32    /* IDT vectors 32..47 (PIC remapped 0x20/0x28) */
#define IDT_GATE_ATTR     0x8E  /* P=1 DPL=00, 64-bit INTERRUPT gate (clears IF) */
#define KERNEL_CODE_SEL   0x0018

#define PIC1_CMD          0x20  /* master PIC command port                     */
#define PIC2_CMD          0xA0  /* slave  PIC command port                     */
#define PIC_EOI           0x20  /* EOI literal written to the command port     */

/* The address of the 16-byte-strided stub block (see irq_stubs.asm). */
extern char irq_stubs_base[];

/* Dynamic handler table: one slot per IRQ line (0..15). */
static irq_handler_t s_handlers[IRQ_COUNT];

/* ------------------------------------------------------------------------- */
/*  IDT gate patching                                                         */
/* ------------------------------------------------------------------------- */

/* The 10-byte IDT register, captured with SIDT so we never hardcode where the
 * Step 1.5 bootstrap put the table (known: IDT_BASE = 0x5000). */
typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) idtr_t;

static idtr_t s_idtr;

static inline void idt_install_gate(uint64_t idt_base, uint16_t vector,
                                    uint64_t handler)
{
    /* Layout of a 64-bit IDT gate (16 bytes), byte-matched to uefi_boot.zig:
     *   +0..+1  offset[15:0]    +6..+7  offset[31:16]
     *   +2..+3  selector        +8..+11 offset[63:32]
     *   +4      IST (0 = use current RSP)
     *   +5      type/attr (0x8E = present/DPL0/interrupt gate)
     *   +12..+15 reserved */
    volatile uint8_t* g = (volatile uint8_t*)(idt_base + (uint64_t)vector * 16);

    g[0]  = (uint8_t)((handler >>  0) & 0xFF);
    g[1]  = (uint8_t)((handler >>  8) & 0xFF);
    g[2]  = (uint8_t)((KERNEL_CODE_SEL >> 0) & 0xFF);
    g[3]  = (uint8_t)((KERNEL_CODE_SEL >> 8) & 0xFF);
    g[4]  = 0;                       /* IST = 0 */
    g[5]  = IDT_GATE_ATTR;
    g[6]  = (uint8_t)((handler >> 16) & 0xFF);
    g[7]  = (uint8_t)((handler >> 24) & 0xFF);
    g[8]  = (uint8_t)((handler >> 32) & 0xFF);
    g[9]  = (uint8_t)((handler >> 40) & 0xFF);
    g[10] = (uint8_t)((handler >> 48) & 0xFF);
    g[11] = (uint8_t)((handler >> 56) & 0xFF);
    g[12] = g[13] = g[14] = g[15] = 0;
}

/* ------------------------------------------------------------------------- */
/*  Public API                                                                */
/* ------------------------------------------------------------------------- */

void irq_init(void)
{
    idtr_t  idtr;
    unsigned i;

    __asm__ volatile ("sidt %0" : "=m"(idtr));
    s_idtr = idtr;

    /* Each vector 32..47 owns stub[j] = irq_stubs_base + 16*j (16-byte stride),
     * so a single base symbol covers all 16 gates. */
    for (i = 0; i < IRQ_COUNT; i++)
        idt_install_gate(idtr.base, (uint16_t)(IRQ_VECTOR_BASE + i),
                         (uint64_t)irq_stubs_base + (uint64_t)i * 16);
}

void irq_load_idt(void)
{
    __asm__ volatile ("lidt %0" :: "m"(s_idtr) : "memory");
}

/* Step 10.2: retarget one IDT vector at an arbitrary asm entry point
 * (LAPIC timer 0xE0 -> lapic_timer_stub). The shared IDT lives at 0x5000 on
 * every CPU; selectors stay 0x08 so all per-CPU GDT copies accept it.
 *
 * NOTE the selector: idt_install_gate() above stamps KERNEL_CODE_SEL (0x18),
 * which is correct only for the BOOT GDT era (irq_init runs before
 * gdt_install retargets everything to 0x08). This installer runs strictly
 * post-gdt_install, so it stamps 0x08 directly - 0x18 would name the USER
 * code segment in the runtime GDTs and #GP on delivery. */
void irq_install_vector(uint16_t vector, uint64_t handler)
{
    idtr_t idtr;
    volatile uint8_t* g;

    if (vector >= 256)
        return;
    __asm__ volatile ("sidt %0" : "=m"(idtr));
    g = (volatile uint8_t*)(idtr.base + (uint64_t)vector * 16);
    g[0]  = (uint8_t)((handler >>  0) & 0xFF);
    g[1]  = (uint8_t)((handler >>  8) & 0xFF);
    g[2]  = 0x08;
    g[3]  = 0x00;
    g[4]  = 0;
    g[5]  = IDT_GATE_ATTR;
    g[6]  = (uint8_t)((handler >> 16) & 0xFF);
    g[7]  = (uint8_t)((handler >> 24) & 0xFF);
    g[8]  = (uint8_t)((handler >> 32) & 0xFF);
    g[9]  = (uint8_t)((handler >> 40) & 0xFF);
    g[10] = (uint8_t)((handler >> 48) & 0xFF);
    g[11] = (uint8_t)((handler >> 56) & 0xFF);
    g[12] = g[13] = g[14] = g[15] = 0;
}

void irq_register_handler(uint8_t irq, irq_handler_t handler)
{
    if (irq < IRQ_COUNT)
        s_handlers[irq] = handler;
}

/* Every IRQ funnels here from irq_common_stub (IF already cleared by the CPU).
 * The 8259A is acknowledged FIRST, then the registered callback runs.
 *
 * EOI-before-dispatch is not just cosmetic: since Step 3.2 a handler may
 * PREEMPT it's own task (pit_tick_handler -> schedule() -> context switch) and
 * not return until the switched-away task is re-selected much later.  If the
 * EOI sat in the tail after the handler, the in-service bit for that IRQ line
 * would stay latched across every such switch and the PIC would swallow all
 * further pulses of that IRQ - a silent one-shot freeze (observed: ticks stop
 * the moment the first worker gets scheduled).  A task switch can only happen
 * off the handler, and the gate already ran with IF=0, so no IRQ can be
 * delivered in the EOI->handler window (no re-entrancy). */
void irq_common_handler(irq_regs_t* regs)
{
    uint8_t      irq = (uint8_t)(regs->irq & 0x0F);
    irq_handler_t h  = (irq < IRQ_COUNT) ? s_handlers[irq] : NULL;

    /* EOI - see the header comment for the master/slave ordering. */
    if (irq >= 8)
        __asm__ volatile ("outb %0, %1" :: "a"((uint8_t)PIC_EOI), "Nd"(PIC2_CMD));
    __asm__ volatile ("outb %0, %1" :: "a"((uint8_t)PIC_EOI), "Nd"(PIC1_CMD));

    if (h)
        h(regs);
}