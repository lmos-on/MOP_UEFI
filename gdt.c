#include <stdint.h>
#include "gdt.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Runtime GDT installation (Step 4.2)
 *
 *  Segments layout lives in gdt.h; this file only assembles the raw
 *  descriptor bytes and performs the (careful) live switch:
 *
 *    1. write the descriptor set into a C array,
 *    2. LGDT it,
 *    3. reload DS/ES/FS/GS/SS with the new kernel data selector,
 *    4. reload CS to the new kernel 64-bit code selector with a FAR RETURN
 *       (a plain `mov cs` is impossible - only far control transfer reloads
 *       CS).  RCX is NOT usable here, so the classic 2-push + LRETQ works:
 *       push selector, push next-rip, lretq pops RIP then the selector.
 *       This is vital: after LGDT the OLD cached CS (0x18, the boot GDT's
 *       code64) would otherwise silently refer to what is NOW the USER code
 *       segment, breaking the very next interrupt that re-reads it.
 *    5. LTR the new TSS - required before any CPL3->CPL0 interrupt, because
 *       the CPU only switches stacks from a *loaded* TSS (RSP0).
 *    6. patch EVERY IDT gate selector from 0x18 (boot layout) to 0x08 (this
 *       GDT's kernel code) - otherwise the first IRQ/exception would vector
 *       into the user descriptor at index 3 and fault.
 * ------------------------------------------------------------------------- */

#define GDT_ENTRIES  7    /* qwords: [0..4]=segments, [5,6]=TSS descriptor    */

tss64_t sys_tss;

static uint64_t s_gdt[GDT_ENTRIES];

/* GDTR operand for LGDT: 16-bit size-minus-1 + 64-bit base. */
typedef struct __attribute__((packed))
{
    uint16_t limit;
    uint64_t base;
} gdtr_t;

static gdtr_t s_gdtr;

/* Encode an 8-byte code/data descriptor (Intel SDM Vol.3 3.4.5). */
static uint64_t seg_desc(uint32_t base, uint32_t limit,
                         uint8_t access, uint8_t flags)
{
    uint64_t d = 0;

    d |= (uint64_t)(limit & 0xFFFF);                          /* limit[15:0]   */
    d |= (uint64_t)(base  & 0xFFFF) << 16;                    /* base[15:0]    */
    d |= (uint64_t)((base >> 16) & 0xFF) << 32;               /* base[23:16]   */
    d |= (uint64_t)access << 40;                              /* access byte   */
    d |= (uint64_t)(((limit >> 16) & 0x0F) |                  /* limit[19:16]  */
                    ((uint64_t)(flags & 0x0F) << 4)) << 48;   /* + flags nib.  */
    d |= (uint64_t)((base >> 24) & 0xFF) << 56;               /* base[31:24]   */
    return d;
}

/* 64-bit TSS descriptor (16 bytes = 2 qwords, type 0x89 = available TSS). */
static uint64_t tss_desc_lo(uint64_t base, uint32_t limit)
{
    /* Access 0x89 = P=1, DPL=0, S=0 (system), type 0b01001 (available TSS). */
    return seg_desc((uint32_t)base, limit, 0x89, 0x00);
}

static void gdt_build_tss_desc(void)
{
    uint64_t base = (uint64_t)&sys_tss;
    uint32_t lim  = (uint32_t)sizeof(sys_tss) - 1;   /* 0x67 (104 bytes)    */

    s_gdt[5] = tss_desc_lo(base, lim);
    s_gdt[6] = base >> 32;                       /* bits 32..63 of the base  */
}

/* Rewrite the segment selector inside every 16-byte IDT gate so interrupt
 * delivery always uses THIS GDT's kernel code segment (0x08). */
static void idt_retarget_kernel_cs(void)
{
    gdtr_t idtr;
    uint8_t* gate;
    int i;

    __asm__ volatile ("sidt %0" : "=m"(idtr));

    gate = (uint8_t*)(uintptr_t)idtr.base;
    for (i = 0; i < 256; i++)
        *(uint16_t*)(gate + (uintptr_t)i * 16 + 2) = GDT_KCODE64;
}

void gdt_install(void)
{
    uint64_t rflags;

    /* ---- 1. descriptor table ------------------------------------------------- */
    s_gdt[0] = 0;                                          /* NULL             */
    s_gdt[1] = 0x00AF9A000000FFFFULL;  /* KCODE64 DPL0 : L=1 (long) 0x9A        */
    s_gdt[2] = 0x00CF92000000FFFFULL;  /* KDATA   DPL0 : D=1  0x92               */
    s_gdt[3] = 0x00A0FA000000FFFFULL;  /* UCODE64 DPL3 : L=1  0xFA (sel 0x1B)   */
    s_gdt[4] = 0x00CFF2000000FFFFULL;  /* UDATA   DPL3 :        0xF2 (sel 0x23) */
    gdt_build_tss_desc();

    s_gdtr.limit = (uint16_t)(GDT_ENTRIES * 8 - 1);
    s_gdtr.base  = (uint64_t)s_gdt;

    __asm__ volatile ("pushfq; popq %0" : "=r"(rflags));

    /* ---- 2+3+4+5 : LGDT, reload data segs, far-return to CS 0x08, LTR ------ */
    __asm__ volatile ("cli");                        /* nothing may interleave */
    __asm__ volatile ("lgdt %0" : : "m"(s_gdtr));

    __asm__ volatile (
        "movw $0x10, %%ax\n\t"                      /* new kernel data         */
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%ss\n\t"                       /* SS: flat ring0 data, RSP unchanged */
        "movw %%ax, %%fs\n\t"
        "movw %%ax, %%gs\n\t"
        "pushq $0x08\n\t"                           /* new kernel 64-bit code  */
        "leaq 11f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"                                 /* reload CS (RIP then CS) */
        "11:\n\t"
        "movw $0x28, %%ax\n\t"                      /* TSS selector            */
        "ltr %%ax\n\t"
        : : : "rax", "memory");

    /* ---- 6. all IDT gates now vector through the new kernel CS ------------ */
    idt_retarget_kernel_cs();

    /* Restore the caller's IF (kernel context had it set). */
    if (rflags & 0x200)
        __asm__ volatile ("sti");
}