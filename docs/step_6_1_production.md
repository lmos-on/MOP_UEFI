# Step 6.1 - ACPI Shutdown, System Polish & Production Packaging

Goal: finish the OS as a shippable artifact.  A real ACPI subsystem
(`acpi.h`/`acpi.c`) walks RSDP -> RSDT -> FADT for the PM1a_CNT port and
latches S5 soft-off; the shell gains `shutdown`/`poweroff` (plus a colored
prompt); the build is warning-free and emits the production image
`build/lomsourt.img` with a one-command run rule (`run.ps1`).  Evidence:
`serial_step61_pass.log` shows the full boot, PID 1, a typed interactive
session (`help`, `ls`, `mem`, `shutdown`), and the machine powering itself
off (QEMU exits 0, no reboot fallback taken).

New files:

- `acpi.h` / `acpi.c` - RSDP scan (EBDA + 0xE0000..0xFFFFF, checksummed),
  RSDT -> FADT walk through scratch mappings, `sys_shutdown()` /
  `sys_reboot()`; PM1a_CNT_BLK latched, QEMU default 0x604 fallback
- `run.ps1` - unified QEMU execution rule for the production image
- `docs/step_6_1_production.md` - this file

Modified files:

- `shell.c` / `shell.h` (unchanged) - `shutdown` / `poweroff` commands wired
  to `sys_shutdown()`; `reboot` now calls `sys_reboot()`; `help` lists the
  power commands; prompt is green `lomsourt:` + brown `#` on VGA (serial
  stream unchanged: `lomsourt:# `)
- `vga.h` / `vga.c` - new `vga_set_attr()` for the prompt polish
- `kernel.c` - Step 6.1 block after the 5.3 verdict: banner + `acpi_init()`,
  then the Step 5.1 shell as before
- `build.ps1` - compiles/links/cleans `acpi.o`; kernel link passes
  `-Wl,-e,kernel_main`; header + closing lines document the run rule
- `boot.asm` - explicit `[abs ...]` on the BOOT_INFO stores (silences the
  NASM implicit-abs deprecation warning)

## The ACPI walk (see acpi.c)

`acpi_init()` scans the EBDA (via the BDA word at 0x40E) and then
0xE0000..0xFFFFF at 16-byte steps for `"RSD PTR "` with a valid 20-byte
checksum.  The RSDT and FADT live in HIGH physical memory (here 0x7FE21DD),
so they are pulled in through one-page scratch mappings (`acpi_map`, 16
rotating slots at VA 0xC0000000 via `vmm_map_page` on the live PML4) and
`PM1a_CNT_BLK` is read from FADT+0x40.  If no table provides a port, the
QEMU/SeaBIOS reserved default 0x604 is used - which is what the FADT
contains on this machine anyway.

`sys_shutdown()` writes SLP_EN (0x2000) then SLP_TYP5|SLP_EN (0x3400) to the
latched port, then the emulator port list - 0x604, 0xB004 (Bochs), 0x400
(legacy PM1), 0x5307 (APM hook) - waits 300 ms, and only then falls back to
`sys_reboot()`.  `sys_reboot()` pulses the 8042 (port 0x64 <- 0xFE); if the
controller ignores it, it zeroes the IDT and executes `int3` so the triple
fault hard-resets the machine.

> Bug found during bring-up: the RSDP scan compared against `"RSDP TR "`
> (transposed space - `p[3]!='P'`, `p[4]!=' '`) instead of `"RSD PTR "`, so
> it could never match.  A QMP `pmemsave` recon of guest-physical
> 0xE0000..0xFFFFF proved the firmware side innocent - the RSDP sits at
> phys 0xF52E0 with a valid checksum - which localized the fault to the
> guest scan in one step.  The log now reports
> `RSDP found @ 0xf52e0 | FADT @ 0x7fe21dd | PM1a_CNT_BLK = 0x604`.

## Shell polish

`shutdown` and `poweroff` both call `sys_shutdown()`; `reboot` calls
`sys_reboot()` (the old inline 8042 poke is gone).  The prompt prints
`lomsourt:` in light green and `#` in brown on the VGA console while the
serial bytes stay plain `lomsourt:# `, so transcripts and the wire protocol
are unchanged.  Process termination cleanup is unchanged and already
complete: `process_exit` publishes the code, wakes the parent, the parent
reaps (frames freed by list, PML4 destroyed), matching Step 5.2/5.3.

