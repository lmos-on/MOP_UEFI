; MOP OS - Exception stubs for #GP (13) and #PF (14)
; Installed into the IDT by kernel.c after irq_init() so that a fault
; dumps its vector/RIP/CR2 to COM1 instead of silently halting.
bits 64
extern exc_handler

global exc_gp_stub
exc_gp_stub:
    ; Stack on entry: error_code, RIP, CS, RFLAGS, RSP, SS
    mov rdi, 13
    mov rsi, [rsp]        ; error code
    mov rdx, [rsp + 8]    ; RIP
    xor rcx, rcx          ; CR2 not applicable for #GP
    sub rsp, 8            ; 16-byte align
    call exc_handler
    add rsp, 8
    cli
.halt:
    hlt
    jmp .halt

global exc_pf_stub
exc_pf_stub:
    mov rdi, 14
    mov rsi, [rsp]        ; error code
    mov rdx, [rsp + 8]    ; RIP
    mov rcx, cr2          ; faulting address
    sub rsp, 8
    call exc_handler
    add rsp, 8
    cli
.halt2:
    hlt
    jmp .halt2
