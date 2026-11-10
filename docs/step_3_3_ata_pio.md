# Step 3.3 - ATA/IDE Hard Disk Driver (PIO, LBA28)

Goal: talk to a real disk over the classic ATA bus and prove a full
write->read round-trip survives on real media.

New files:

- `ata.h`   - primary-channel register map, status bits, command codes,
              LBA28 drive-select encoding, API
- `ata.c`   - PIO implementation
- `kernel.c`- IDENTIFY + LBA-100 write/read verify, inserted in `kernel_main`
              between the Step 3.2 PIT proof and the worker spawn
- `build.ps1` - added `ata.c -> ata.o` (16 objects), images 22528 B

## ATA hardware this driver touches

The primary IDE channel lives in the legacy ISA I/O space at `0x1F0..0x1F7`:

| Register          | Port  | Width   | Use in this driver                                  |
|-------------------|-------|---------|------------------------------------------------------|
| Data              | 0x1F0 | 16-bit  | sector payload FIFO (inw/outw)                       |
| Error/Features    | 0x1F1 | 8-bit   | (read error on failure; unused otherwise)            |
| Sector Count      | 0x1F2 | 8-bit   | 1 (we transfer a single sector per command)          |
| LBA Low           | 0x1F3 | 8-bit   | lba bits [7:0]                                       |
| LBA Mid           | 0x1F4 | 8-bit   | lba bits [15:8]                                      |
| LBA High          | 0x1F5 | 8-bit   | lba bits [23:16]                                     |
| Drive/Head        | 0x1F6 | 8-bit   | 0xE0 (LBA mode + master) OR lba bits [27:24]         |
| Status / Command  | 0x1F7 | 8-bit   | polling target (read) / command latch (write)        |

Status register bits used:

- `BSY 0x80` - controller busy; every other bit is meaningless while set
- `DRDY 0x40` - drive ready to accept a command
- `DRQ 0x08` - data request; 256 words are expected on the Data port
- `ERR 0x01` - the command failed (details land in Error/Features)

Commands issued:

- `0x20` Read Sectors (PIO, LBA28)
- `0x30` Write Sectors (PIO, LBA28)
- `0xEC` Identify Drive
- `0xE7` Cache Flush (after every write, so data is on media before OK)

## LBA28 addressing

A 28-bit LBA reaches 2^28 `* 512 B = 128 GiB`. The three LBA byte ports
hold the low 24 bits; the top nibble of the LBA is OR'ed into the low nibble
of the Drive/Head register on top of the 0xE0 fixed bits:

```
outb(0x1F6, 0xE0 | ((lba >> 24) & 0x0F));
outb(0x1F3, lba >> 0);  outb(0x1F4, lba >> 8);  outb(0x1F5, lba >> 16);
```

so LBA 100 = drive select 0xE0, count 1, LBA ports 0x64/0x00/0x00.

## Command flow and the 400ns settle rule

Every command follows the same skeleton:

1. Poll Status until `BSY == 0 && DRDY == 1` (`ata_wait_ready`).
2. Write Drive/Select, then **wait >= 400 ns** before touching the command
   latch. `ata_iowait()` = four reads of Status (each I/O takes far longer than
   the required turn-around on real hardware; Linux and hobby drivers use the
   same trick).
3. Write Sector Count / LBA[2:0] / Command.
4. Poll Status until `DRQ` sets (`ata_wait_drq`) - the data phase is open.
5. Stream `ATA_SECTOR_WORDS` = 256 sixteen-bit transfers on the Data port.
6. Poll Status until completion; on WRITE, issue `0xE7` Cache Flush next and
   poll again so the PASS verdict is on platter, not in the drive cache.

All poll loops carry a bounded `guard` counter. With no drive installed the
bus returns 0x00 forever, so every wait degrades to -1 instead of hanging the
kernel. The kernel test treats a failed write/read as FAIL but keeps booting.

## 16-bit PIO transfer detail

The Data port is a 16-bit FIFO: one `inw`/`outw` per 16-bit word, 256 words
per 512-byte sector. Each word is little-endian on the wire, so sector byte
`2i+L` comes from word `i` half `L`. IDENTIFY's ASCII fields use the same
two-bytes-per-word packing but with the HIGH byte leading.

## The decode-loop bug this step caught

The IDENTIFY serial/model extraction originally used a SINGLE loop of 20
iterations indexing both the 20-char serial and 40-char model arrays. The two
arrays do not share an index range (serial = words 10..19, model = 27..46), so
the serial writes for words 20..39 walked PAST the serial buffer, out of the
stack frame, and overwrote the callee frame - byte 0x4820554D45512020 (ASCII
from the model string) landed on the saved RBP. The kernel returned from
`ata_init` normally (return address slot was untouched) and faulted on the
first `-36(%rbp)` frame access in `kernel_main`:

```
*** LOMSURT OS - KERNEL PANIC ***
  General Protection           RIP 0000000000100436   VEC #13 ERR 0
  RBP 4820554D45512020 (non-canonical -> #GP(0))
```

Diagnosis chain: identical at -O1/-O2 (ruled out codegen), instrumental trace
showed RBP healthy before and ASCII after `ata_init`, and monitor
disassembly (`x/i` at 0x103150) proved `ata_init` itself restores RBP. Then a
close re-read of the loop semantics found the indexing overrun. Fixed with two
separate loops:

```c
for (i = 0; i < 10; i++) { uint16_t s = id[10 + i]; serial[i*2]   = (char)(s >> 8); serial[i*2+1] = (char)(s & 0xFF); }
for (i = 0; i < 20; i++) { uint16_t m = id[27 + i]; model[i*2]    = (char)(m >> 8); model[i*2+1]  = (char)(m & 0xFF); }
```

## Verification (QEMU 11.1.0)

Boot (floppy `lomsourt_os.bin` + raw `ata_disk.img`, 16 MiB, attached with
`-drive file=ata_disk.img,format=raw,if=ide`):

```
===== Step 3.3 : ATA PIO Disk Driver (LBA28) =====
ATA: probing primary master (IDENTIFY 0xEC)...
ATA: drive present: "QM00001             " model "QEMU HARDDISK                           " LBA28 sectors=32768
ATA: sector buffer @ 0xffff800000000030
ATA: writing 512 B to LBA 100 (PIO 0x30)...
ATA: reading LBA 100 back (PIO 0x20)...
ATA: comparing 512 bytes...
ATA LBA 100 Write/Read Verification: PASS
```

- IDENTIFY 0xEC answers with QEMU's emulated disk (serial QM00001, model
  QEMU HARDDISK, 32768 x 512 B LBA28 capacity read from words 60-61).
- 512 bytes maxed with the 0xDEADBEEF pattern per byte index, written to LBA
  100, buffer wiped, read back and byte-compared -> PASS.
- After the test the preemptive RR scheduler keeps running (ticks advance at
  ~100 Hz; line interleave A=262 / B=262 / boot=259 over the soak). The ATA
  poll loops tolerate IRQ0 preemption.
- No-drive boot (no `if=ide` disk): timeouts cleanly
  ("ATA: no drive answered (bus never ready)", W/R FAILED), kernel continues.
- DEMO_FAULT regression (test image): panic dump byte-identical to the Step
  3.2 baseline (Divide Error, RIP 0x7E2C, CS 0x18, SYSTEM HALTED).

Evidence: `serial_ata_demo.log` (full disk-backed boot, 800 lines).

## Build

16 objects now. `lomsourt_os.bin` / `lomsourt_os_test.bin` = 22528 B each,
`[+] Build complete.`