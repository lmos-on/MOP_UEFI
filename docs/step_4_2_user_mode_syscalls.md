# Step 4.2 - User Mode (Ring 3) + SYSCALL/SYSRET (evidence & design notes)

## Summary
The CPU now runs **user code at CPL 3** and handles it through the hardware
fast-syscall path (`syscall`/`sysret`, MSR LSTAR/STAR/SFMASK, EFER.SCE).  A
GDT upgrade adds user segments + a TSS, an embedded position-independent
ring-3 payload drives the proof, and every link in the chain is backed by
QEMU-output evidence:

- serial: all 3 syscalls dispatched with `CS=0x0008` (CPL 0), user buffers
  printed, exit code + marker read back across the ring boundary;
- QEMU `-d int` trace: **1354 PIT interrupts delivered at `cpl=3`** with
  `IP=001b:…400018` (user segment, payload page) and `SP=0023:…402000`
  (ring-3 stack) - processor-level proof of ring-3 execution;
- DEMO_FAULT regression unchanged (panic at `0x7E2C`, VGA + `-d int` both).

## What was built

### Runtime GDT (`gdt.h`, `gdt.c`) - the full privilege ring model
The bootstrap GDT (`gdt.asm`, sector 1) only exists to escape real mode.
`gdt_install()` swaps in the **kernel-owned** descriptor set:

| index | selector | type            | access / flags | purpose              |
|-------|----------|-----------------|----------------|----------------------|
| 1     | `0x08`   | kernel code64   | `0x9A`/`0xA0`  | SYSCALL CS target    |
| 2     | `0x10`   | kernel data     | `0x92`/`0xCF`  | kernel flat data     |
| 3     | `0x1B`   | user code64     | `0xFA`/`0xA0`  | SYSRET CS target     |
| 4     | `0x23`   | user data       | `0xF2`/`0xCF`  | ring-3 data/stack    |
| 5/6  | `0x28`   | TSS (104 B)     | type `0x89`    | CPL3->CPL0 stack     |

The exact indices are forced by the hardware: `SYSCALL/SYSRET` derive their
segment selectors from `IA32_STAR` (`CS = STAR[47:32]&~3`, `SS = CS+8`) on
entry and (`CS = STAR[63:48]|3`, `SS = CS+8`) on return.  User code must
therefore be index 3 and user data index 4 for SYSRET to land on the long
mode user segments:

```
IA32_STAR = USER_CS_BASE(0x18) << 48 | KERN_CS_BASE(0x08) << 32
```

`gdt_install()` performs the live switch carefully:

1. `LGDT` the new table;
2. reload DS/ES/SS/FS/GS with the new `0x10`;
3. reload **CS via FAR RETURN** (`push 0x08; lea 11f(%rip); push; lretq`) --
   after LGDT the cached CS 0x18 (boot code64) would otherwise silently mean
   the *user* descriptor at index 3;
4. `LTR 0x28` -- required before any CPL3->CPL0 interrupt;
5. **patch every IDT gate selector from `0x0018` to `0x0008`** (the boot IDT
   gates still contained the boot GDT's code64 selector, which no longer
   exists -- without the patch the first IRQ after the switch would fault).

The TSS (`tss64_t sys_tss`) is zero-initialized except `rsp0 = 0x98000` --
a dedicated ring-3 transition/syscall kernel stack, chosen to stay clear of
the dormant `kernel_main` bootstrap stack near 0x90000.

### Fast syscall MSRs (`syscall.c`)
```
EFER.SCE  = 1                          (enable syscall/sysret in long mode)
IA32_STAR = 0x0018000800000000
IA32_LSTAR= virtual address of syscall_entry (asm)
IA32_SFMASK = 0x600                     (clear IF + DF on entry)
```

### User window mapping (`syscall.c`, `map_user_window`)
The boot page tree identity-maps 0..1 GiB with 2 MiB huge pages marked
supervisor.  Two ring-3 pages are carved out of the huge page at 0x400000:

- the 2 MiB window at 0x400000 is SPLIT: a fresh physical page becomes the
  4 KiB page table for it (this is done explicitly - the kernel's own
  `vmm_map_page` cannot split an already-present huge page);
- every slot is re-mapped identity (`|PRESENT|WRITABLE`), and the two leaf
  slots backing `USER_CODE_VA=0x400000` and `USER_STACK_VA=0x401000` are
  flagged `|USER`;
