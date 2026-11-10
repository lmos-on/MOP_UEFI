#ifndef MOP_IRQ_H
#define MOP_IRQ_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Hardware Interrupt (IRQ) framework (Step 3.1)
 *
 *  irq_init() overwrites IDT vectors 32..47 with the 16 IRQ stub gates built
 *  in irq_stubs.asm (IRQ 0-15, PIC remapped to 0x20/0x28 in Step 2.4).  A
 *  device driver calls irq_register_handler(irq, fn) to claim a line; every
 *  IRQ funnels through irq_common_handler, which calls the registered callback
 *  and then sends the End-Of-Interrupt command(s) to the 8259A PICs.
 * ------------------------------------------------------------------------- */

/* The GPR snapshot irq_common_stub (irq_stubs.asm) builds before calling C.
 * Layout MUST mirror the push order there: R15 at +0 ... RAX at +112, then the
 * irq number this gate belongs to at +120 (offset 15*8). */
typedef struct {
    uint64_t r15;   /* +0x00 */
    uint64_t r14;   /* +0x08 */
    uint64_t r13;   /* +0x10 */
    uint64_t r12;   /* +0x18 */
    uint64_t r11;   /* +0x20 */
    uint64_t r10;   /* +0x28 */
    uint64_t r9;    /* +0x30 */
    uint64_t r8;    /* +0x38 */
    uint64_t rbp;   /* +0x40 */
    uint64_t rdi;   /* +0x48 */
    uint64_t rsi;   /* +0x50 */
    uint64_t rdx;   /* +0x58 */
    uint64_t rcx;   /* +0x60 */
    uint64_t rbx;   /* +0x68 */
    uint64_t rax;   /* +0x70 */
    uint64_t irq;   /* +0x78  IRQ number 0..15 pushed by the stub */
} irq_regs_t;

/* One IRQ callback: receives the saved register context of the interrupted
 * code (regs->irq identifies the line). Runs with IF CLEARED (interrupt gate). */
typedef void (*irq_handler_t)(irq_regs_t* regs);

/* RFLAGS bit 9: Interrupt Flag. */
#define RFLAGS_IF   0x200ULL

/* Nesting-safe interrupt guard: irq_save() snapshots RFLAGS and clears IF;
 * irq_restore() re-enables ONLY if IF was set on entry.  Plain cli/sti pairs
 * corrupt callers that already run with IF clear (notably syscall dispatch,
 * which the CPU enters with IF=0 via SFMASK) - always prefer this pair. */
static inline uint64_t irq_save(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags)
{
    if (flags & RFLAGS_IF)
        __asm__ volatile ("sti" ::: "memory");
}

/* Install IDT gates 32..47 pointing at the assembly IRQ stubs. idempotent. */
void irq_init(void);

/* Load the shared IDT on a secondary CPU after its GDT is installed. */
void irq_load_idt(void);

/* Step 10.2: point any IDT vector (e.g. 0xE0 LAPIC timer) at an asm handler.
 * Same 16-byte gate layout (0x08 kernel code, 0x8E interrupt gate). */
void irq_install_vector(uint16_t vector, uint64_t handler);

/* Claim an IRQ line (0..15). A NULL handler silently removes the registration;
 * an unregistered IRQ is still acknowledged (EOI) and ignored. */
void irq_register_handler(uint8_t irq, irq_handler_t handler);

/* C entry the assembly common stub calls (defined here, not for drivers). */
void irq_common_handler(irq_regs_t* regs);

#endif /* MOP_IRQ_H */