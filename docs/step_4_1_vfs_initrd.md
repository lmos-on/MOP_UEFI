# Step 4.1 - VFS Layer + USTAR Initrd (evidence & fix log)

## Summary
The VFS + USTAR initrd mount is **PASSING**, together with the DEMO_FAULT
regression. Step already verified in QEMU: full serial output + VGA panic
screen captured below.

## Two bugs found and fixed

### Bug 1 (blocking, boot-time #GP `0x102285`) -- loader CHS geometry mismatch

Symptom: kernel crashed immediately with `#GP(0)`, `RIP=0x102285`, registers
full of ASCII, **before** serial init (`serial.log` empty). `-d int` showed the
true fault vector `v=0d` with a shallow stack at `RSP=0x8ffb8`, `RBP=0x8fff0`.

Root cause (proven empirically, not guessed):
- `disk_load` hardcoded an 18 sectors/track / 2 head CHS walk.
- The QEMU 11.1 raw floppy in fact emulates a **2.88 MB drive: 36 sectors per
  track**, 2 heads.  The drive's own CHS->LBA mapping is
  `LBA = (cyl*2 + head)*36 + (sector-1)`.
- For LBA 0..17 both interpretations agree (head 0, sectors 1..18).  The walker
  broke at the FIRST head boundary: its `C0H1S1` request returned the drive's
  LBA 36 (C1H0S1) content.  Memory forensics: the staging slot for LBA 18
  (requested C0H1S1) contained the image run from LBA 36; slot LBA 19 held
  LBA 37; etc.  All head-1/cylinder reads were offset by +18 sectors.
- start64 therefore copied a source/staging blob that was correct for the first
  ~17 sectors and garbage afterward into 0x100000; the kernel executed garbage
  and took an early #GP (the bytes at 0x102285 in the true image are `B0 01`
  inside the PIC ICW writer - an instruction that cannot #GP).

Fix (`boot.asm`):
- Replaced the hardcoded 18-SPT CHS cursor walk with an **LBA -> CHS
  conversion** driven by constants `SPT = 36`, `CYLW = SPT*HEADS = 72`:
  `cyl = lba/72; head = (lba%72)/36; sector = (lba%36)+1`, with the s0-based
  LBA advanced one per sector and the full head/cylinder encoding rebuilt
  (CH = cyl low 8, CL = (cyl>>8&3)<<6 | sector).
- Note: the "obviously cleaner" `INT 0x13 AH=0x08` geometry query **wedges the
  QEMU FDC with an IRQ6 (vector 0x0E) storm** (verified on `-d int`), so the
  geometry is pinned to the measured constants with a comment explaining why.
- The destination pointer BX is preserved through the conversion (an earlier
  draft clobbered it with the cylinder value - caught by inspecting sector
  overflow before it ever ran).
- Fitting into the 510-byte boot sector required moving `MSG_PM` and
  `VGA_CURSOR` from sector 1 into sector 2's spare room.  Sector 1 keeps ~10
  spare bytes; only the harmless `implicit DEFAULT ABS` warning remains.

### Bug 2 (VFS failure) -- `ir_parent()` could not compute the root parent

Symptom: initrd mounted ("7 records, 5 dirs, 9 nodes") but `listing '/'`
showed only `.`/`..`; `hello.txt` and `docs` not found -> FAIL.  (5 dirs/9
nodes vs the correct 4/8 exposed the bogus entry.)

Root cause (`initrd.c`): the old `ir_parent` chopped only *at* the last slash
for paths that HAVE one, but a slash-less top-level path (`hello.txt`) was
returned **unchanged** instead of `""`.  So `hello.txt` was registered as a
bogus directory, and every root-level node (`hello.txt`, `docs/`, `cfg/`,
`empty/`) failed to link under `/` - the child linked under itself or was
orphaned.

Fix: `ir_parent` now copies the path, remembers the index of the LAST `/`,
and NUL-terminates at that index; a path with no `/` yields `""` (root).
Handles empty dirs and trailing slashes symmetrically.

## Verification (QEMU 11.1.0, floppy raw)

### Normal boot - serial (`Step 4.1` block)
```
===== Step 4.1 : VFS Layer + USTAR Initrd =====
initrd: 10240 bytes at 0x60000 (boot info)
initrd: mounted 7 records, 4 dirs, 8 nodes
VFS: '/' root flags=0x2 inode=0
VFS: listing '/' :
  [dir ] /.  ino=0
  [dir ] /..  ino=0
  [dir ] /docs  ino=1
  [dir ] /cfg  ino=2
  [dir ] /empty  ino=3
  [file] /hello.txt  ino=4
VFS: read 105/105 bytes of hello.txt:
Hello from the Lomsourt OS initrd!
VFS + USTAR tar reader online.
Path lookup and file read verified.
VFS: hello.txt content verified - PASS
VFS: listing '/docs' :
  [dir ] /docs/.  ino=1
  [dir ] /docs/..  ino=0
  [file] /docs/README.txt  ino=5
  [file] /docs/todo.txt  ino=6
VFS: read 95 bytes of /docs/README.txt
Lomsourt OS - documentation placeholder.
Nested-directory lookup proof (docs -> README.txt).
VFS: missing.txt -> NULL (negative lookup OK)
VFS Initrd Verification: PASS
```
The full serial log (from kprintf self-check through the preemptive
scheduler demo) is in `serial.log`.  Build sizes: `kernel.bin` = 26350 bytes
(52 sectors), `initrd.img` = 10240 bytes (20 sectors),
`lomsourt_os.bin` = 40448 bytes (78 LBA sectors).

### DEMO_FAULT regression - VGA panic screen (0000000000007e2c)
```
*** LOMSURT OS - KERNEL PANIC ***
Divide Error
RIP : 0000000000007E2C
CS  : 0000000000000018
RFLG: 0000000000010046
CR2 : 0000000000000000
RAX 0000000000000000RBX ...
...
VEC #0  ERR 0000000000000000
SYSTEM HALTED - INTERRUPTS DISABLED
```
QEMU stays alive (IDT caught #DE, machine parked) - no triple fault, no reset.

## Files touched this step
- `boot.asm` - corrected LBA->CHS `disk_load` (SPT=36/2 heads), moved
  `MSG_PM`/`VGA_CURSOR` to sector 2.
- `initrd.c` - `ir_parent()` fix.
- `initrd.h`, `vfs.c`, `vfs.h`, `kernel.c`, `gen_initrd.py`, `build.ps1`,
  `linker.ld`, `heap.c` - Step 4.1 implementation (compile-clean).
- `kernel.bin`, `lomsourt_os.bin`, `lomsourt_os_test.bin`, `initrd.img`,
  `serial.log` - build/evidence artifacts.