- **the walk entries PML4[0] and PDPT[0] are OR'd with PAGE_USER as well** --
  a CPL3 access requires U/S=1 at *every* level of the walk, not just the
  leaf.  Without this the first ring-3 access #PF'd (CR2 = 0x400000 on the
  first boot attempt -- this is diagnosed in the bug log below).

### Syscall entry / handoff / exit (`syscall_entry.asm`)
`syscall_entry` (the LSTAR target):

| step | action |
|------|--------|
| 1 | freeze user RSP into `sc_saved_user_rsp` (SYSCALL does NOT touch RSP) |
| 2 | `rsp = TSS.RSP0` (0x98000) |
| 3 | push the full caller-saved snapshot: user RSP, RCX (= RIP), R11 (= RFLAGS), RDI/RSI/RDX/R8/R9/R10 (72 B frame -> entry alignment = System V "rsp mod 16 == 8") |
| 4 | reorder to `call syscall_dispatch(num=RAX, a1, a2, a3)` (System V args) |
| 5 | if `user_exit_requested` -> `.exit_to_kernel`, else restore every register, `rsp = sc_saved_user_rsp`, `sysret` |

`switch_to_user(user_rip, user_rsp)` (`rdi`/`rsi`):
- saves `sc_saved_kernel_rsp` + callee-saved rbx/rbp/r12-r15 in globals,
- crafts the ring-3 `iretq` frame `SS=0x23, RSP, RFLAGS=0x202 (IF on),
  CS=0x1B, RIP` and `iretq` to CPL 3 (IF on so the PIT *does* interrupt
  ring-3 code, exercising TSS.RSP0 ~100x/second - an automatic TSS proof);

`user_payload_start`/`_end` - the embedded **position-independent** ring-3
program (all data RIP-relative, so the sector copy at 0x400000 has the
identical relative layout):

```
hello from ring 3!              (SYS_WRITE, fd=1)
delay 0x40000000 (dec/jnz)      (~6.7 s virtual - the CPL3 observation window)
leaving ring 3 - returning to CPL 0   (SYS_WRITE)
marker = 0x1337                 (the kernel reads it back at CPL 0)
SYS_EXIT(42, &marker)
```

### Syscall contract & dispatch (`syscall.h`, `syscall.c`)
Users request services with `syscall`, passing the number in RAX and up to
six System V registers (`rdi, rsi, rdx, r10, r8, r9`).  Only RCX and R11 are
clobbered by the CPU instruction itself.  Implemented:

- `SYS_WRITE(0)` = `sys_write(fd, buf, len)` - prints the *user* buffer to
  COM1 + VGA byte-by-byte (len capped at 256);
- `SYS_EXIT(1)`  = `sys_exit(code, &marker)` - reads the marker from user
  memory, stores `sys_exit_code`/`sys_exit_marker`, sets
  `user_exit_requested` so the assembly entry **does not `sysret` to a dead
  process**; it instead restores switch_to_user's saved kernel context and
  `ret`s into `kernel_main`.

Long-mode `sysret` restores `RFLAGS <- R11`, `RIP <- RCX`, `CS <- 0x1B`,
`SS <- 0x23` -- the return value travels in RAX.

## Bugs found while proving it (and fixed)

1. **`pushfq; popq %ecx`** - taking RFLAGS into a 32-bit C `uint32_t` made
   the compiler emit an invalid 32-bit `popq`.  RFLAGS is read into a
   `uint64_t` instead.
2. **NASM does not know `sysretq`** - it silently became a label, which also
   broke the `.exit_to_kernel` local-label binding.  Use `sysret` (long-mode
   default o64).
3. **#PF at CR2=0x400000 on the first ring-3 step** - the boot walk entries
   PML4[0]/PDPT[0] are supervisor-only, so even correctly U/S-marked leaves
   fault.  Fixed by OR-ing PAGE_USER into the two walk entries (kernel keeps
   the identical translation - nothing is weakened).

## Verification (QEMU 11.1.0, floppy raw)

