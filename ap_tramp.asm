; ============================================================================
;  MOP OS - AP trampoline (Step 10.1 SMP)
;  Assemble: nasm -f elf64 ap_tramp.asm -o ap_tramp.o
;
;  The kernel copies [ap_tramp_start, ap_tramp_end) to TRAMP_BASE (0x7000)
;  and issues SIPI with vector 0x70, so the AP begins in 16-bit real mode
;  at exactly TRAMP_BASE. The blob is fully position-fixed: every absolute
;  address is TRAMP_BASE + (label - ap_tramp_start), and the GDT/GDTR live
;  inside the blob, so no runtime patching is needed. The BSP writes the
;  per-AP stack top and the 64-bit C entry address into the two qwords
;  (offsets exported as absolute symbols) before each SIPI; APs are woken
;  strictly sequentially, so the shared qwords never race.
;
;  Path: real16 -> CR4.PAE -> CR3=0x1000 (bootstrap PML4, identity 0..1GiB)
;        -> EFER.LME -> CR0.PG|PE -> far jmp to 32-bit code -> far jmp to
;        64-bit code -> RSP = stack_qw -> RAX = entry_qw -> jmp rax.
; ============================================================================

%define TRAMP_BASE 0x7000

BITS 16
section .aptramp progbits alloc exec

global ap_tramp_start
global ap_tramp_end
global ap_tramp_stack_off
global ap_tramp_entry_off

ap_tramp_start:
    cli
    xor ax, ax
    mov ds, ax
    ; GDTR lives inside this blob at a fixed offset: address it through BX
    ; (register-indirect `[bx]` emits NO relocation; a direct `[gdtr_abs]`
    ; disp16 would need a 16-bit absolute relocation the linker cannot
    ; satisfy once .aptramp sits at 0x100000+ in the kernel image).
    mov bx, TRAMP_BASE + (gdtr_abs - ap_tramp_start)
    lgdt [bx]                       ; 6-byte image, base fixed at assembly

    mov eax, cr4                    ; PAE on (long-mode prerequisite)
    or eax, 0x20
    mov cr4, eax

    mov eax, 0x1000                 ; bootstrap PML4 (identity 0..1 GiB)
    mov cr3, eax

    mov ecx, 0xC0000080             ; EFER.LME (MSR works in real mode, CPL0)
    rdmsr
    or eax, 0x100
    wrmsr

    mov eax, cr0                    ; PG + PE together: 16 -> 64 via 32
    or eax, 0x80000001
    mov cr0, eax

    db 0x66, 0xEA                   ; o32 far jmp 0x08:pm32 (16-bit operand)
    dd TRAMP_BASE + (pm32 - ap_tramp_start)
    dw 0x08

align 4
gdtr_abs:
    dw gdt_end - gdt - 1
    dd TRAMP_BASE + (gdt - ap_tramp_start)
gdt:
    dq 0x0000000000000000           ; null
    dq 0x00CF9A000000FFFF           ; 32-bit code DPL0 (0x08)
    dq 0x00CF92000000FFFF           ; 32-bit data DPL0 (0x10)
    dq 0x00209A0000000000           ; 64-bit code DPL0 (0x18, L=1)
gdt_end:

; Per-SIPI mailbox, written by the BSP before each STARTUP IPI.
stack_qw:
    dq 0                            ; per-AP stack top (RSP target)
entry_qw:
    dq 0                            ; 64-bit C entry (ap_entry64, identity addr)

BITS 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    db 0xEA                         ; far jmp 0x18:tramp64 (48-bit pointer)
    dd TRAMP_BASE + (tramp64 - ap_tramp_start)
    dw 0x18

BITS 64
tramp64:
    mov rax, TRAMP_BASE + (stack_qw - ap_tramp_start)
    mov rsp, [rax]                  ; per-AP stack (PMM page top, 16-aligned)
    mov rax, TRAMP_BASE + (entry_qw - ap_tramp_start)
    mov rax, [rax]
    jmp rax                         ; -> ap_entry64 (never returns)
    hlt
    jmp $-1

ap_tramp_end:

ap_tramp_stack_off equ stack_qw - ap_tramp_start
ap_tramp_entry_off equ entry_qw - ap_tramp_start
