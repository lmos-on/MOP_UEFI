# Step 9.3 - FAT32 File Creation & Cluster Allocation

Goal: persistent file writing on the Step 9.2 FAT32 volume. `fat32.c` gains
free-cluster allocation, 8.3 entry creation (with directory extension), and
`fat32_write_file()` streaming through `ahci_write_sectors()`; the shell
gains `writefat <filename> <text>`; `kernel.c` self-tests by writing
`NEW.TXT` (`LOMSOURT-WRITE-PASS`) and reading it back for byte equality.

Modified files:

- `fat32.h` / `fat32.c` - write path (`alloc` / `write_cluster` /
  `create_entry` / `write_file` + `fat32_wr`, FAT mirror, slot locator)
- `shell.c` - `writefat` command + `help` lines + dispatch
- `kernel.c` - Step 9.3 block after 9.2: write NEW.TXT, read back, verdict
- `docs/step_9_3_fat32_write.md` - this file

No build changes: `fat32.o` is already compiled/linked (Step 9.2), and
`build/disk.img` is reformatted every build, so the 9.3 self-test always
starts from a clean volume (idempotent - overwrite, not append).

## Write path (see fat32.c)

All writes go through `fat32_wr()` (AHCI DMA, `count = spc <= 8`). FAT
mutations are mirrored to every FAT copy via read-modify-write of the
owning sector per copy (upper nibble of each stored dword preserved).
Mutation order is data-first, FAT-second, directory-last: a torn write can
only leak a cluster, never expose garbage bytes through a committed entry.

- `fat32_alloc_cluster()`: linear scan of FAT #0 from cluster 2 (owning
  sector cached while consecutive clusters share it) for `0x00000000`;
  claims the hit as `0x0FFFFFFF` in all copies, zeroes its data cluster
  (stale payloads are never readable; doubles as the directory-extension
  zeroing), returns the cluster, or 0 when full / on disk error (with
  claim unwind when the zeroing write fails).
- `fat32_write_cluster()`: `lba = data_start + (cluster-2)*spc`, one DMA call.
- `fat32_locate()` (static): scans the directory chain for the 8.3 name -
  hit returns `(dir_cl, index, found=1)`; miss returns the first free
  `0x00`/`0xE5` slot (`0x00` also ends the scan, LFN parts skipped); a full
  directory is extended by one alloc'd (hence zeroed) cluster linked from
  the old tail, taking its slot 0.
- `fat32_create_entry(dir_cluster, filename, start_cluster, size)`: refuses
  existing names (no shadowing), fills name/`ARCHIVE`/clusters/size into the
  located slot, commits the cluster. `start_cluster` may be 0 (empty file).
- `fat32_write_file(filename, buf, size)`: resolves/creates the root slot,
  harvests the committed chain (cap 256 clusters = 128 KiB at `spc=1`),
  reshapes it to exactly `need = ceil(size/clbytes)` - surplus tail freed,
  shortfall alloc'd and linked (partial adds unwound on failure), `size 0`
  frees the whole chain and stores cluster 0 - then streams the payload
  with zero-padded tail cluster(s), and commits the entry (create or
  in-place update of clusters + size). Returns bytes written or -1. Never
  touches FSInfo free counts (documented staleness - allocation scans the
  FAT, so correctness never depends on them).

## Shell + kernel test

- `writefat <file> <text>`: single-word text (same convention as the `udp`
  message operand - the 4-token splitter), 1..65536 bytes, reports `N bytes
  written` or `write failed`; refuses when the volume is not mounted.
- `kernel.c` Step 9.3 block (after 9.2, before the shell):
  `fat32_write_file("NEW.TXT", "LOMSOURT-WRITE-PASS", 19)` ->
  `fat32_read_file()` into a 4 KiB buffer -> 19-byte exact match. Missing
  volume degrades to an advisory skip; the shell stays up.

## Build & run

```
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1
```

## Expected serial excerpt (elided)

```
===== Step 9.3 : FAT32 File Write =====
Step 9.3: write NEW.TXT (19 bytes) -> PASS
Step 9.3: read-back NEW.TXT (19 bytes): "LOMSOURT-WRITE-PASS"
Step 9.3: content match -> PASS
```

At the shell: `writefat HELLO world` then `catfat HELLO` prints `world`;
`lsfat` shows both `TEST.TXT` and the new entries (reformat on next build
wipes host-visible writes - edit `mkfat32.py` for permanent fixtures).

## Notes

- Overwrite semantics: existing files reuse their chain first (no churn),
  grow by append-allocation, shrink by freeing the tail - repeated
  `writefat` cycles therefore neither leak nor fragment beyond one chain.
- Directory extension is exercised only when the root cluster fills (16
  entries at `spc=1`); normal single-file tests take the free-slot path.