### Normal boot - serial (`Step 4.2` block)
```
===== Step 4.2 : User Mode + SYSCALL/SYSRET =====
syscall_init: GDT user segs 0x1B/0x23 + TSS(rsp0=0x98000) loaded
syscall_init: EFER.SCE=1 STAR=0x0018000800000000 SFMASK=0x600
syscall_init: LSTAR=0x1053c0 (syscall_entry)
syscall_init: user map code@0x400000 stack@0x401000 (U/S) payload=150 B
kernel: switch_to_user(rip=0x400000, rsp=0x402000) - entering ring 3
[SYS] dispatch at CPL=0 (CS=0x0008): syscall #0
[USER] SYS_WRITE(fd=1, len=19) : hello from ring 3!
[SYS] dispatch at CPL=0 (CS=0x0008): syscall #0
[USER] SYS_WRITE(fd=1, len=36) : leaving ring 3 - returning to CPL 0
[SYS] dispatch at CPL=0 (CS=0x0008): syscall #1
[USER] SYS_EXIT(code=42) - marker read back = 0x1337
kernel: back at CPL 0 after 678 ticks inside ring 3
Step 4.2 Verification: exit code=42 marker=0x1337 -> PASS
workers: A pid=1 stack=0xffff800000001190  B pid=2 stack=0xffff800000002220
Preemptive RR @ 100 Hz: workers spin w/o schedule() - PIT slices them
```
Full log: `serial_step42_pass.log`.  After the ring-3 demo the preemptive
scheduler demo continues normally (workers A/B + boot spinning), and a
fault sweep of the `-d int` trace (`v=06/v=0d/v=0e/v=00`) is **empty** - the
runtime GDT, IDT selector patch and TSS are used for the whole rest of the
boot without a single exception.

### Processor-level ring-3 proof - QEMU `-d int` trace
The PIT (IRQ0, 100 Hz) keeps firing while user code spins in its delay loop
at CPL 3.  Every one of those deliveries is traced:
```
 348: v=20 e=0000 i=0 cpl=3 IP=001b:0000000000400018 pc=0000000000400018 SP=0023:0000000000402000 env->regs[R_EAX]=...
 349: v=20 e=0000 i=0 cpl=3 IP=001b:000000000040001d pc=000000000040001d SP=0023:0000000000402000 ...
 ... (1354 cpl=3 lines in the trace, IP always inside 0x400000, SP the ring-3 stack)
```
- `cpl=3` - the CPU was in ring 3 when the interrupt arrived;
- `IP=001b:…400018/40001d` - the **user code segment** and the payload's
  `dec ecx`/`jnz` delay instructions;
- `SP=0023:…402000` - the **user stack** (user data segment selector 0x23).

Each such interrupt is handled on TSS.RSP0 (0x98000), so those 1354 lines
also prove the TSS LTR + RSP0 configured earlier.

### DEMO_FAULT regression (unchanged)
`lomsourt_os_test.bin` (DEMO_FAULT): same divide error at `0x7E2C`,
captured both on VGA and in the `-d int` trace (`v=00 e=0000 i=0 cpl=0
IP=0018:0000000000007e2c SP=0010:0000000000090000`), machine parked - no
triple fault.

## SysV register convention comments (as required by the step)
All kernel-side and user-side callers and handlers follow the System V AMD64
ABI: integer args 0..5 in `rdi, rsi, rdx, r10, r8, r9`, return in `rax`; the
committed inline comments in `syscall_entry.asm` and `syscall.h` document the
`syscall`-specific mapping (`RCX=RIP`, `R11=RFLAGS`, the fixed 72-byte
snapshot that keeps the dispatcher at the correct "8 mod 16" stack state,
and STAR-driven selector math).

## Files touched this step
- `gdt.h`, `gdt.c` - runtime GDT + TSS + live install (section reload,
  far-return CS switch, LTR, IDT selector patch).
- `syscall.h`, `syscall.c` - MSR setup, user window split/remap, dispatch,
  exit state, `switch_to_user` declaration.
- `syscall_entry.asm` - LSTAR entry, `switch_to_user`, embedded payload.
- `kernel.c` - Step 4.2 block (between Step 4.1 and the worker spawn) with
  CPU-CPL-0/ring-3 timing + PASS verdict.
- `build.ps1` - compile/assemble/link/clean the new units.
- Evidence: `serial_step42_pass.log`, `int_trace.log` (4.8 MB trace),
  `demo_vga.bin`, `demo_trace.log`.  Build: `kernel.bin` = 29064 bytes
  (57 sectors), `lomsourt_os.bin` = 43008 bytes (84 sectors).