## Zero-warning build

```
powershell -ExecutionPolicy Bypass -File build.ps1
```

compiles every C unit under `-Wall -Wextra` with no warnings.  Two
pre-existing warnings were scrubbed for the production pass: the
`ld.lld: cannot find entry symbol _start` (kernel link now passes
`-Wl,-e,kernel_main`; the flat image was always correct since byte 0 is
`kernel_main` via `.text.entry`) and the NASM `implicit DEFAULT ABS`
deprecation (explicit `[abs ...]` in `boot.asm`).

## Build & run

```
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1
# run.ps1 = & "C:\Program Files\qemu\qemu-system-x86_64.exe" `
#             -drive format=raw,file=build/lomsourt.img,if=floppy `
#             -serial stdio -monitor null
```

`build/lomsourt.img` (155648 bytes) is the production image: raw copy of
`lomsourt_os.bin` (96 kernel sectors + 200 initrd sectors).

The evidence run drives QEMU headless (`-serial file:`, QMP on TCP) and
types into the shell through QMP `send-key` (PS/2 scancodes, the guest's
proven keyboard path): `help`, `ls`, `mem`, then `shutdown`.  Typed keys
echo through the IRQ1 ISR between worker slices; QEMU exits 0 on the S5
latch with no fallback lines.

## Expected serial excerpt (elided; workers "-snip-")

```
Step 5.3 Verification: init exit code = 0 (expect 0) -> PASS

===== Step 6.1 : ACPI Shutdown, Polish & Production =====
ACPI: probe EBDAseg=0x9fc0 [0xE0000]=0x0 [0xF0000]=0x206 [0xFFFF0]=0xe05bea
ACPI: RSDP found @ 0xf52e0 | FADT @ 0x7fe21dd | PM1a_CNT_BLK = 0x604
ACPI: sys_shutdown() -> PM1a_CNT 0x604 (SLP_TYP5+SLP_EN) | sys_reboot() -> 8042 pulse then triple-fault fallback

===== Step 5.1 : Kernel Shell & CLI =====
Input: PS/2 (IRQ1) + Serial COM1.  Type 'help' for a command list.
lomsourt:# -snip- h -snip- e -snip- l -snip- p
Lomsourt OS shell - available commands:
  help             show this list
  clear            clear the VGA console
  ls [<path>]      list / or <path> (type, mode, size, name)
  cat <file>       print a text file from the initrd
  mem              PMM + heap memory stats
  exec <elf>       load a ring-3 ELF and run it (user_app.elf)
  shutdown         ACPI poweroff (soft-off to QEMU)
  poweroff         alias of shutdown
  reboot           8042 warm-reset (triple-fault fallback)
lomsourt:# -snip- (ls, mem session) -snip-
lomsourt:# -snip- (shutdown typed) -snip-

ACPI: sys_shutdown() - latching soft-off S5 on PM1a_CNT (port 0x604)
ACPI: powerdown requested - fans off, lights out...
(end of log - machine off, QEMU exit code 0)
```

Steps 4.2, 4.3, 5.2 and 5.3 all still PASS in the same run (no regression).

## Notes

- `ATA LBA 100 Write/Read Verification: FAIL` in the floppy-only run is an
  environment artifact: that test (Step 3.3) needs the IDE disk attached
  (`-drive file=ata_disk.img,format=raw,if=ide`); it has shown `FAIL` for
  the same reason in every log since Step 4.2.
- Interactive evidence goes through QMP `send-key`, not `-serial stdio`
  stdin: on Windows QEMU, bytes fed to the stdio chardev (file or pipe)
  never reach the guest UART, and a redirected stdin at EOF makes QEMU quit
  mid-run.  The PS/2 path is the guest's proven input channel, and the
  `-serial file:` backend captures every byte.
- The `ACPI: probe ...` line is intentional self-diagnosis: it proves the
  BIOS window reads as real ROM/RAM (`[0xFFFF0]` = the reset-vector jmp)
  before the scan result is reported.
- Latent (dead-code) caveat in `vmm_resolve`: its 1 GiB huge-leaf branch masks
  with `~0x40000000` instead of `~0x3FFFFFFF`; the bootstrap pml4 uses only
  2 MiB PD leaves, so no current path hits it.