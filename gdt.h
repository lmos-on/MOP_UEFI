#ifndef MOP_GDT_H
#define MOP_GDT_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Runtime GDT (Step 4.2 : Ring 3 + Syscall infrastructure)
 *
 *  The bootstrap GDT (uefi_boot.zig) only exists to escape UEFI boot services:
 *  NULL + 32-bit code + data + the 64-bit code selector used by the final far
 *  jump.  Once the C kernel is alive it installs its OWN GDT (gdt.c) that
 *  expands that minimum into the full privilege ring model:
 *
 *    index 0 : NULL (mandatory)
 *    index 1 : KERNEL 64-bit code,  DPL 0           selector 0x08
 *    index 2 : KERNEL data,         DPL 0           selector 0x10
 *    index 3 : USER   64-bit code,  DPL 3  (0x18|3) selector 0x1B
 *    index 4 : USER data,           DPL 3  (0x20|3) selector 0x23
 *    idx  5/6 : 16-byte TSS descriptor               selector 0x28
 *
 *  WHY THESE EXACT INDICES (a hard architectural constraint):
 *  SYSCALL / SYSRET derive selectors purely from IA32_STAR:
 *    SYSCALL: CS = STAR[47:32]&~3         (kernel code), SS = CS + 8 (data)
 *    SYSRET : CS = STAR[63:48]|3          (user code),    SS = CS + 8 (data)
 *  To get the required USER selectors 0x1B / 0x23 out of SYSRET the user
 *  code descriptor MUST live at index 3 and user data at index 4, so
 *  STAR[63:48] = 0x18.  SYSCALL's kernel CS is the independent field
 *  STAR[47:32] = 0x08 (this kernel's code64 descriptor).
 * ------------------------------------------------------------------------- */

#define GDT_KCODE64   0x08    /* index 1 : kernel 64-bit code, DPL 0         */
#define GDT_KDATA     0x10    /* index 2 : kernel data,        DPL 0         */
#define GDT_UCODE64   0x1B    /* index 3 : user 64-bit code,   DPL 3         */
#define GDT_UDATA     0x23    /* index 4 : user data,          DPL 3         */
#define GDT_TSS       0x28    /* index 5 : available 64-bit TSS descriptor   */

/* Bases stamped into IA32_STAR (see above). */
#define USER_CS_BASE  0x18    /* STAR[63:48] -> SYSRET CS 0x1B, SS 0x23       */
#define KERN_CS_BASE  0x08    /* STAR[47:32] -> SYSCALL CS 0x08, SS 0x10      */

/* IA-32e TSS is a 104-byte packed structure whose byte layout is FIXED by the
 * SDM (Vol.3 3.4.5 / 8.7.2).  RSP0 at byte offset 4 is the ONLY field this
 * kernel uses: it is where the CPU pushes an interrupt frame when user code
 * (CPL 3) is interrupted, and syscall_entry.asm re-targets its own stack to
 * the same value. */
typedef struct __attribute__((packed))
{
    uint32_t reserved0;       /* +0x00 always 0                                  */
    uint64_t rsp0;            /* +0x04 ring-0 stack for CPL3->CPL0 transitions   */
    uint64_t rsp1;            /* +0x0c unused (IST/SVC never used)               */
    uint64_t rsp2;            /* +0x14 unused                                    */
    uint64_t reserved1;       /* +0x1c                                           */
    uint64_t ist[7];          /* +0x24 interrupt-stack-table slots (all 0)       */
    uint64_t reserved2;       /* +0x5c                                           */
    uint16_t reserved3;       /* +0x64                                           */
    uint16_t iomap_base;      /* +0x66 0xFFFF = no I/O permission map (all #GP)  */
} tss64_t;

/* The live TSS (defined in gdt.c, exported so syscall_entry.asm can read
 * RSP0; the GDT descriptor's base is wired to its address by gdt_install). */
extern tss64_t sys_tss;

/* Install the runtime GDT (lgdt + segment reload + far-return to the new
 * kernel CS + LTR + rewrite every IDT gate selector 0x18 -> 0x08).  Must be
 * called with interrupts enabled; restores the caller's IF afterwards. */
void gdt_install(void);

#endif /* MOP_GDT_H */