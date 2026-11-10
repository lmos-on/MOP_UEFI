; ============================================================================
;  Lomsourt OS - Low-level context switch (Step 2.4)
;  cpu_switch_context(old_task, new_task, resume_flags)
;      rdi = old task  (context to save)
;      rsi = new task  (context to restore, or a manufactured frame)
;      rdx = RFLAGS bits to restore in the old task
;
;  SAVED CONTEXT FRAME (as seen by the restore path, ascending addresses):
;      [rsp+ 0] R15        [rsp+ 8] R14        [rsp+16] R13
;      [rsp+24] R12        [rsp+32] RBP        [rsp+40] RBX
;      [rsp+48] RFLAGS     [rsp+56] RIP        (return address on last push)
;
;  Only CALLEE-SAVED registers plus the requested RFLAGS are preserved.
;  Caller-saved GP registers may bounce when schedule() returns.
;
;  The frame is 64 bytes. For a brand-new thread task_create() fabricates this
;  exact layout at the top of a fresh stack, so the pop/ret sequence below
;  "returns" straight into the thread's entry function with IF enabled. Saved
;  old-task frames instead restore the IF passed in resume_flags.
;
;  STACK ALIGNMENT: at the moment `ret` lands the compiler expects
;  RSP % 16 == 8 (x86-64 SysV rule that calls misalign by the return address).
;  task_create() chooses its initial rsp so that the post-restore RSP satisfies
;  this - see task.c (task_stack_seed, FRAME_PAD) for the math.
; ============================================================================

BITS 64

default rel

%define TASK_OFF_CR3         48
%define TASK_OFF_KSTACK_TOP  56

section .text
global cpu_switch_context

cpu_switch_context:
    cli                         ; atomicity: mask IRQs while stacks swap
    pushfq                      ; save RFLAGS            (slot +48)
    btr qword [rsp], 9          ; Caller selects IF; do not enable it in an ISR.
    test edx, 0x200
    jz .if_ready
    bts qword [rsp], 9
.if_ready:
    push rbx                    ;                        (slot +40)
    push rbp                    ;                        (slot +32)
    push r12                    ;                        (slot +24)
    push r13                    ;                        (slot +16)
    push r14                    ;                        (slot + 8)
    push r15                    ;                        (slot + 0) <- rsp

    mov [rdi], rsp              ; old_task->rsp = rsp    (offset 0 in task_t)
    mov byte [rdi + 160], 1     ; old_task->parked = 1 (TASK_OFF_PARKED, SMP:
                                ;   a reaper may free this task only once its
                                ;   context is fully parked - TSO publishes the
                                ;   rsp store above before this flag)

    ; ---- Activate the new task's ADDRESS SPACE (Step 5.2)
    ;      CR3: switch PML4 unless it is already the one in use (the boot task
    ;      and every kernel thread share VMM_PML4_BASE, so the common case is a
    ;      cheap comparison).
    ;      TSS.RSP0 (Step 10.2): deliberately NOT touched here.  There is one
    ;      TSS per CPU now, and this asm cannot cheaply know which CPU it runs
    ;      on; the C side (schedule() -> smp_enter_task(), plus the user-entry
    ;      trampolines) arms the CURRENT cpu's TSS instead, which is race-free
    ;      because RSP0 is only consumed by CPL3->CPL0 transitions and every
    ;      kernel->user crossing re-arms it first.
    mov     rax, [rsi + TASK_OFF_CR3]
    mov     rdx, cr3
    cmp     rax, rdx
    je      .cr3_ok
    mov     cr3, rax
.cr3_ok:

    mov rsp, [rsi]              ; rsp = new_task->rsp
    mov byte [rsi + 160], 0     ; new_task->parked = 0 (running again)

    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    popfq                       ; RFLAGS <- slot (+48)
    ret                         ; RIP   <- slot (+56): continue/new entry

; ============================================================================
;  End of cpu_switch_context
; ============================================================================