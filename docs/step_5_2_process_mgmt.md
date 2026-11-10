# Step 5.2 - User Processes: private address spaces + fork/wait/exit

Goal: turn the Step 4.x single ring-3 session into a real multi-process world.
A user process gets a PRIVATE, cloned page table - so two processes mapping the
same virtual address refer to different physical frames (isolation) - and is
driven entirely by the existing round-robin scheduler.  A `fork_test.elf`
process forks a child, the child burns CPU in its own address space and exits
42, the parent sleeps in `wait()` until that exit wakes it, reaps the zombie
and the kernel reports `reaped child exit = 42 -> PASS`.

New files:

- `fork_test.c`  - freestanding, no-libc ELF64 user test linked at 0x800000
                    (user.ld, `-O2`, syscalls inlined); child prints -> burns ->
                    exits 42; parent waits, reaps, exits 0
- `process.h` / `process.c` - process table (pids 100+), PCB + task pairing,
                    spawn / fork / exec / wait / exit, stack seeding
- `docs/step_5_2_process_mgmt.md` - this file

Modified files:

- `vmm.c`/`vmm.h`   - `vmm_clone_pml4` (recursive private copy of user leaves),
                    `vmm_destroy_pml4`, `vmm_collect_user_frames`,
                    `vmm_map_page_ex`, `vmm_clear_user_range`, `vmm_current_cr3`
- `elf.c`/`elf.h`   - `elf_load_file_ex` gained `va_start`/`va_end` outs and a
                    writeptr rule (physical-identity writes when the target
                    PML4 is not live in CR3)
- `syscall_entry.asm` - the `syscall` frame now stashes the full 15 GPRs (the
                    9 original slots + the user C callee-safe set), mirrors them
                    into `task_t`, and iretq restores them all
- `task.h`          - `task_t` grows `u_rbx/u_rbp/u_r12..u_r15` mirrors
- `syscall.c`       - SYS_FORK (2), SYS_EXEC (3), SYS_WAIT (5) wiring,
                    process-vs-legacy `do_exit`, stale-flag guard at dispatch
- `sched.c`/`switch.asm` - task TSS.RSP0 + CR3 re-armed at every context switch
- `kernel.c`        - Step 5.2 test block (spawn fork_test.elf, wait, verdict)

## Model: a process IS a task

A process is a scheduler `task_t` whose `proc` field points at a `process_t`
and whose `cr3` is a private PML4 (not the kernel `VMM_PML4_BASE`).  There is
no separate "process mode": every transition (spawn, preempt, exit, wait) is an
ordinary `cpu_switch_context`.  Because `switch.asm` re-arms TSS.RSP0 and CR3
on every switch, the CPU picks the current task's kernel stack and page table
automatically when a ring-3 interrupt or `syscall` lands.

User memory is never reached through the kernel's PTE walk: each process keeps
the physical frames of its image in `process_t.frames[]` and frees them by
that list (`process_free_frames`).  `vmm_destroy_pml4` frees only table pages.

## The syscall surface (see syscall.h)

| num | name     | action                                                     |
|-----|----------|------------------------------------------------------------|
| 0   | SYS_WRITE| console write (fd, buf, len) - shared with 4.2/4.3          |
| 2   | SYS_FORK | clone the running process; child resumes post-syscall, RAX=0|
| 3   | SYS_EXEC | swap the running image in place (u_rip/u_rsp repointed)     |
| 4   | SYS_EXIT | process: `process_exit(code)`; legacy: old kernel_main path |
| 5   | SYS_WAIT | block until the first zombie child, reap it, return its pid |

ABI like 4.2: RAX = number, RDI/RSI/RDX = a1/a2/a3, dispatch in C.

## Spawn (`process_create_app`)

`vmm_clone_pml4(VMM_PML4_BASE)` builds a private PML4 (identical kernel + user
leaf copies).  `elf_load_file_ex` maps `fork_test.elf` in through physical-
identity writes (its PML4 is not in CR3 yet), a fresh user stack frame is
mapped at `PROC_STACK_VA` (0xB00000) and `process_stack_seed` plants a
manufactured context whose IRETQ frame enters ring 3 at the ELF entry:
`RSP = PROC_STACK_TOP - 8` (0x00B00FF8, ABI 8-mod-16), `RFLAGS = 0x202`.
PID 100; the task is enqueued and the RR scheduler picks it up.

## Fork and the register handoff

`process_fork` clones the PARENT's private PML4 (`vmm_clone_pml4(mp->cr3)`),
so the child owns byte-identical copies of every user leaf at the same virtual
addresses.  `vmm_resolve` then proves the point: `PROC_STACK_VA` resolves to a
DIFFERENT physical frame in parent vs child (`ISOLATED (COW-free copy)`).

