; =============================================================================
;  Lomsourt OS - Ring-3 fast syscall entry + ELF user handoff
;  (Step 4.2 : User Mode Transition and SYSCALL/SYSRET infrastructure)
;
;  THE x86-64 SYSCALL/SYSRET CONTRACT (see syscall.h for the C side):
;    * `syscall` (long mode) jumps to MSR_LSTAR and changes ONLY CS/SS/RIP:
;          RCX <- RIP of the user instruction after `syscall`  (return point)
;          R11 <- user RFLAGS snapshot
;          CS  <- STAR[47:32]&~3 = 0x08 (kernel code)   SS <- 0x10 (kernel data)
;          RIP <- LSTAR = syscall_entry                 CPL 0
;          RFLAGS masked with ~SFMASK (IF/DF cleared here -> atomic entry)
;      RSP is UNAFFECTED by the instruction itself, so the kernel MUST switch
;      to its own stack (sys_tss.RSP0, in accordance with the System V ABI).
;    * arguments travel in the System V registers the caller used:
;          RDI=arg0  RSI=arg1  RDX=arg2  R10=arg3  R8=arg4  R9=arg5
;    * return to the user world is done with a synthetic IRETQ frame instead
;      of SYSRET (the Linux choice too): the 5-slot frame carries RFLAGS <- R11
;      and RIP <- RCX with CS=0x1B / SS=0x23 / user RSP, so the CPL-3 switch
;      rolls through the same canonical path every interrupt return uses.
;      This also sidesteps a QEMU-TCG race in the SYSRET helper where an
;      injected timer IRQ could resume the app a few bytes late (observed
;      untraced, under load, after both the 4.2 and 4.3 bail-out `syscall`s).
;      IRET pops its return RIP synchronously from the stack like every IRQ
;      return this OS already does thousands of times - it cannot misland.
;      The user RSP was frozen into the snapshot below by the entry path.
; =============================================================================

bits 64
default rel

extern syscall_dispatch
extern smp_enter_current
extern smp_cpu_block

%define TASK_OFF_U_RIP    72
%define TASK_OFF_U_RSP    64
%define TASK_OFF_U_FLAGS  80
%define TASK_OFF_HAS_USER 88
%define TASK_OFF_PROC     96
%define TASK_OFF_U_RBX    104
%define TASK_OFF_U_RBP    112
%define TASK_OFF_U_R12    120
%define TASK_OFF_U_R13    128
%define TASK_OFF_U_R14    136
%define TASK_OFF_U_R15    144

global syscall_entry
global switch_to_user
global syscall_exit_to_kernel
global ring3_crash_abort
global process_user_restart

