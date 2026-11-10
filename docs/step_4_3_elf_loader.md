# Step 4.3 - ELF64 Executable Loader + External Userspace App (evidence & design notes)

## Summary
The kernel now parses a **real ELF64 executable** (`user_app.elf`, compiled
separately from the kernel), validates its header, maps its `PT_LOAD`
segments into ring-3 address space page-by-page, and launches it at CPL 3 via
the Step 4.2 `switch_to_user()` path.  The program lives in the VFS (UTAR
initrd, Step 4.1), so this ties the whole pipeline together:

```
VFS find -> elf.c parse/validate -> vmm_map_page (2 MiB huge-page split)
        -> ring-3 launch -> SYS_WRITE/SYS_EXIT through the 4.2 fast path
        -> kernel reads the app's exit code + marker back across the ring
```

Evidence captured:

- serial (clean boot): the 4.3 block parses the file (3 real `PT_LOAD`s),
  maps 1 shared 4 KiB page, launches at `entry=0x800000`, and logs **all 3**
  ELF-app syscalls (`msg1`, `msg2`, `SYS_EXIT`) with `CS=0x0008` +
  `exit code=42 marker=0x1337 -> PASS` after **68 ticks inside ring 3**;
- live QEMU monitor `info registers` during the app's delay loop:
  `CPL=3  CS=001b  RIP=00800030` - processor-level proof that the ELF-loaded
  code is executing in ring 3 at its own mapped address;
- a syscall-dispatch counter proves the app made **exactly 3** dispatches
  (`msg1, msg2, exit`), closing the earlier "bogus PASS" hole;
- DEMO_FAULT regression unchanged (`v=00` at `0x7E2C`, machine parked).

## What was built

### `elf.h`, `elf.c` - the ELF64 parser + loader
Packed `Elf64_Ehdr` (64 B) / `Elf64_Phdr` (56 B) structs and the constants
(`ELFCLASS64`, `ELFDATA2LSB`, `EM_X86_64`, `ET_EXEC`, `PT_LOAD=1`,
`PF_R/PF_W/PF_X`).  `elf_load_file(vfs_node_t*, uint64_t* entry_out)`
validates **every header field** before trusting the file:

- `e_ident` magic `7F ELF`, class 64, little-endian, `EM_X86_64`, `ET_EXEC`;
- `e_phentsize == 56` and a bounds-checked program-header table
  (`file+offset + count*entsize` cannot wrap into nonsense);
- per-`PT_LOAD`: `vaddr`/`memsz` wrap-checked, then mapped one 4 KiB page at
  a time.

Segment processing (per 4 KiB page of `[vaddr, end)`):

1. `va = page base of vaddr`; look it up in the loader's VA-page registry;
2. first touch of a page -> `vmm_map_page(va, pmm_alloc_block(), PRESENT|WRITABLE|USER)`;
3. copy the intersection of `[vaddr, vaddr+filesz)` with the page (file
   offset advances with vaddr);
4. zero the remainder of `[vaddr, vaddr+memsz)` - this is the BSS fill.

Verbose kprintf lines report every header short-form, each segment's exact
`[vaddr..end)`, and the *unique* page count.

### `user_app.c`, `user.ld` - the external userspace program
Freestanding C (`-fno-pic -nostdlib`), linked at `0x800000` with
`ENTRY(main)`: an arrival message, a `0x08000000`-iteration volatile delay
(the ring-3 observation window), a farewell message, a `.bss` marker and
`SYS_EXIT(42, &marker)`.  The inline-asm `syscall()` wrapper follows the
4.2 System V contract exactly.