The child resumes at the parent's post-`syscall` PC with RAX = 0 (the
`process_user_restart` trampoline does `xor eax,eax; iretq`).  Because the
user program is compiled C (`-O2`, inlined syscalls), that PC is mid-`main()`
and the code expects the parent's LIVE register context - most critically RBP,
which `main()` uses for its frame locals.  So the `syscall` entry stashes the
full caller- and callee-saved GPR set, `syscall_entry.asm` mirrors `RBX/RBP/
R12-R15` into `task_t`, `process_fork` copies them into the child, and
`process_stack_seed` feeds them into the child's manufactured frame.

> Bug found during bring-up: the child was seeded with a zeroed RBP, so its
> first RBP-relative write (`i = 0` in the burn loop -> `mov qword [rbp-0x10],0`)
> faulted at `CR2 = 0xfffffffffffffff0` (CPL3 #PF -> triple fault -> QEMU CPU
> reset).  The same mirror is also what lets ANY user syscall return to its
> caller with a valid, clobber-free C frame.

## Wait / exit / reap

`process_waitpid` scans the process list for first zombie child; if none, it
puts the caller to sleep (`TASK_SLEEPING`, parked through round-robins).  The
child's `process_exit` publishes its exit code, marks the child ZOMBIE, wakes
the waiting parent (`TASK_READY`), and calls `schedule()` forever (`hlt`).  The
parent is re-selected, reaps the zombie (frees the child's frames by list,
destroys its PML4, disposes of the task), returns the exit code to ring 3, and
exits 0.  `process_test_reaped_status` carries the 42 to the kernel verdict.

## Exec

`process_exec_impl` detaches the old image (PTEs dropped; frames freed by the
list), maps the new ELF through the SAME private PML4, plants a fresh user
stack and repoints `u_rip/u_rsp/u_flags`, so the SYS_EXEC return path iretq's
into the new image.

## Build & run

```
powershell -ExecutionPolicy Bypass -File build.ps1
"C:\Program Files\qemu\qemu-system-x86_64.exe" ^
  -m 128 -drive format=raw,file=lomsourt_os.bin,if=floppy ^
  -serial file:serial_step52_pass.log -display none -no-reboot
```

QEMU TCG boots to the Step 5.2 verdict in ~40-60 s (worker A/B counters flood
the log - grep for the `Step 5.2` marker and the `PASS` lines).

## Expected serial excerpt (elided; workers "-snip-")

```
===== Step 5.2 : User Processes (isolation + fork/wait/exit) =====
PROC: spawned 'fork_test.elf' pid=100 cr3=0x309000 entry=0x800000 app=[0x800000..0x8004bc] ulist=4
[USER] SYS_WRITE(fd=1, len=50) : fork_test: parent up - forking a child process now
PROC: fork: parent pid=100 -> child pid=101 cr3=0x315000 (frame of 0xB00000 parent=0x312000 child=0x31e000 -> ISOLATED (COW-free copy))
[USER] SYS_WRITE(fd=1, len=65) : fork_test: CHILD: running in a private address space (pid=0 seen)
[USER] SYS_WRITE(fd=1, len=45) : fork_test: PARENT: wait()ing for the child...
PROC: wait(): pid 100 sleeping on child exit...
            ... child burns 0x10000000 iterations; workers interleave -snip- ...
[USER] SYS_WRITE(fd=1, len=40) : fork_test: CHILD: work done - exiting 42
PROC: pid 101 EXIT(code=42) -> ZOMBIE (ppid=100)
PROC:   woke parent pid 100
PROC: wait(): pid 100 reaped child pid 101 (exit=42)
[USER] SYS_WRITE(fd=1, len=35) : fork_test: PARENT: done - exiting 0
PROC: pid 100 EXIT(code=0) -> ZOMBIE (ppid=0)

Step 5.2 Verification: reaped child exit = 42 -> PASS

===== Step 5.1 : Kernel Shell & CLI =====
lomsourt:# [B] n=444596224 ticks=1604
```

Steps 4.2 and 4.3 still PASS (no regression); the kernel drops back into the
Step 5.1 shell afterwards.

## Notes

- `ATA LBA 100 Write/Read Verification: FAIL` in the floppy-only run is an
  environment artifact: that test (Step 3.3) needs the IDE disk attached
  (`-drive file=ata_disk.img,format=raw,if=ide`); it has shown `FAIL` for the
  same reason in every log since Step 4.2.
- Latent (dead-code) caveat in `vmm_resolve`: its 1 GiB huge-leaf branch masks
  with `~0x40000000` instead of `~0x3FFFFFFF`; the bootstrap pml4 uses only
  2 MiB PD leaves, so no current path hits it.