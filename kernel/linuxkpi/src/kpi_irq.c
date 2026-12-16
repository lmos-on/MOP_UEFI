/* Linux request_irq() bridge.
 *
 * Constraint [ص8]: no new IRQ controller.  We do NOT touch the PIC/LAPIC or
 * call irq_install_vector() here - irq_init() already installed the IDT stubs
 * with that API.  request_irq() registers one C dispatcher per line through
 * the existing irq_register_handler() core instead, so no assembly trampoline
 * is needed.
 *
 * root irq.h is deliberately not included: its `irq_handler_t` typedef would
 * collide with Linux's `irq_handler_t` from linux/interrupt.h.  The register
 * snapshot below mirrors irq_regs_t (15 GPRs + irq at +0x78) exactly.
 */
#include "kpi_api.h"
#include "linux/interrupt.h"
#include "linux/errno.h"
#include "pic.h"

typedef struct { uint64_t gpr[15]; uint64_t irq; } kpi_irq_regs_t;
extern void irq_register_handler(uint8_t irq, void (*handler)(kpi_irq_regs_t *));

typedef struct {
    irq_handler_t handler;
    void *dev_id;
    unsigned long flags;
} kpi_irq_slot_t;

static kpi_irq_slot_t g_kpi_irq[16];

static void kpi_irq_dispatch(kpi_irq_regs_t *regs)
{
    unsigned int irq;
    if (!regs) return;
    irq = (unsigned int)regs->irq;
    if (irq >= 16u || !g_kpi_irq[irq].handler) return;
    (void)g_kpi_irq[irq].handler((int)irq, g_kpi_irq[irq].dev_id);
}

int kpi_request_irq(unsigned int irq, irq_handler_t handler,
                    unsigned long flags, const char *name, void *dev_id)
{
    (void)name;
    if (irq >= 16u || !handler) return -EINVAL;
    if (g_kpi_irq[irq].handler &&
        !(flags & IRQF_SHARED) && !(g_kpi_irq[irq].flags & IRQF_SHARED))
        return -EBUSY;
    g_kpi_irq[irq].handler = handler;
    g_kpi_irq[irq].dev_id  = dev_id;
    g_kpi_irq[irq].flags   = flags;
    irq_register_handler((uint8_t)irq, kpi_irq_dispatch);
    return 0;
}

void kpi_free_irq(unsigned int irq, void *dev_id)
{
    if (irq >= 16u) return;
    if (dev_id && g_kpi_irq[irq].dev_id != dev_id) return;
    g_kpi_irq[irq].handler = (irq_handler_t)0;
    g_kpi_irq[irq].dev_id  = (void *)0;
    g_kpi_irq[irq].flags   = 0;
    irq_register_handler((uint8_t)irq, 0);
}

void kpi_enable_irq(unsigned int irq)  { if (irq < 16u) pic_unmask((uint8_t)irq); }
void kpi_disable_irq(unsigned int irq) { if (irq < 16u) pic_mask((uint8_t)irq); }
