# Step 9.1 - AHCI / SATA Controller Driver & Sector DMA Read

Goal: disk hardware discovery and low-level sector DMA over AHCI/SATA.
`ahci.c` scans PCI for class `01` / subclass `06`, maps BAR5 (ABAR), rebases
active SATA ports (signature `0x00000101`) with DMA-safe command lists, and
implements 48-bit LBA sector read/write (ATA `0x25` READ DMA EXT / `0x35`
WRITE DMA EXT). `kernel.c` runs `ahci_init()` at boot, DMA-reads LBA 0, and
checks the MBR signature (`0x55`/`0xAA` at 510-511) for the PASS verdict.

New files:

- `ahci.h` / `ahci.c` - HBA structs, PCI discovery, port setup, LBA DMA
- `docs/step_9_1_ahci.md` - this file

Modified files:

- `kernel.c` - Step 9.1 block after 7.2: `ahci_init()`, LBA-0 read, MBR verdict
- `build.ps1` - compiles/links/cleans `ahci.o`; creates `build/disk.img`
  (64 MiB, MBR signature pre-stamped) when missing
- `run.ps1` - QEMU gains the AHCI disk chain (creates `build/disk.img` when
  missing):
  `-drive id=disk,file=build/disk.img,if=none,format=raw -device ahci,id=ahci
  -device ide-hd,drive=disk,bus=ahci.0`

## PCI discovery & MMIO mapping (see ahci.c `ahci_init`)

The scan walks buses 0..255 x slots 0..31 (multifunction-aware via
header-type bit 7) reading config `0x08` for class/subclass, latching the
first `01:06` device. PCI COMMAND is forced `| 0x06` (MEM + BUS MASTER -
same lesson as the e1000 bring-up: without mastering the controller cannot
DMA). BAR5 (config `0x24`, masked `~0xF`) is the ABAR phys; two pages
(8 KiB, covering registers `0x000..0x8FF+`) are mapped 1:1 with
`vmm_map_page`, then `GHC.AE` (bit 31) enables AHCI mode. `CAP/VS/PI` are
logged for the record.

## Port setup & DMA allocation (see `ahci_port_rebase`)

For every `PI` bit set, the driver logs `SIG/SSTS/SCTL/CMD` and keeps only
SATA drives (`PxSIG == 0x00000101`) with a live device (`SSTS.DET == 3`).
Each kept port is rebased:

1. Stop the engine: clear `PxCMD.ST|FRE`, poll `CR|FR == 0` (bounded spin).
2. Allocate three PMM pages (zeroed; page alignment satisfies the 1K/256/128
   requirements): command list (32 headers, 1 KiB), received FIS (256 B),
   one command table (CFIS + PRDT).
3. Wire slot 0's header to its table, program `CLB/CLBU` + `FB/FBU`
   (high halves 0 - 32-bit QEMU DMA, RAM is < 4 GiB), clear `SERR`/`IS`,
   then set `FRE` + `ST`.

Per-port state (`s_clb/s_ct/s_fb/s_port_ok`) is static; RAW slot release on
failure simply skips the port.

## LBA sector DMA (see `ahci_transfer`)

One command slot (slot 0) per port, polled - no interrupts:

1. Poll `PxTFD` until `BSY|DRQ == 0`.
2. Zero the command table; build the PRDT over `buf`: one entry per 4 KiB VA
   chunk (each page resolved with `vmm_resolve()`, identity fallback for low
   RAM), so heap (higher-half) buffers work. `count` is clamped to
   `1..AHCI_PRDT_MAX` (8 entries = up to 4 KiB contiguous-safe payload).
3. Header: `CFL = sizeof(FIS)/4`, `W` = read/write, `PRDTL` = entry count.
   H2D FIS (`0x27`, `C=1`): command `0x25`/`0x35`, LBA mode (`device 1<<6`),
   LBA48 bytes `lba0..lba5`, sector `countl/counth`.
4. `PxIS = all-1`, `PxCI = 1<<0`, poll `CI` clear (bounded spin); `TFES`
   or `TFD.ERR` set means `-1`, else `0`.

`ahci_read_sectors()` / `ahci_write_sectors()` are thin wrappers;
`ahci_first_port()` returns the first ready port.

## Kernel integration & test (see kernel.c)

The Step 9.1 block runs after 7.2 on the boot task (interrupts already on):

```
ahci_init() -> ahci_first_port() -> pmm_alloc_block() (DMA-safe, identity)
  -> ahci_read_sectors(port, 0, 1, sec) -> check sec[510]==0x55, sec[511]==0xAA
```

Missing HBA/ports is advisory (`skipped - attach AHCI disk`); the shell stays
reachable. The data path is scrub-free by construction: the DMA page is fresh
from the PMM, so `0x55AA` can only arrive over SATA DMA.

## Build & run

```
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1
# run.ps1 runs QEMU with:
#   -drive format=raw,file=build/lomsourt.img,if=floppy
#   -drive id=disk,file=build/disk.img,if=none,format=raw
#   -device ahci,id=ahci -device ide-hd,drive=disk,bus=ahci.0
#   -net nic,model=e1000 -net user -serial stdio -monitor null
```

`build/disk.img` (64 MiB, zeroed, MBR signature stamped) is created by both
scripts when absent, so a clean checkout still boots straight to PASS.

## Expected serial excerpt (elided)

```
===== Step 9.1 : AHCI SATA + LBA DMA Read =====
AHCI: scanning PCI for class 01:06 (SATA AHCI)...
AHCI: PCI HBA at 0:4.0
AHCI: PCI COMMAND before = 0x103
AHCI: PCI COMMAND after  = 0x107
AHCI: ABAR phys 0xfebc1000 (BAR5 raw 0xfebc1004)
AHCI: GHC=0x80000000 CAP=0x... VS=0x... PI=0x1
AHCI: port 0 SIG=0x101 SSTS=0x123 SCTL=0x300 CMD=0x...
AHCI: port 0 DMA up (CLB=0x... FB=0x... CT=0x... CMD=0x...)
AHCI: 1 active port(s) ready
Step 9.1: LBA 0 read OK (port 0), first 16 B: 0 0 ... 0
Step 9.1: MBR sig [510]=0x55 [511]=0xaa -> PASS
```

Exact `CAP/VS/CMD` values depend on the QEMU version; `PI` is `0x1` with the
single `ide-hd,bus=ahci.0` disk above (one active port).

## Notes

- Polling-only by design (no AHCI interrupts); every poll loop is bounded so
  a missing device degrades to `-1`, never a stall.
- DMA buffers for CLB/FB/CT must be < 4 GiB physical (PMM low RAM satisfies
  this); data buffers may be any mapped VA via `vmm_resolve()`.
- `ATA LBA 100 Write/Read Verification: FAIL` (Step 3.3, PIO IDE) is
  unaffected - that path needs `-drive ...,if=ide` and is independent of AHCI.