; ---------------------------------------------------------------------------.
; syscall_entry : MSR_LSTAR target.  Every user-mode `syscall` lands here with
;   RAX = number, RCX = return RIP, R11 = user RFLAGS, RDI/RSI/RDX/R10/R8/R9 =
;   System V args, RSP = user RSP (CPU never touches it on SYSCALL).
;
;   Step 10.2 : NO global scratch is touched on this path.  Every GPR is live
;   user state, so the cpu index cannot be computed into a register - instead
;   each CPU addresses its syscall block through GS (bring-up programs GS_BASE
;   per CPU; entry/exit pair swapgs).  The block holds the stashed number,
;   the frozen user RSP, the TSS.RSP0 mirror (kstack switch target), the
;   current task pointer and the legacy-exit flag - the exact fields the old
;   globals (sc_saved_*, sys_tss, current_task, user_exit_requested) carried
;   on UP.  swapgs pairs strictly inside this function (+ legacy exit), so
;   IRQs (which never touch GS) cannot observe a half-swapped state.
;
;   Step 5.2 : the kernel stack is now the CURRENT TASK's private kstack
;   (this CPU's TSS.RSP0 is re-armed by smp_enter_task(), see below), and the
;   user's return state is mirrored into that task's u_rsp/u_rip/u_flags
;   fields.  The iretq frame is then rebuilt from the FIELDS for a real
;   process (so exec can re-target u_rip/u_rsp before the frame is built)
;   and from the pushed slots for a legacy kernel_main ring-3 session.
; ---------------------------------------------------------------------------
section .text

syscall_entry:
        swapgs                                     ; GS -> this CPU's block
        mov      [gs:0], rax                       ; stash syscall number
        mov      [gs:8], rsp                       ; freeze user RSP first
        mov      rsp, [gs:16]                      ; switch to TSS.RSP0 mirror
                                                     ;  (= current task's kstack)

        ; ---- snapshot the ENTIRE user caller-saved + callee-saved state in one
        ;      112-byte frame (was 120; sc_saved_user_rsp global slot removed).
        ;      Deeper slots +0x00..+0x28 park the user's C callee-safe set
        ;      (RBX/RBP/R12-R15): RBP must survive for the C frame's rbp-
        ;      relative locals, and a FORK child reinstates the parent's live
        ;      values when it resumes mid-main.  Above them the original 8-slot
        ;      freeze-up then lives at +0x30..+0x68.
        push     rcx                                  ; +0x68 : user RIP  (return)
        push     r11                                  ; +0x60 : user RFLAGS
        push     rdi                                  ; +0x58 : arg0 (user)
        push     rsi                                  ; +0x50 : arg1 (user)
        push     rdx                                  ; +0x48 : arg2 (user)
        push     r8                                   ; +0x40
        push     r9                                   ; +0x38
        push     r10                                  ; +0x30
        push     r15                                  ; +0x28
        push     r14                                  ; +0x20
        push     r13                                  ; +0x18
        push     r12                                  ; +0x10
        push     rbp                                  ; +0x08
        push     rbx                                  ; +0x00
        ; 112 bytes: RSP % 16 == 8 keeps the System V `call` red-zone-correct.

        ; ---- mirror the frozen return state into the CURRENT task's u_* fields
        ;      (rcx = user return RIP is still live after the push above).
        mov      rax, [gs:24]
        mov      rdx, [gs:8]
        mov      [rax + TASK_OFF_U_RSP], rdx
        mov      [rax + TASK_OFF_U_RIP], rcx
        mov      rdx, [rsp + 0x60]
        mov      [rax + TASK_OFF_U_FLAGS], rdx
        mov      qword [rax + TASK_OFF_HAS_USER], 1
        ; user callee-saved mirror: the fork child's manufactured frame and the
        ; iretq return both source their RBX/RBP/R12-R15 from these fields.
        mov      rdx, [rsp + 0x00]                     ; user RBX
        mov      [rax + TASK_OFF_U_RBX], rdx
        mov      rdx, [rsp + 0x08]                     ; user RBP
        mov      [rax + TASK_OFF_U_RBP], rdx
        mov      rdx, [rsp + 0x10]                     ; user R12
        mov      [rax + TASK_OFF_U_R12], rdx
        mov      rdx, [rsp + 0x18]                     ; user R13
        mov      [rax + TASK_OFF_U_R13], rdx
        mov      rdx, [rsp + 0x20]                     ; user R14
        mov      [rax + TASK_OFF_U_R14], rdx
        mov      rdx, [rsp + 0x28]                     ; user R15
        mov      [rax + TASK_OFF_U_R15], rdx

        ; ---- C dispatcher (System V): (num, a1, a2, a3)
        mov      rdi, [gs:0]                           ; num = RAX (call number)
        mov      rsi, [rsp + 0x58]                       ; a1 = user RDI
        mov      rdx, [rsp + 0x50]                       ; a2 = user RSI
        mov      rcx, [rsp + 0x48]                       ; a3 = user RDX
        ; SYS_EXIT for a PROCESS never returns (process_exit schedules away);
        ; this trap only fires for the legacy kernel_main ring-3 session.
        mov      rbx, [gs:24]                          ; callee-saved across call
        call     syscall_dispatch

        ; ---- did the syscall request an exit?  then never re-enter a dead app.
        ;      A PROCESS task NEVER honors this legacy flag: its SYS_EXIT is
        ;      handled entirely in C by process_exit (which schedules the task
        ;      away and never returns), so a stale flag from an earlier legacy
        ;      boot-session would otherwise derail the parent's first syscall
        ;      into syscall_exit_to_kernel with a garbage kernel rsp.
        cmp      qword [rbx + TASK_OFF_PROC], 0
        jne      .task_return                ; process: skip the legacy check
        cmp      qword [gs:32], 0             ; this CPU's legacy-exit flag
        jne      syscall_exit_to_kernel
.task_return:

        ; ---- restore user caller-saved GPRs from the frame slots (rax = result)
        mov      r10, [rsp + 0x30]
        mov      r9,  [rsp + 0x38]
        mov      r8,  [rsp + 0x40]
        mov      rdx, [rsp + 0x48]
        mov      rsi, [rsp + 0x50]
        mov      rdi, [rsp + 0x58]

        ; ---- choose the user return-state source.  A real process (task->proc)
        ;      hands the user RIP/RSP/RFLAGS back from its task fields, which
        ;      exec may have patched; the legacy boot session uses the slots.
        mov      r11, [rbx + TASK_OFF_U_FLAGS]           ; default: process fields
        mov      rcx, [rbx + TASK_OFF_U_RIP]
        mov      r10, [rbx + TASK_OFF_U_RSP]
        cmp      qword [rbx + TASK_OFF_PROC], 0
        jne      .restore_callee_saved
        mov      r11, [rsp + 0x60]                       ; legacy: slot RFLAGS
        mov      rcx, [rsp + 0x68]                       ; legacy: slot RIP
        mov      r10, [gs:8]                             ; legacy: frozen RSP

.restore_callee_saved:
        ; ---- the C callee-safe set comes back from its own half of the block:
        ;      RP-true offenders (RBX/RBP/R12-R15) must reappear with the exact
        ;      values the user function had at the `syscall` - RBP especially,
        ;      since a resumed fork child stays inside main()/say() frames
        ;      whose locals live below the frame pointer.
        pop      rbx                                  ; +0x00
        pop      rbp                                  ; +0x08
        pop      r12                                  ; +0x10
        pop      r13                                  ; +0x18
        pop      r14                                  ; +0x20
        pop      r15                                  ; +0x28
        swapgs                                     ; GS -> user (pair w/ entry)

.push_frame:
        ; the iretq return frame (SS / RSP / RFLAGS / CS / RIP).  IF is STILL 0
        ; here (SFMASK cleared it on entry and we never sti), so no async IRQ
        ; can corrupt the frame while it sits between the pushes.  0x1B = user
        ; code, 0x23 = user data; IRET pops them and hands the app its stack.
        push     qword 0x23                              ; user SS (data, RPL3)
        push     r10                                     ; user RSP
        push     r11                                     ; user RFLAGS
        push     qword 0x1B                              ; user CS (code, RPL3)
        push     rcx                                     ; user RIP
        iretq                                            ; CPL 0 -> CPL 3

syscall_exit_to_kernel:
        ; ---- task termination (legacy kernel_main session only): abandon ring
        ;      3, unwind to the kernel continuation established by switch_to_user()
        ;      and carry on in kernel_main. Processes NEVER land here: their
        ;      SYS_EXIT goes through process_exit which schedules away instead.
        swapgs                                     ; GS -> user (pair w/ entry)
        sti
        mov      rbx, [rel sc_saved_rbx]
        mov      rbp, [rel sc_saved_rbp]
        mov      r12, [rel sc_saved_r12]
        mov      r13, [rel sc_saved_r13]
        mov      r14, [rel sc_saved_r14]
        mov      r15, [rel sc_saved_r15]
        mov      rsp, [rel sc_saved_kernel_rsp]
        ret                                            ; -> kernel_main

; ---------------------------------------------------------------------------.
; ring3_crash_abort : crash recovery for a Ring-3 fault.
;   Called from exc_handler (panic.c) when a #GP/#PF carries a user CS
;   (0x1B).  Unwinds to the kernel continuation switch_to_user() recorded -
;   i.e. the instruction AFTER the `call switch_to_user` inside the shell's
;   exec/gui path - so a faulting Ring-3 application (bad pointer, page
;   fault, ...) returns control to the shell instead of halting the CPU.
;   NO swapgs here: no syscall was in flight, so GS_BASE is still the
;   user-state value (0) the kernel continuation expects.  sti re-arms
;   IRQs (PIT + keyboard) exactly like the clean SYS_EXIT path.
; ---------------------------------------------------------------------------
ring3_crash_abort:
        sti
        mov      rbx, [rel sc_saved_rbx]
        mov      rbp, [rel sc_saved_rbp]
        mov      r12, [rel sc_saved_r12]
        mov      r13, [rel sc_saved_r13]
        mov      r14, [rel sc_saved_r14]
        mov      r15, [rel sc_saved_r15]
        mov      rsp, [rel sc_saved_kernel_rsp]
        ret                                            ; -> shell, CPL 0

; ---------------------------------------------------------------------------.
; process_user_restart : trampoline a NEW process / fork CHILD is born into.
;   The scheduler's first context switch into a process task pops a MANUFACTURED
;   callee-saved frame whose RIP is this label; the iretq frame sitting right
;   above it (see process.c process_stack_seed) contains the app's entry /
;   the parent's post-syscall PC, its stack, and RFLAGS with IF=1.  The xor
;   gives a fork child a clean pid==0 return value from its libc wrapper.
;   NOTE: the manufactured RFLAGS slot is 0x200 (IF CLEARED), so this whole
;   window - popfq .. iretq - runs with IF=0 and cannot be preempted, which
;   would risk an IRQ trampling the freshly built iretq frame before it is
;   consumed.
; ---------------------------------------------------------------------------
process_user_restart:
        ; Arm this CPU's TSS.RSP0 for the entering task (Step 10.2: the
        ; switch-time store in switch.asm is gone; the C helper reads the
        ; per-CPU current set by schedule() before the switch). No live
        ; registers yet - the iretq frame below is pure memory.
        call     smp_enter_current
        ; GS_BASE is zero in user state and may still hold the kernel block
        ; after a scheduler switch out of syscall_dispatch. Normalize before
        ; iretq so the next SYSCALL's SWAPGS exposes the right per-CPU block.
        mov      ecx, 0xC0000101                  ; IA32_GS_BASE
        rdmsr
        test     edx, edx
        jnz      .swapgs_to_user
        test     eax, eax
        jz       .user_gs_ready
.swapgs_to_user:
        swapgs
.user_gs_ready:
        xor      eax, eax              ; fork child observably returns 0
        iretq                          ; ring 0 -> ring 3 (user entry/return)

; ---------------------------------------------------------------------------.
; switch_to_user : C callable - void switch_to_user(void* user_rip, void* rsp)
;   kernels a synthetic interrupt-return frame and shifts to CPL 3.  The only
;   way back is SYS_EXIT (this sets sc_saved_kernel_rsp so the asm above can
;   `ret` to whichever kernel call site executed this function).
; ---------------------------------------------------------------------------
switch_to_user:
        cli
        ; Fresh legacy session: clear THIS cpu's exit flag (boot task is
        ; pinned to cpu 0; the fast path checks smp_cpu_block[gs]+32).
        mov      qword [rel smp_cpu_block + 32], 0
        mov      [rel sc_saved_kernel_rsp], rsp        ; kernel resume stack
        mov      [rel sc_saved_rbx], rbx
        mov      [rel sc_saved_rbp], rbp
        mov      [rel sc_saved_r12], r12
        mov      [rel sc_saved_r13], r13
        mov      [rel sc_saved_r14], r14
        mov      [rel sc_saved_r15], r15
        ; Arm this CPU's TSS.RSP0 (Step 10.2; rdi/rsi are live across it).
        push     rdi
        push     rsi
        call     smp_enter_current
        pop      rsi
        pop      rdi

        push     qword 0x23                             ; user SS (data, RPL3)
        push     rsi                                    ; user RSP (0x402000)
        push     qword 0x202                            ; user RFLAGS (IF=1)
        push     qword 0x1B                             ; user CS  (code, RPL3)
        push     rdi                                    ; user RIP (0x400000)
        iretq                                          ; ring 0 -> ring 3

; ---------------------------------------------------------------------------
section .data

        sc_saved_kernel_rsp dq 0        ; ring-0 RSP left by switch_to_user
        sc_saved_rbx        dq 0
        sc_saved_rbp        dq 0
        sc_saved_r12        dq 0
        sc_saved_r13        dq 0
        sc_saved_r14        dq 0
        sc_saved_r15        dq 0
; NOTE: the old sc_saved_num / sc_saved_user_rsp fast-path slots are gone
; (Step 10.2: per-CPU GS blocks carry them); the kernel_rsp/rbx..r15 slots
; above stay global because switch_to_user runs only on the pinned BSP.