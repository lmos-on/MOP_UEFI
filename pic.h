#ifndef MOP_PIC_H
#define MOP_PIC_H

/* ----------------------------------------------------------------------------
 *  MOP OS - 8259A Programmable Interrupt Controller (Step 2.4)
 *
 *  WHY THIS MUST RUN BEFORE ANY THREAD RUNS (i.e. before the first
 *  cpu_switch_context popfq sets IF):
 *
 *  On power-on Intel maps the master PIC IRQ lines onto vectors 8..15 - the
 *  SAME slots as the CPU exceptions. Our IDT (step 1.5) installs exception
 *  handlers there, so the moment IF is enabled and the PIT fires IRQ0, the
 *  CPU delivers vector 8 = our Double Fault handler -> instant panic. SeaBIOS
 *  leaves the IMR (irq mask register) in an indeterminate state, so whether
 *  this actually crashes depends on boot timing (observed intermittently).
 *
 *  pic_remap(0x20, 0x28) moves the master to 0x20..0x27 and the slave to
 *  0x28..0x2F (the canonical offsets kept free by software), above every
 *  exception vector. pic_mask_all() then sets IMR = 0xFF on both PICs until a
 *  device driver actually claims an IRQ - masking everything keeps stray
 *  hardware IRQs out of kernel memory in the meantime.
 * ------------------------------------------------------------------------- */

void pic_remap(uint8_t master_offset, uint8_t slave_offset);
void pic_mask_all(void);
void pic_mask(uint8_t irq);
void pic_unmask(uint8_t irq);

#endif /* MOP_PIC_H */