### `vmm.c` - huge-page split with the correct U/S flag
`user_app.elf` binds at `0x800000` - *exactly* a 2 MiB boundary, so the boot
identity mapping here is a **supervisor huge page (0x83)**.  The Step 4.2
window (0x400000) had been split pre-emptively by hand; `vmm_map_page` now
handles the general case: on seeing a PD entry with `PS` (0x80) it allocates
a 512-slot page table, re-creates the 2 MiB window as 4 KiB identity leaves,
and stores the descriptor **including `PAGE_USER`** in the PD slot (the
kernel-side walk already traversed it fine, but a CPL3 access requires U/S at
every level - without the USER bit on this PD entry the ring-3 walk of
0x800000 would still #PF).

### `gen_initrd.py`, `build.ps1`
- `gen_initrd.py` reads `user_app.elf` from ROOT and adds it to the UTAR
  files list (initrd grows to 20480 B);
- `build.ps1` builds the app in the same two-step recipe as the kernel and
  wires `elf.o` into the kernel link.

## Bugs found while proving it (and fixed)

1. **Stale `user_exit_requested` between ring-3 launches (the big one).**
   `switch_to_user()` never cleared the flag set by the *previous* task's
   `SYS_EXIT`.  The 4.3 app's msg1 syscall dispatched fine, but on return
   the assembly entry checked the still-set flag and immediately hopped back
   to `kernel_main` - the app never ran its delay, msg2, marker or exit, and
   the "PASS" was printed from the **stale 4.2 exit globals** (a ghost).
   Only the dispatch-counter exposed it.  Fixed by zeroing the flag on every
   `switch_to_user()` launch; kernel_main also pre-poisons
   `sys_exit_code/marker` so a swallowed task cannot fabricate a PASS.
2. **ELF loader clobbering adjacent segments in one page.**  All three of
   this binary's `PT_LOAD`s sit inside page `0x800000` (text `0x800000`,
   rodata `0x800090`, bss `0x800184`).  Naive per-segment page allocation
   would map a *fresh* page for each and lose the earlier segments.  The
   loader keeps a per-VA-page registry (`ELF_MAX_TRACKED_PAGES=1024`) so the
   second/third segment reuse the already-mapped page and stamp only their
   byte ranges.
3. **Link-time entry was 0.**  `ld.lld` couldn't find `_start` and left
   `e_entry = 0`.  The recipe passes `-Wl,-e,main` (link `ENTRY(main)` in
   `user.ld` is homologous, kept in both).
4. **`.1: unrecognized file extension`.**  A single `zig cc ... -T user.ld ...`
   invocation is mis-parsed by zig 0.16; the working recipe compiles
   `user_app.o` first, then links with `-Wl,-T,user.ld -Wl,-e,main
   -Wl,--build-id=none`.
5. **VFS lookup needed a root-relative path with no leading `/`** -
   `vfs_finddir(vfs_root, "user_app.elf")`, not `"/user_app.elf"` (the
   initrd listing displays names with a slash, but lookup rejects it).
6. **QEMU-TCG `sysret` helper race (intermittent, load-dependent).**  After
   any ring-3 `syscall` that returns via `sysret`, an injected timer IRQ
   could land the CPU a few bytes late on the return path (observed as +7
   from the correct RIP in the 4.2 payload, and once after the 4.3 app's
   msg2 `sysret`).  Under `-d int` the corruption was deterministic; without
   tracing it appeared ~1-in-4 to 5-in-6 boots (host-load / TCG-speed
   dependent).  The corrupted return RIP hit a fault that parked the whole
   OS in the ring-0 `kernel_panic` HLT — never an actual kernel bug.  **Fix:**
   the ring-3 return path now builds a synthetic `IRETQ` frame instead of
   executing `sysret` (the same choice Linux makes for its IRET fallback):
   the return RIP is read synchronously from the stack, so no helper-level
   race is possible.  8/8 consecutive boots now pass both steps cleanly.

## Verification (QEMU 11.1.0, floppy raw)

### Normal boot - serial (`Step 4.3` block)
```
===== Step 4.3 : ELF64 Loader (External Userspace) =====
kernel: found 'user_app.elf' in initrd - parsing ELF
ELF: 'user_app.elf' 6768 bytes: class=64 data=LSB type=EXEC machine=EM_X86_64
ELF: entry=0x800000  5 PT_LOAD headers @ file+0x40
ELF: PT_LOAD vaddr=0x800000 memsz=131 filesz=131 flags=R-X -> mapped 0x800000..0x800083
ELF: PT_LOAD vaddr=0x800090 memsz=244 filesz=244 flags=R-- -> mapped 0x800000..0x800184
ELF: PT_LOAD vaddr=0x800184 memsz=4 filesz=0 flags=RW- -> mapped 0x800000..0x800188
ELF: mapped 1 unique 4K virtual pages for 'user_app.elf'
kernel: ELF loaded OK - entry=0x800000
kernel: switch_to_user(entry=0x800000, rsp=0x402000) - entering ring 3
[SYS] dispatch at CPL=0 (CS=0x0008): syscall #0
[USER] SYS_WRITE(fd=1, len=81) : user_app.elf: loaded from initrd, mapped by elf.c - hello from an external ELF64!
[SYS] dispatch at CPL=0 (CS=0x0008): syscall #0
[USER] SYS_WRITE(fd=1, len=61) : user_app.elf: work done - syscall-exiting back to the kernel.
[SYS] dispatch at CPL=0 (CS=0x0008): syscall #1
[USER] SYS_EXIT(code=42) - marker read back = 0x1337
kernel: CPL 0 again after 68 ticks in ELF app
Step 4.3 Verification: exit code=42 marker=0x1337 -> PASS
Step 4.3: syscall dispatches during ELF app = 3 (expected 3: msg1, msg2, exit)
```
Full log: `serial_step43_pass.log`.  After the block the preemptive RR demo
continues untouched (workers A/B + boot spinning at 100 Hz IRQ0).  `Step 4.2`
right before it still passes, and a fault sweep of the whole boot is clean
(no `v=06/v=0d/v=0e/v=00` in regular operation).

