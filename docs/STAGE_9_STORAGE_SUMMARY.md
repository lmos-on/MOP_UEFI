# Stage 9 — Storage and FAT32 Summary (Steps 9.1 → 9.3)

Lomsourt OS grew persistent storage: a polling AHCI/SATA DMA driver over PCI
discovery and ABAR MMIO, a FAT32 volume driver (BPB parse, cluster chains,
directory management, dynamic allocation, file read/write), a `mkfat32.py`
image formatter, and shell commands (`lsfat`, `catfat`, `writefat`) — all
verified live against a QEMU AHCI disk with zero compilation warnings
(`-Wall -Wextra`). Per-step design notes: `docs/step_9_1_ahci.md`,
`docs/step_9_2_fat32.md`, `docs/step_9_3_fat32_write.md`.

## 1. Architecture Overview: AHCI SATA (`ahci.h` / `ahci.c`)

- **PCI discovery** (`ahci_init`): walks buses 0..255 x slots 0..31
  (multifunction-aware via header-type bit 7), latches the first class
  `0x01` / subclass `0x06` device, and forces PCI COMMAND `| 0x06`
  (MEM + BUS MASTER — the Step 7.1 e1000 lesson: without mastering the
  controller cannot DMA).
- **MMIO ABAR mapping**: BAR5 (config `0x24`, masked `~0xF`) mapped 1:1 with
  `vmm_map_page` (2 pages / 8 KiB covering registers `0x000..0x8FF+`), then
  `GHC.AE` (bit 31) enables AHCI mode. `CAP/VS/PI` logged for the record.
- **DMA command list & FIS configuration** (`ahci_port_rebase`): every `PI`
  port with SATA signature `0x00000101` and `SSTS.DET == 3` is rebased —
  engine stopped (`ST|FRE` clear, poll `CR|FR == 0`), three zeroed PMM pages
  allocated (command list / received FIS / one command table; page alignment
  covers the 1K/256/128 requirements), slot 0 wired to its table,
  `CLB/CLBU` + `FB/FBU` programmed (high halves 0 — 32-bit QEMU DMA),
  `SERR`/`IS` cleared, engine restarted (`FRE` + `ST`).
- **LBA48 read/write** (`ahci_transfer`, one polled slot 0, no interrupts):
  wait `TFD.BSY|DRQ == 0`, build the PRDT (one entry per 4 KiB VA chunk via
  `vmm_resolve()`, so heap higher-half buffers work; `count` in
  `1..AHCI_PRDT_MAX`), H2D FIS (`0x27`, `C=1`) with ATA `0x25` READ DMA EXT
  / `0x35` WRITE DMA EXT, LBA48 bytes, sector count; issue `CI`, poll clear,
  check `TFES`/`TFD.ERR`. Wrappers: `ahci_read_sectors()`,
  `ahci_write_sectors()`, `ahci_first_port()`.

## 2. FAT32 Driver Design (`fat32.h` / `fat32.c`)

- **BPB boot sector parsing** (`fat32_init`): DMA-reads LBA 0 through the
  AHCI engine, validates `0x55AA`, rejects non-512 B sectors and insane
  geometry, latches `fat_start_lba = reserved`,
  `data_start_lba = reserved + fats*fatsz`, root cluster, total sectors.
- **Auto-detection (superfloppy vs MBR)**: `"FAT32"` at offset 82 means the
  boot sector is LBA 0; otherwise LBA 0 is parsed as an MBR and the first
  `0x0B`/`0x0C` partition offset becomes the boot LBA (re-read, re-validated).
