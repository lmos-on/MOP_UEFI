# Step 5.3 - Userspace libc + /bin/init (PID 1)

Goal: give user processes a real runtime instead of raw inline `syscall`s.  A
tiny freestanding libc (`libc/`) - buffered printf, first-fit malloc/free over
a BSS arena, strlen/strcmp/memcpy/memset, read/write - is statically linked
into two binaries packed into `initrd/bin/`.  The kernel reseeds the process
pid counter to 1, spawns `bin/init.elf` as PID 1, and init drives the whole
flow: report its own PID through SYS_GETPID, demo the heap, fork a child that
SYS_EXEC's into `bin/payload.elf` (the FIRST real exec), wait for it (expecting
exit 42), print the reaped status and exit 0.  The kernel reports
`Step 5.3 Verification: init exit code = 0 -> PASS`.

New files:

- `libc/syscall.h` / `libc/syscall.c` - user-side syscall numbers + one
  `syscall4` trampoline (RAX=num, RDI/RSI/RDX = a1/a2/a3)
- `libc/stdio.h` / `libc/stdio.c` - 512-byte buffered `printf` (`%c %s %d %u %x
  %p %ld %lu %lx %lld %llu %llx %%`), `putchar`, `puts`, `read`, `write`; one
  SYS_WRITE per printf call
- `libc/stdlib.h` / `libc/stdlib.c` - first-fit free-list allocator over a
  64 KiB `__attribute__((aligned(16)))` BSS arena; 16-byte alignment, splitting,
  address-sorted free + coalescing
- `libc/string.h` / `libc/string.c` - strlen / strcmp / memset / memcpy
- `bin/init.c` - PID 1: printf/malloc/strlen demos, fork, wait-for-child, exit 0
- `bin/payload.c` - PID 2 after exec: strlen/strcmp/malloc-write/read(EOF) demos,
  exit 42
- `docs/step_5_3_libc_init.md` - this file

Modified files:

- `syscall.h` / `syscall.c`   - SYS_READ (1) added in the historical slot,
  SYS_GETPID (6); `do_read` (stdin EOF, no console-input path yet) and
  `do_getpid` wired into the dispatch switch
- `vfs.h` / `vfs.c`           - `vfs_resolve(root, "bin/init.elf")`: '/'-split
  path lookup reusing the existing single-hot `finddir`
- `process.h` / `process.c`   - `process_reset_pids()`, `g_init_proc` +
  `process_init_done` hooks; spawn/exec now resolve nested `bin/...` paths
- `kernel.c`                  - Step 5.3 block after the 5.2 verdict: reset pids,
  spawn `bin/init.elf`, busy-wait on `process_init_done`, print the verdict,
  then hand to the Step 5.1 shell
- `gen_initrd.py`             - "bin/" directory + `bin/init.elf`,
  `bin/payload.elf` entries
- `build.ps1`                 - libc objects compiled once and statically
  linked into `init.elf`/`payload.elf` (both before gen_initrd);
  emits `build/lomsourt.img` (raw copy of the floppy image)

## Why a libc now

Steps 4.2/4.3/5.2 used hand-inlined `syscall`s because there was nothing else.
A process world needs a runtime: formatted output, a heap, strings.  The libc
is deliberately tiny but real - first-fit allocation with split/coalesce is the
same discipline as the kernel's own kmalloc, and `printf` buffers so a whole
line crosses the ring boundary as ONE SYS_WRITE (each user line shows up in
the serial log under a single `[USER] SYS_WRITE` stamp).

## The BSS arena exercises the loader

