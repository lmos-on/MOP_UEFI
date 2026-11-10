; ============================================================================
;  MOP OS - Hardware IRQ Stubs & Common Save/Restore (Step 3.1)
;  File : irq_stubs.asm  (assembled with nasm -f elf64, linked into the kernel
;   .text at 0x100000+, so irq_init() can read the stub addresses via the
;   exported irq_stubs_base symbol + vector*16 stride).
;
;  IRQ -> VECTOR MAPPING
;  The 8259A PICs were remapped (pic_remap in 2.4) to:
;     master PIC -> vectors 0x20..0x27   (IRQ 0-7  ->  IDT vectors 32-39)
;     slave  PIC -> vectors 0x28..0x2F   (IRQ 8-15 ->  IDT vectors 40-47)
;  So this file provides IDT vectors 32..47 = IRQ 0..15.  IRQ0 is the PIT
;  (timer), IRQ1 is the PS/2 keyboard, the rest are silent until unmasked and
;  a handler is registered.
;
;  FRAME LAYOUT (what irq_common_stub hands irq_common_handler, a C func):
;    Same-privilege IRQ delivery leaves [RIP][CS][RFLAGS] at the top of the
;    stack; a privilege change additionally saves the old RSP and SS below it.
;    Then this file pushes, top-to-bottom:
;       stub : irq number (0..15)              <-  +120
;       common: r15 r14 r13 r12 r11 r10 r9 r8  <-  +0..+56
;               rbp rdi rsi rdx rcx rbx rax    <-  +64..+112
;    At the C call, RDI points at a struct irq_regs_t whose field `irq` is
;    the LAST (top) qword (offset +120). The interrupted code's
;    RFLAGS/CS/RIP remain below it and are restored by IRETQ.
; ============================================================================

BITS 64
section .text

extern irq_common_handler        ; defined in irq.c

; ----------------------------------------------------------------------------
;  The 16 IRQ stubs, one per IRQ line (0..15).  Each occupies EXACTLY 16 bytes
;  (2-byte `push imm8` + 5-byte `jmp rel32`, padded with NOPs) so irq_init()
;  computes stub[j] = irq_stubs_base + j*16 without a jump table.
; ----------------------------------------------------------------------------
%macro IRQ_STUB 1                ; %1 = IRQ number 0..15
    push qword %1                ; tag this gate with its IRQ number
    jmp  irq_common_stub         ; fall into the shared save/restore path
    align 16, db 0x90            ; fixed 16-byte stride (see comment above)
%endmacro

    global irq_stubs_base
    align 16, db 0x90
irq_stubs_base:
    IRQ_STUB 0                   ; IRQ0  PIT timer        (IDT vector 32)
    IRQ_STUB 1                   ; IRQ1  PS/2 keyboard    (IDT vector 33)
    IRQ_STUB 2                   ; IRQ2  cascade to slave (IDT vector 34)
    IRQ_STUB 3                   ; IRQ3  COM2/serial      (IDT vector 35)
    IRQ_STUB 4                   ; IRQ4  COM1/serial      (IDT vector 36)
    IRQ_STUB 5                   ; IRQ5  LPT2             (IDT vector 37)
    IRQ_STUB 6                   ; IRQ6  floppy           (IDT vector 38)
    IRQ_STUB 7                   ; IRQ7  LPT1             (IDT vector 39)
    IRQ_STUB 8                   ; IRQ8  RTC              (IDT vector 40)
    IRQ_STUB 9                   ; IRQ9  free             (IDT vector 41)
    IRQ_STUB 10                  ; IRQ10 free             (IDT vector 42)
    IRQ_STUB 11                  ; IRQ11 free             (IDT vector 43)
    IRQ_STUB 12                  ; IRQ12 PS/2 mouse       (IDT vector 44)
    IRQ_STUB 13                  ; IRQ13 x87 FPU          (IDT vector 45)
    IRQ_STUB 14                  ; IRQ14 IDE/AHCI         (IDT vector 46)
    IRQ_STUB 15                  ; IRQ15 IDE/AHCI         (IDT vector 47)

; ============================================================================
;  irq_common_stub - shared entry for every IRQ:
;    1. save the full SysV 64-bit GPR context (15 GP regs, order below),
;    2. hand irq.c a struct irq_regs_t* in RDI and let it dispatch + EOI,
;    3. restore everything in reverse and return with IRETQ.
;  The interrupt gate (attr 0x8E, installed by irq_init) cleared IF on entry,
;  so NESTED IRQs cannot disturb this frame; IRETQ gives IF back.
; ============================================================================
irq_common_stub:
    ; A user-mode IRQ arrives with the user GS base active. Normalize GS to
    ; the per-CPU kernel block before a scheduler switch can resume a kernel
    ; syscall continuation on another task's stack.
    test qword [rsp + 16], 3      ; IRQ number, hardware RIP, then hardware CS
    jz   .gs_ready
    swapgs
