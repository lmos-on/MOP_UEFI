; MOP OS - Exception stubs for #GP (13) and #PF (14)
; Installed into the IDT by kernel.c after irq_init() so that a fault
; dumps its vector/RIP/CR2 to COM1 instead of silently halting.
;
; The fault frame on the stack at entry is:
;   [rsp]      = error code pushed by the CPU
;   [rsp + 8]  = RIP
;   [rsp + 16] = CS      <- CPL tag: 0x08/0x10 kernel, 0x1B user
;   [rsp + 24] = RFLAGS
;   [rsp + 32] = RSP
;   [rsp + 40] = SS
;
; exc_handler(vector, error_code, rip, cr2, cs) - the CS slot lets the
; handler distinguish a KERNEL fault (halt, as before) from a RING-3
; fault, which triggers crash recovery (return to the kernel call site,
; i.e. the shell prompt) instead of hanging the machine.
bits 64
extern exc_handler

global exc_gp_stub
exc_gp_stub:
    ; Stack on entry: error_code, RIP, CS, RFLAGS, RSP, SS
    mov rdi, 13
    mov rsi, [rsp]        ; error code
    mov rdx, [rsp + 8]    ; RIP
    xor rcx, rcx          ; CR2 not applicable for #GP
    mov r8,  [rsp + 16]   ; CS  (0x1B => fault came from Ring 3)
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
    mov r8,  [rsp + 16]   ; CS  (0x1B => fault came from Ring 3)
    sub rsp, 8
    call exc_handler
    add rsp, 8
    cli
.halt2:
    hlt
    jmp .halt2