The 64 KiB arena is a static array, so it lives in `.bss` - the PT_LOAD the
5.3 log shows as `filesz=0 memsz=66080 flags=RW-`.  The Step 4.3 ELF loader's
`p_memsz > p_filesz` path zero-fills it page by page at exec time (per the
loader's original BSS contract).  Each forked/exec'd image gets its own private
copy of that zero-filled arena because the fork clone deep-copies user leaves.

## PID 1

`process_reset_pids()` reseeds the process pid allocator to 1 right before the
5.3 spawn (5.2 keeps the 100+ evidence range).  `bin/init.elf` therefore sees
`getpid() == 1`; its fork child is pid 2, and the exec'd payload still IS pid 2
(exec replaces an image, not a process).

## Exec - the newly-exercised path

SYS_EXEC was implemented in 5.2 but never actually run; 5.3 is its first real
use.  `process_exec_impl` drops the old image's PTEs without freeing, maps the
new ELF through the SAME private PML4 (physical-identity writes), plants a
fresh user stack at `PROC_STACK_TOP - 8` and repoints `u_rip/u_rsp/u_flags`.
The SYS_EXEC return path in `syscall_entry.asm` rebuilds the iretq frame from
those patched task fields, so the child lands directly in `payload.c:main`
with RAX = 0.  Fresh entry, fresh stack, own zero-filled arena: incoming
callee-saved registers are nobody's to rely on, exactly as a fresh process.

## Build & run

```
powershell -ExecutionPolicy Bypass -File build.ps1
"C:\Program Files\qemu\qemu-system-x86_64.exe" ^
  -drive format=raw,file=build/lomsourt.img,if=floppy ^
  -serial stdio -monitor null
```

or for evidence capture:

```
"C:\Program Files\qemu\qemu-system-x86_64.exe" ^
  -m 128 -drive format=raw,file=build/lomsourt.img,if=floppy ^
  -serial file:serial_step53_pass.log -display none -no-reboot
```

`build/lomsourt.img` is the Step 5.3 deliverable: the raw floppy image in the
`build/` directory, byte-identical to `lomsourt_os.bin`.

## Expected serial excerpt (elided; workers "-snip-")

```
Step 5.2 Verification: reaped child exit = 42 -> PASS

===== Step 5.3 : Userspace Libc + /bin/init (PID 1) =====
PROC: pid counter reset - next spawned process is pid 1
ELF: 'init.elf' 32368 bytes: class=64 data=LSB type=EXEC machine=EM_X86_64
ELF: entry=0x800000  5 PT_LOAD headers @ file+0x40  (addr-space pml4=0x315000)
ELF: PT_LOAD vaddr=0x800000 memsz=4882 filesz=4882 flags=R-X -> mapped 0x800000..0x801312
ELF: PT_LOAD vaddr=0x801318 memsz=1644 filesz=1644 flags=R-- -> mapped 0x801000..0x801984
ELF: PT_LOAD vaddr=0x801990 memsz=66080 filesz=0 flags=RW- -> mapped 0x801000..0x811bb0
ELF: mapped 18 unique 4K virtual pages for 'init.elf'
PROC: spawned 'bin/init.elf' pid=1 cr3=0x315000 entry=0x800000 app=[0x800000..0x811bb0] ulist=21
[USER] SYS_WRITE(fd=1, len=60) : init: hello from PID 1 - userspace libc online on Lomsourt
[USER] SYS_WRITE(fd=1, len=49) : init: sizeof engineering demo: strlen("libc")=4
PROC: init 'bin/init.elf' pid=1 loaded at entry=0x800000 - scheduler will run it
PROC: waiting for init (pid 1) to finish...
[USER] SYS_WRITE(fd=1, len=68) : init: malloc(16)=0x801bc0 malloc(48)=0x801be0 malloc(256)=0x801c20
[USER] SYS_WRITE(fd=1, len=56) : init: heap arena hands out increasing addresses - PASS
[USER] SYS_WRITE(fd=1, len=47) : init: free+malloc(48) reuses the block - PASS
PROC: fork: parent pid=1 -> child pid=2 cr3=0x332000 (frame of 0xB00000 parent=0x32f000 child=0x34c000 -> ISOLATED (COW-free copy))
[USER] SYS_WRITE(fd=1, len=47) : init: parent pid=1 waiting for child pid=2...
PROC: wait(): pid 1 sleeping on child exit...
[USER] SYS_WRITE(fd=1, len=52) : init: child alive pid=2 - exec'ing bin/payload.elf
[PROC] SYS_EXEC('bin/payload.elf', '/')
ELF: 'payload.elf' 31408 bytes: ...  (its RW PT_LOAD is filesz=0 memsz=66080 too)
PROC: exec 'bin/payload.elf' pid=2 -> entry=0x800000 rsp=0xb00ff8 (SYS_EXEC return = 0)
[USER] SYS_WRITE(fd=1, len=42) : payload: running as PID 2 under SYS_EXEC
[USER] SYS_WRITE(fd=1, len=49) : payload: strlen("payload")=7 strcmp("a","b")=-1
[USER] SYS_WRITE(fd=1, len=82) : payload: malloc(96)=0x8019d0 holds "ABCDEFGHIJKLMNOPQRSTUVWXYZABCDEF" (32 bytes)
[SYS] read(fd=0, len=1): EOF - no queued console input
[USER] SYS_WRITE(fd=1, len=60) : payload: read(fd=0) -> 0 (0 = EOF, no console input today)
[USER] SYS_WRITE(fd=1, len=37) : payload: work complete - exiting 42
PROC: pid 2 EXIT(code=42) -> ZOMBIE (ppid=1)
PROC:   woke parent pid 1
PROC: wait(): pid 1 reaped child pid 2 (exit=42)
[USER] SYS_WRITE(fd=1, len=61) : init: wait() reaped pid 2 with status 42 (payload exits 42)
[USER] SYS_WRITE(fd=1, len=49) : init: child reaped clean - init done, exiting 0
PROC: pid 1 EXIT(code=0) -> ZOMBIE (ppid=0)

Step 5.3 Verification: init exit code = 0 (expect 0) -> PASS

===== Step 5.1 : Kernel Shell & CLI =====
lomsourt:# [A] n=482344960 ticks=984
```

Steps 4.2, 4.3 and 5.2 still PASS (no regression); the kernel drops back into
the Step 5.1 shell afterwards.

## Notes

- `ATA LBA 100 Write/Read Verification: FAIL` in the floppy-only run is an
  environment artifact: that test (Step 3.3) needs the IDE disk attached
  (`-drive file=ata_disk.img,format=raw,if=ide`); it has shown `FAIL` for the
  same reason in every log since Step 4.2.
- SYS_READ returns EOF (0) for fd=0 because no console-input path feeds a
  process's stdin yet; the payload demos the boundary honestly.  Wiring the
  PS/2 + serial queues into reads is a natural follow-up.
- Each binary statically embeds its own libc (~12 KiB of ELF); a shared
  dynamic loader would be the next big userspace theme.
- Latent (dead-code) caveat in `vmm_resolve`: its 1 GiB huge-leaf branch masks
  with `~0x40000000` instead of `~0x3FFFFFFF`; the bootstrap pml4 uses only
  2 MiB PD leaves, so no current path hits it.