.gs_ready:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov  rbp, rsp                ; Keep the frame address across the C call.
    and  rsp, -16                ; SysV ABI: align RSP before CALL.
    mov  rdi, rbp                ; RDI = &struct irq_regs_t (irq at +120)
    cld                          ; C ABI requires DF clear; IRETQ restores it.
    call irq_common_handler      ; dispatch registered handler + send EOIs
    mov  rsp, rbp                ; Discard alignment padding and C call frame.
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  r11
    pop  r10
    pop  r9
    pop  r8
    pop  rbp
    pop  rdi
    pop  rsi
    pop  rdx
    pop  rcx
    pop  rbx
    pop  rax
    add  rsp, 8                  ; discard the irq-number qword this stub pushed
    test qword [rsp + 8], 3      ; restore user GS only when returning to CPL3
    jz   .iret
    swapgs
.iret:
    iretq                        ; Restore RIP/CS/RFLAGS (+ old RSP/SS on CPL change)

; ============================================================================
;  Step 10.2 SMP additions (same section, outside the 16-byte stride block).
; ============================================================================

; ----------------------------------------------------------------------------
;  smp_ap_load - void smp_ap_load(uint64_t gdt_phys).  Runs on an AP that is
;  still addressed by the trampoline's throwaway GDT: installs the per-CPU
;  GDT copy (RDI = its physical base; VA == phys, identity-mapped BSS),
;  far-jumps to reload CS = 0x08 (same selector value as the BSP's GDT),
;  reloads the data segments and loads TR with the per-CPU TSS (0x28).
;  Caller's RSP (trampoline PMM stack) is preserved throughout.
; ----------------------------------------------------------------------------
    global smp_ap_load
smp_ap_load:
    sub  rsp, 16
    mov  word [rsp], 7*8-1       ; GDTR limit: 7 qwords
    mov  [rsp+2], rdi            ; GDTR base: this CPU's GDT copy
    lgdt [rsp]
    add  rsp, 16
    push qword 0x08              ; new kernel 64-bit code (same value, new GDT)
    lea  rax, [rel smp_ap_load_csok]
    push rax
    o64 retf                     ; reload CS (RIP then CS)
smp_ap_load_csok:
    mov  ax, 0x10                ; new kernel data
    mov  ds, ax
    mov  es, ax
    mov  ss, ax
    mov  fs, ax
    mov  gs, ax
    mov  ax, 0x28                ; per-CPU TSS
    ltr  ax
    ret

; ----------------------------------------------------------------------------
;  lapic_timer_stub - IDT vector 0xE0 entry for Local APIC timer interrupts.
;  Same 15-GPR frame as irq_common_stub (plus a dummy tag qword so the layout
;  matches irq_regs_t) but EOI is the LAPIC's job (lapic_timer_handler writes
;  0xB0) - the 8259A is never involved, so irq_common_handler is NOT used.
; ----------------------------------------------------------------------------
    global lapic_timer_stub
    extern lapic_timer_handler
lapic_timer_stub:
    ; A user-mode interrupt arrives with the user GS base active.
    test qword [rsp + 8], 3      ; Hardware frame is [RIP][CS] here.
    jz   .lapic_gs_ready
    swapgs
.lapic_gs_ready:
    push qword 0xE0              ; dummy tag (frame-compatible, ignored)
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov  rbp, rsp                ; Keep the frame address across the C call.
    and  rsp, -16                ; SysV ABI: align RSP before CALL.
    mov  rdi, rbp                ; RDI = frame (handler ignores it)
    cld                          ; C ABI requires DF clear; IRETQ restores it.
    call lapic_timer_handler     ; tick + LAPIC EOI + schedule()
    mov  rsp, rbp
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  r11
    pop  r10
    pop  r9
    pop  r8
    pop  rbp
    pop  rdi
    pop  rsi
    pop  rdx
    pop  rcx
    pop  rbx
    pop  rax
    add  rsp, 8                  ; discard the dummy tag
    test qword [rsp + 8], 3      ; Restore user GS only when returning to CPL3.
    jz   .lapic_iret
    swapgs
.lapic_iret:
    iretq