- **Cluster chain navigation**: `fat32_get_next_cluster()` (`cluster*4`
  into FAT #0, masked `0x0FFFFFFF`, EOC at `>= 0x0FFFFFF8`);
  `fat32_read/write_cluster()` (`data_start + (cluster-2)*spc`, single DMA
  call); `fat32_find_entry()` (8.3 image, case-insensitive, skips `0xE5`/LFN,
  `0x00` ends the scan); `fat32_read_file()` (chain-following load, refuses
  directories, errors instead of truncating).
- **Dynamic allocation** (`fat32_alloc_cluster`): linear FAT #0 scan from
  cluster 2 (sector-cached) for `0x00000000`, claims as `0x0FFFFFFF` in
  every FAT copy (read-modify-write per copy, upper nibble preserved),
  zeroes the data cluster, returns it (0 when full/error, with unwind).
- **Directory entry management** (`fat32_locate` + `fat32_create_entry`):
  hit returns `(dir_cl, index)`; miss returns the first `0x00`/`0xE5` slot;
  a full directory is extended by one alloc'd (hence zeroed) cluster linked
  from the old tail. `fat32_write_file()` reshapes the chain to exactly
  `ceil(size/clbytes)` (surplus freed, shortfall alloc'd with old-tail-EOC
  unwind, size 0 frees all and stores cluster 0), streams the payload with
  zero-padded tail (data-first, FAT-second, directory-last — a torn write
  leaks at most a cluster), then creates or in-place updates the entry.
- Limits (documented in `fat32.h`): 512 B sectors, 8.3 short names,
  root-directory files only, no LFN/subdirectory traversal, no FSInfo
  free-count maintenance (allocation scans the FAT), 256-cluster work list.

## 3. Verification & Testing (`kernel.c` boot blocks + shell)

Boot self-tests run in order on the boot task (each advisory when its
prerequisite is absent — the shell stays reachable):

```
Step 9.1: ahci_init() -> first port -> DMA-read LBA 0 into a PMM page
          -> sec[510]==0x55 && sec[511]==0xAA -> PASS
Step 9.2: fat32_init(port) -> BPB parse -> PASS (root cluster 2)
          -> fat32_find_entry("TEST.TXT") size=17 cl=3 -> PASS
          -> fat32_read_file("TEST.TXT") == "LOMSOURT-FAT32-OK" (17 B) -> PASS
Step 9.3: fat32_write_file("NEW.TXT", "LOMSOURT-WRITE-PASS", 19) -> PASS
          -> read-back, 19-byte exact match -> PASS
```

Shell (all refuse cleanly when the volume is not mounted): `lsfat` walks the
root chain (`size  cl=start  NAME.EXT` per entry, `<DIR>` for directories,
file/dir summary); `catfat <file>` loads (64 KiB heap buffer) and prints
printable bytes; `writefat <file> <text>` creates/overwrites (single-word
text, 1..65536 bytes, reports bytes written). The Step 9.1 MBR check doubles
as the FAT32 boot-sector check (`0x55AA` in both).

## 4. Codebase Inventory & Build Updates

| File | Role |
|------|------|
| `ahci.h` | HBA structs (`hba_mem_t`, `hba_port_t`, `hba_cmd_header_t`, `hba_cmd_tbl_t`, `fis_reg_h2d_t`), `0x25`/`0x35`, API |
| `ahci.c` | PCI discovery, ABAR map, port rebase, slot-0 LBA48 DMA engine |
| `fat32.h` | Packed `fat32_bpb_t` / `fat32_dir_entry_t`, attr bits, read + write API, limits |
| `fat32.c` | BPB/MBR detect, FAT walk, cluster/file read, alloc, slot locate, entry create, file write |
| `mkfat32.py` | Formats `build/disk.img`: 64 MiB superfloppy, `spc=1`, 2×1024-sector FATs, data at LBA 2080, root = cluster 2 (`TEST    TXT`, 17 B), payload at cluster 3, FSInfo + backup boot sector |
| `kernel.c` | Step 9.1 / 9.2 / 9.3 blocks after 7.2 (init, LBA-0, BPB, TEST.TXT, NEW.TXT verdicts) |
| `shell.c` | `lsfat` / `catfat` / `writefat` commands + `help` lines + dispatch |
| `build.ps1` | Compiles/links/cleans `ahci.o`, `fat32.o`; reformats `build/disk.img` via `mkfat32.py` every build (deterministic volume — host writes never persist; edit `mkfat32.py` for fixtures) |
| `run.ps1` | QEMU AHCI chain (formats `build/disk.img` via `mkfat32.py` when missing): `-drive id=disk,file=build/disk.img,if=none,format=raw -device ahci,id=ahci -device ide-hd,drive=disk,bus=ahci.0` |
| `docs/step_9_1_ahci.md`, `docs/step_9_2_fat32.md`, `docs/step_9_3_fat32_write.md` | Per-step design notes |
| `docs/STAGE_9_STORAGE_SUMMARY.md` | This file |

```
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1
# QEMU: -drive format=raw,file=build/lomsourt.img,if=floppy
#       -drive id=disk,file=build/disk.img,if=none,format=raw
#       -device ahci,id=ahci -device ide-hd,drive=disk,bus=ahci.0
#       -net nic,model=e1000 -net user -serial stdio -monitor null
```
