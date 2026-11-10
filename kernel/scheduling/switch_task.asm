; ============================================================================
;  MOP OS - Preemptive Context Switch (x86_64)
;
;  switch_task(old_task, new_task)
;      rdi = old_task  (may be NULL on first switch)
;      rsi = new_task  (never NULL)
;
;  Saves the FULL CPU state of old_task into old_task->ctx and restores
;  new_task->ctx.  Each task->rsp points at its cpu_state frame base.
;
;  cpu_state_t frame layout (offset from frame base / task->rsp):
;      +0x00  r15    +0x08  r14    +0x10  r13    +0x18  r12
;      +0x20  rbp    +0x28  rbx    +0x30  rflags +0x38  rip
;      +0x40  rdi    +0x48  rsi    +0x50  rdx    +0x58  rcx
;      +0x60  rax    +0x68  r8     +0x70  r9     +0x78  r10
;      +0x80  r11    +0x88  fpu_state[512] (64-byte aligned)
;      +0x288 fpu_valid (uint8)
;
;  Total frame size: 0x290 bytes (656, 16-byte aligned).
;
;  Returns via `jmp rax` to new_task->rip with RSP restored to the value
;  it had when switch_task was entered (SysV ABI: RSP % 16 == 8).
; ============================================================================

[bits 64]
default rel

section .text
global switch_task

switch_task:
    ; rdi = old_task (may be NULL)
    ; rsi = new_task (never NULL)

    ; ---------------------------------------------------------------
    ; 1. Save old task's full context (if not NULL)
    ; ---------------------------------------------------------------
    test    rdi, rdi
    jz      .no_old_save

    mov     [rdi], rsp                ; old_task->rsp = current rsp (frame base)
    sub     rsp, 0x290                ; allocate cpu_state frame
    mov     [rdi], rsp                ; old_task->rsp = new frame base

    ; Save callee-saved GPRs
    mov     [rsp + 0x00], r15
    mov     [rsp + 0x08], r14
    mov     [rsp + 0x10], r13
    mov     [rsp + 0x18], r12
    mov     [rsp + 0x20], rbp
    mov     [rsp + 0x28], rbx

    ; Save RFLAGS
    pushfq
    pop     rax
    mov     [rsp + 0x30], rax

    ; Save return address (RIP to resume at). It's 0x290 bytes above our
    ; new frame (the CALL pushed it at the original rsp).
    mov     rax, [rsp + 0x290]
    mov     [rsp + 0x38], rax         ; rip slot

    ; Save remaining GPRs (rdi, rsi are old/new task pointers)
    mov     [rsp + 0x40], rdi
    mov     [rsp + 0x48], rsi
    mov     [rsp + 0x50], rdx
    mov     [rsp + 0x58], rcx
    mov     [rsp + 0x60], rax         ; rax placeholder (return addr copy)
    mov     [rsp + 0x68], r8
    mov     [rsp + 0x70], r9
    mov     [rsp + 0x78], r10
    mov     [rsp + 0x80], r11

    ; Save FPU / SSE via XSAVEOPT (XCR0 = x87 + SSE)
    mov     rax, 1
    mov     rdx, 0
    xsaveopt [rsp + 0x88]
    mov     byte [rsp + 0x288], 1     ; fpu_valid = 1

    ; ---------------------------------------------------------------
    ; 2. Switch stack to new task
    ; ---------------------------------------------------------------
    mov     rax, [rsi]                ; rax = new_task->rsp (frame base)
    mov     rsp, rax                  ; switch stacks

    ; ---------------------------------------------------------------
    ; 3. Restore new task's full context
    ; ---------------------------------------------------------------
    mov     r15, [rsp + 0x00]
    mov     r14, [rsp + 0x08]
    mov     r13, [rsp + 0x10]
    mov     r12, [rsp + 0x18]
    mov     rbp, [rsp + 0x20]
    mov     rbx, [rsp + 0x28]

    mov     rax, [rsp + 0x30]         ; rflags
    push    rax
    popfq

    ; Skip rip (0x38) - handled by final jmp

    mov     rdi, [rsp + 0x40]
    mov     rsi, [rsp + 0x48]
    mov     rdx, [rsp + 0x50]
    mov     rcx, [rsp + 0x58]
    mov     r8,  [rsp + 0x68]
    mov     r9,  [rsp + 0x70]
    mov     r10, [rsp + 0x78]
    mov     r11, [rsp + 0x80]
    ; rax: [rsp + 0x60] intentionally not restored (caller-saved)

    ; FPU restore
    movzx   rcx, byte [rsp + 0x288]
    test    rcx, rcx
    jz      .no_fpu_restore
    mov     rax, 1
    mov     rdx, 0
    xrstor [rsp + 0x88]
.no_fpu_restore:

    ; Reload RIP (FPU clobbered rax above)
    mov     rax, [rsp + 0x38]         ; rax = new_task->rip

    ; Deallocate frame and jump to new_task->RIP
    add     rsp, 0x290                ; restore caller's rsp
    jmp     rax

.no_old_save:
    ; First switch: no old task to save. Just load new task's context.
    mov     rax, [rsi]                ; rax = new_task->rsp
    mov     rsp, rax                  ; switch stacks

    mov     r15, [rsp + 0x00]
    mov     r14, [rsp + 0x08]
    mov     r13, [rsp + 0x10]
    mov     r12, [rsp + 0x18]
    mov     rbp, [rsp + 0x20]
    mov     rbx, [rsp + 0x28]

    mov     rax, [rsp + 0x30]
    push    rax
    popfq

    mov     rdi, [rsp + 0x40]
    mov     rsi, [rsp + 0x48]
    mov     rdx, [rsp + 0x50]
    mov     rcx, [rsp + 0x58]
    mov     r8,  [rsp + 0x68]
    mov     r9,  [rsp + 0x70]
    mov     r10, [rsp + 0x78]
    mov     r11, [rsp + 0x80]

    movzx   rcx, byte [rsp + 0x288]
    test    rcx, rcx
    jz      .no_fpu_first
    mov     rax, 1
    mov     rdx, 0
    xrstor [rsp + 0x88]
.no_fpu_first:

    mov     rax, [rsp + 0x38]         ; rax = new_task->rip
    add     rsp, 0x290                ; deallocate frame
    sub     rsp, 8                    ; RSP % 16 == 8 for SysV ABI
    jmp     rax                       ; jump to new_task->RIP