# Step 9.2 - FAT32 Driver & Directory Parser

Goal: a read-only FAT32 volume on top of the Step 9.1 AHCI DMA engine.
`fat32.c` parses the BPB, walks FAT cluster chains, scans short-name
directory entries, and loads whole files; the shell gains `lsfat` (root
listing) and `catfat <file>` (print a volume file); `kernel.c` self-tests
BPB parse, root lookup, and the `TEST.TXT` payload (`LOMSOURT-FAT32-OK`).

New files:

- `fat32.h` / `fat32.c` - BPB/dir structs, init, FAT walk, cluster/file reads
- `mkfat32.py` - formats `build/disk.img` as a FAT32 superfloppy + TEST.TXT
- `docs/step_9_2_fat32.md` - this file

Modified files:

- `kernel.c` - Step 9.2 block after 9.1: `fat32_init()`, root lookup,
  `fat32_read_file("TEST.TXT")` content-match verdict
- `shell.c` - `lsfat` / `catfat` commands + `help` lines + dispatch
- `build.ps1` - compiles/links/cleans `fat32.o`; formats `build/disk.img`
  via `mkfat32.py` on every build (deterministic test volume)
- `run.ps1` - missing `build/disk.img` is formatted via `mkfat32.py`
  (was: blank image with only the MBR signature)

## Volume layout (see mkfat32.py)

64 MiB superfloppy (partition-less, 131072 x 512 B sectors, 1 sector per
cluster, so one cluster = one DMA sector): LBA 0 = FAT32 boot sector (BPB +
`0x55AA`, which also satisfies the Step 9.1 MBR-signature check), LBA 1 =
FSInfo, LBA 6 = backup boot sector, LBA 32.. = two 1024-sector FATs, data
region from LBA 2080 (cluster 2 = root directory holding the `TEST    TXT`
entry, cluster 3 = the 17-byte `LOMSOURT-FAT32-OK` payload, both FAT entries
`0x0FFFFFFF` = end-of-chain).

## Driver design (see fat32.c)

All disk I/O funnels through `ahci_read_sectors()` in whole-sector units;
cluster reads are single DMA calls (`count = sectors_per_cluster <= 8`, the
AHCI PRDT cap). One static BSS scratch sector serves FAT-entry reads (the
AHCI layer resolves its phys per page, so higher-half is fine);
cluster-sized directory windows are `kmalloc`'d per call and freed before
return, so nothing pins the heap.

- `fat32_init(port)`: reads LBA 0, checks `0x55AA`, then superfloppy-vs-MBR
  detection - `"FAT32"` at offset 82 means the boot sector is LBA 0,
  otherwise LBA 0 is parsed as an MBR and the first `0x0B`/`0x0C` partition
  offset becomes the boot LBA (whose own boot sector is re-read and
  re-validated). Rejects non-512 B sectors and insane geometry
  (`spc == 0 /> 8`, no FATs, zero FAT size, `root < 2`), then latches
  `fat_start_lba = reserved`, `data_start_lba = reserved + fats*fatsz`,
  `root_cluster`, and sets `g_fat32_ready`.
- `fat32_get_next_cluster()`: `fat_off = cluster*4`,
  `fat_sec = fat_start + fat_off/512`, one sector read, entry masked
  `0x0FFFFFFF`. Returns 0 on error (clusters 0/1 are never valid).
- `fat32_read_cluster()`: `lba = data_start + (cluster-2)*spc`, one DMA call.
- `fat32_find_entry()`: builds an 11-char 8.3 image (`TEST.TXT` ->
  `TEST    TXT`, case-insensitive), walks the directory cluster chain entry
  by entry (32 B slots): `0x00` ends the scan, `0xE5` skips deleted,
  `0x0F` skips LFN parts; copies out the first exact match.
- `fat32_read_file()`: resolves via the root chain, refuses directories,
  returns 0 immediately for empty files, errors (never truncates) when
  `size > max_size`, then follows the chain copying each cluster until
  `size` bytes land. Returns bytes copied or -1.

Limits (in `fat32.h`): 512 B sectors, read-only, 8.3 short names, root-chain
lookup only, no LFN, no subdirectory traversal.

## Shell + kernel test

- `lsfat`: walks the root chain printing `size  cl=start  NAME.EXT` per
  entry (`<DIR>` for directories; volume-label entries hidden), then a
  `N file(s), M dir(s)` summary. Reports `not mounted` when
  `g_fat32_ready == 0`.
- `catfat <file>`: loads via `fat32_read_file()` into a lazily allocated
  64 KiB static heap buffer and prints printable bytes (same filter as
  `cat`). Missing/failed reads report `not found or read error`.
- `kernel.c` Step 9.2 block (after 9.1, before the shell): `fat32_init()`
  on the first AHCI port -> BPB PASS log with the root cluster ->
  `fat32_find_entry("TEST.TXT")` size/cluster log -> 4 KiB
  `fat32_read_file()` + 17-byte exact match against `LOMSOURT-FAT32-OK`.
  No AHCI port / failed init degrades to advisory logs; the shell stays up.

## Build & run

```
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1
# build.ps1 formats build/disk.img via mkfat32.py, then the usual chain;
# run.ps1 adds:
#   -drive id=disk,file=build/disk.img,if=none,format=raw
#   -device ahci,id=ahci -device ide-hd,drive=disk,bus=ahci.0
```

## Expected serial excerpt (elided)

```
===== Step 9.2 : FAT32 Filesystem =====
FAT32: BPB part_lba=0 spc=1 res=32 fats=2 fatsz=1024 root=2 total=131072
FAT32: fat_lba=32 data_lba=2080
Step 9.2: BPB parse -> PASS (root cluster 2)
Step 9.2: root lookup TEST.TXT size=17 cl=3 -> PASS
Step 9.2: catfat TEST.TXT (17 bytes): "LOMSOURT-FAT32-OK"
Step 9.2: content match -> PASS
```

At the shell: `lsfat` lists `17  cl=3  TEST.TXT`; `catfat TEST.TXT` prints
`LOMSOURT-FAT32-OK`.

## Notes

- The Step 9.1 block is untouched and still passes first: the FAT32 boot
  sector's `0x55AA` doubles as its MBR signature.
- `build/disk.img` is reformatted on every build, so host-side edits to the
  image never persist - edit `mkfat32.py` to add test files.