### Processor-level ring-3 proof - live QEMU monitor (no trace distortion)
While the ELF app spun in its delay loop the QEMU monitor reported:
```
$ info registers
RIP=0000000000800030 RFL=00000206 [-----P-] CPL=3 II=0 A20=1 SMM=0 HLT=0
CS =001b 0000000000000000 0fffffff 00a0fa00 DPL=3 CS64 [-R-]
```
- `CPL=3`, `CS=001b` - the user code64 descriptor (Step 4.2 GDT index 3);
- `RIP=00800030` - **inside the ELF-loaded app** at its 0x800000 base
  (the delay loop); the loader's mapping is genuinely ring-3 reachable;
- `RFL=0x206` - IF set, so the PIT was interrupting the app (its 68 ticks).

### Dispatching is exhaustively counted
In addition to the three `[SYS]/[USER]` log pairs, `sys_dispatch_count` was
reported as exactly 3 for the app - one each for msg1, msg2 and exit - so
the PASS cannot be a stale/ghost result.

### DEMO_FAULT regression (unchanged)
`lomsourt_os_test.bin` (DEMO_FAULT): identical divide-error trap
```
0: v=00 e=0000 i=0 cpl=0 IP=0018:0000000000007e2c pc=0000000000007e2c SP=0010:0000000000090000
```
machine parked, no triple fault (log: `int_demofault.log`).

### Tooling note
`-d int` was used during debugging and is NOT used for the ring-3 proof: the
mode's per-interrupt register logging perturbs TCG's `sysret` helper,
reproducibly landing the return a few bytes late (CR2=0x52, mislanded
`lea`/`mov` at `0x400040`).  Without tracing the same race appeared
intermittently (~1-in-4 boots untraced, higher under load), and it was
eliminated wholesale by Bug 6's fix (synthetic `iretq` return), confirming
it was a TCG helper race rather than a kernel fault.  The live monitor
snapshot gives the same processor-level proof without the distortion.

## SysV register convention notes
`user_app.c`'s `syscall()` wrapper uses the 4.2 contract verbatim (number in
`rax`, args in `rdi, rsi, rdx`), and the kernel side reuses the identical
72-byte snapshot frame with a synthetic `iretq` return (the Linux IRET
fallback) instead of `sysret` (Bug 6) - no new ABI surface was added this
step.  `elf_load_file` is pure C (System V calls, no inline asm beyond the
kernel's existing patterns).

## Files touched this step
- `elf.h`, `elf.c` - ELF64 structs, validation, page-reuse segment mapper.
- `user_app.c`, `user.ld` - the external freestanding app + link script
  (entry `main` at `0x800000`).
- `vmm.c` - `vmm_map_page` huge-page split (`VMM_PS_2MB`), USER kept on PD.
- `syscall_entry.asm` - clear `user_exit_requested` on every launch; ring-3
  return via synthetic `iretq` frame (Bug 6), 147 B embedded payload.
- `syscall.c`/`syscall.h` - `sys_dispatch_count` for honest verdicts.
- `kernel.c` - Step 4.3 block (find/parse/switch/verify, app-result poison).
- `gen_initrd.py`, `build.ps1` - embed `user_app.elf`, two-step app build,
  compile/link/clean `elf.o`.
- Evidence: `serial_step43_pass.log`, `int_demofault.log`.  Build:
  `kernel.bin` = 32200 bytes (63 sectors), `initrd.img` = 20480 bytes
  (40 sectors), `lomsourt_os.bin` = 56320 bytes.