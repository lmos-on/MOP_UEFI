# Step 10.1 - SMP Multi-Core & Core Protection Gate

Goal: ownership-gated boot plus symmetric-multiprocessing bring-up.
`kernel.c` enforces a SHA-256 owner-password barrier before any
device/disk/user-mode/network/storage code; `apic.c` parses the ACPI MADT,
enables the Local APIC and wakes Application Processors with INIT+SIPI
through a position-fixed real→long trampoline (`ap_tramp.asm`); the Step
10.1 block reports the core census and the protected-binary state.

New files:

- `apic.h` / `apic.c` - MADT walk, LAPIC map/enable, INIT+SIPI, AP entry
- `ap_tramp.asm` - AP trampoline blob (real16 → 32 → 64, mailbox-driven)
- `docs/step_10_1_smp_security.md` - this file

Modified files:

- `kernel.c` - SHA-256 + `core_gate()` (before Step 3.3), Step 10.1 block
  before the shell (census + ABI/binary verdicts), `#include "apic.h"`
- `boot.asm` - CORE-LOCK banner in `start64` + gate-word documentation
  (`BOOT_INFO+16` = `0x510`); sector 2 still fits (bootstrap < 3584 B)
- `build.ps1` - compiles `apic.o`, assembles/links/cleans `ap_tramp.o`
- `run.ps1` - QEMU gains `-smp 4` (4 cores for the AP path to exercise)

## 1. Core protection gate (`boot.asm` / `kernel.c`)

The 510-byte boot sector has no room for crypto, so the barrier is split
honestly across the two layers that do fit it:

- `boot.asm` (`start64`): prints `Lomsourt CORE-LOCK: protected binary
  (ownership gate in kernel)` right after the long-mode banner, so even a
  console that later locks at the gate proves the protected binary booted.
  The gate word (`0x510 = 0xACCE55ED` iff verified) is documented next to
  `BOOT_INFO`.
- `kernel.c` (`core_gate()`, called right after the Step 3.2 PIT proof,
  before the Step 3.3 ATA probe): prompts for the owner password on
  VGA + COM1 (either console answers; `*` echo, backspace aware, accepts
  CR and LF), hashes with a local freestanding SHA-256, and compares
  constant-time against the stored digest. Only the digest ships in the
  binary - the password never appears. Input is scrubbed after hashing, 3
  attempts, then `cli; hlt` lockout (reset to retry). No disk, VFS, user
  mode, network, storage, or shell code runs before a pass.
- Default owner password: `lomsourt`
  (`SHA-256 = c7fb9549…79cab1`, see `kGateDigest`). Re-stamp with:
  `python -c "import hashlib; print(hashlib.sha256(b'NEWPASS').hexdigest())"`.
- Closed-binary isolation: there is no kernel symbol export table by
  construction - `user.ld` exposes only `main`, `elf.c` maps `PT_LOAD` as
  U/S data, and the GDT/STAR selectors admit Ring 3 solely through the
  syscall ABI (`0..6` console/proc, `20..24` sockets). The 10.1 block logs
  this invariant as the ABI-gate verdict.

## 2. SMP bring-up (`apic.c` / `ap_tramp.asm`)

- **MADT discovery**: RSDP scan (EBDA + `0xE0000..0xFFFFF`, 20-byte
  checksum - same pattern as `acpi.c`), then RSDT (`u32` entries) or XSDT
  (`u64`, rev ≥ 2) to the MADT (`"APIC"`). All high-table reads are
  byte-wise through a 2-slot `vmm_map_page` scratch window, so page-straddling
  records parse. Consumed: type 0 Local APIC (flags bit 0 = enabled, max 16
  CPUs), type 1 IOAPIC (logged), type 5 LAPIC-address override.
- **LAPIC enable**: base mapped 1:1 (VA == PA, precedent: e1000 BAR0),
  `SVR` keep-vector + enable bit; BSP slot rotated to `g_apic_cpu_ids[0]`.
- **Trampoline** (`ap_tramp.asm`, `nasm -f elf64`, copied to `0x7000` -
  free low RAM between the IDT page and the staged payload at `0x7E00`;
  `0x00000..0x100000` is PMM-reserved, so no allocator can take it -
  SIPI vector `0x07`): `cli` → `CR4.PAE` → `CR3 = 0x1000` (bootstrap PML4,
  identity `0..1 GiB`) → `EFER.LME` → `CR0.PG|PE` → far jump to embedded
  32-bit code → far jump to 64-bit code → `RSP` from mailbox → jump to
  `ap_entry64`. Fully position-fixed (GDT/GDTR inside the blob, absolute
  `0x7000` addresses at assembly, GDTR reached register-indirectly through
  `BX` so no 16-bit absolute relocation is emitted) - verified byte-for-byte
  in the NASM listing; mailbox offsets are absolute `equ` symbols read via
  `&` with a runtime range check.
- **AP startup** (`smp_boot_aps`, Intel MP 3.4): per AP, own PMM stack page,
  mailbox armed, INIT assert (`0x4500`) → 10 ms → INIT deassert (`0x8500`,
  level bit clear) → 10 ms → SIPI (`0x4600|vector`, ×2, ~200 ms ack window
  each, ESR sampled per SIPI). Delivery-status is awaited before every IPI.
  APs wake strictly sequentially and ack through one shared flag
  (`ap_ack = lapic_id + 1`, race-free by construction), then park in `hlt`
  after signalling. Every wait is bounded: missing MADT, single CPU, OOM
  stack, or silent APs degrade to logged UP/PARTIAL - never a wedge.

## 3. Kernel report (`kernel.c`, Step 10.1 block before the shell)

```
apic_init() -> smp_boot_aps() -> census log (BSP + AP LAPIC IDs)
  -> active-APs verdict (PASS when all ack, else PARTIAL)
  -> ABI-gate verdict (syscalls only, zero exports -> PASS)
  -> gate-word verdict (0xACCE55ED, owner verified -> PASS)
```

## Build & run

```
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1   # -smp 4, CORE-LOCK asks "lomsourt"
# QEMU: -smp 4 -drive format=raw,file=build/lomsourt.img,if=floppy ...
```

## Expected serial excerpt (elided, `-smp 4`, password `lomsourt`)

```
Lomsourt CORE-LOCK: protected binary (ownership gate in kernel)   (VGA banner)
===== Step 10.1 : CORE-LOCK Ownership Gate =====
CORE-LOCK: password (attempt 1/3): ********
CORE-LOCK: ownership verified - unmasking protected boot
...
===== Step 10.1 : SMP Multi-Core + Protected Binary =====
APIC: MADT @ 0x7fe2356 len=144 lapic_base=0xfee00000
APIC: CPU LAPIC id=0 (BSP)
APIC: CPU LAPIC id=1 (AP)
APIC: CPU LAPIC id=2 (AP)
APIC: CPU LAPIC id=3 (AP)
APIC: IOAPIC id=0 base=0xfec00000 gsi=0
APIC: LAPIC live @ 0xfee00000, BSP id=0, 4 CPU(s) total
SMP: trampoline 160 B -> 0x7000, entry=0x112940
SMP: AP id=1 esr_before=0x0
SMP: AP id=1 sipi=0 ack=2 esr=0x0
SMP: AP id=1 online (stack=0x37b000)
SMP: AP id=2 esr_before=0x0
SMP: AP id=2 sipi=0 ack=3 esr=0x0
SMP: AP id=2 online (stack=0x37c000)
SMP: AP id=3 esr_before=0x0
SMP: AP id=3 sipi=0 ack=4 esr=0x0
SMP: AP id=3 online (stack=0x37d000)
SMP: 3/3 AP(s) live
Step 10.1: detected 4 core(s): BSP id=0, AP id=1, AP id=2, AP id=3
Step 10.1: active APs 3/3 -> PASS
Step 10.1: ABI gate: syscalls only ... -> PASS
Step 10.1: protected-binary state: gate word 0xacce55ed (owner verified) -> PASS
```

Single-core runs (`-smp 1` or no MADT) log `single CPU - no APs to start`
and continue to the shell - UP fallback, not failure. In the same passing
run, Stages 4.2/4.3/5.2/5.3/7.1 and 9.1/9.2/9.3 all still PASS (no
regression); `ATA LBA 100 ... FAIL` remains the known floppy-only artifact.

## Bring-up bugs (four, two load-bearing)

1. **SIPI vector `0x70` → startup at `0x70000`, not `0x7000`.** The SIPI
   vector is a page number (`address = vector * 0x1000`), so the APs went to
   `0x70000` (empty RAM) while the trampoline sat at `0x7000`: ESR-clean,
   timeout-clean silence on all APs. Fixed with vector `0x07` - first SIPI
   then acked on all three APs. Lesson: vectors are not addresses.
2. **INIT "deassert" `0xC500` re-asserts (bit 14 = 1).** The deassert needs
   the level bit clear (`0x8500`); without the release some APs ignore the
   following SIPI. Fixed to `0x8500` plus await-delivery before every IPI.
3. **Absolute `equ` mailbox offsets read as memory.** `ap_tramp_stack_off`
   is an absolute symbol (value `0x6A`); `extern unsigned` + plain use reads
   RAM at `0x6A` (IVT) instead, so mailbox writes scribbled low RAM and hung
   the boot. Fixed with `&`-address-of plus a runtime range check against
   the blob length.
4. **16-bit absolute relocation out of range at link.** `lgdt [gdtr_abs]`
   emits disp16 + `R_X86_64_16`, unresolvable once `.aptramp` links at
   `0x100000+`. Fixed register-indirect (`mov bx, imm16` + `lgdt [bx]`) -
   zero relocations in the blob.

Two adjacent-layer bugs surfaced by the first full-boot test and fixed in
passing: `fat32.c` superfloppy detect checked offsets 86/87 instead of
85/86 for `"32"` (BPB parsed, root lookup failed), and `ahci.c` masked page
bases with 32-bit `~0xFFFu`, silently clearing the high half of heap VAs so
heap-targeted DMA landed at bogus low addresses while reporting success
(identity-VA transfers were unaffected, which is why 9.1 passed). Both are
one-line fixes; 9.2/9.3 now PASS reading into heap buffers.

## Build & run notes (environment)

```
powershell -ExecutionPolicy Bypass -File build.ps1
powershell -ExecutionPolicy Bypass -File run.ps1   # -smp 4, CORE-LOCK asks "lomsourt"
# QEMU: -smp 4 -boot order=a -drive format=raw,file=build/lomsourt.img,if=floppy ...
```

- `-boot order=a` is mandatory: the FAT32 `disk.img` carries a valid
  `0x55AA`, so without it SeaBIOS boots the hard disk instead of the floppy
  (total serial silence - found the hard way).
- Interactive password entry over `-serial stdio` does not work with
  file-piped stdin on Windows QEMU; the passing run typed it via HMP
  `sendkey` over `-monitor tcp` (PS/2 path - hence IRQ1 is unmasked before
  the gate). Serial-port entry works equally once a real terminal is
  attached.
- `build.ps1` robustness (all pre-existing-tool issues, fixed in passing):
  fresh private `ZIG_GLOBAL_CACHE_DIR` per build (the shared cache
  accumulates stale tmp dirs until `ld.lld` misses inputs); dotted
  `-mno-sse4.1/4.2` replaced by parent `-mno-sse4` (zig 0.16 rejects dotted
  feature flags); `-mno-mmx` dropped (this zig miscompiles that feature
  set); `Invoke-File` verifies each output exists and retries 4x, failing
  loudly instead of linking a stale image; `flatbin.py` replaces
  `zig objcopy` (cannot spawn its backend here) replicating `-O binary`
  including zero-filled trailing `.bss`.

## Notes

- APs park after signalling; scheduling work onto APs (scheduler domains,
  per-CPU TSS/RSP0, TLB shootdown) is explicitly out of scope for 10.1.
- `ATA LBA 100 Write/Read Verification: FAIL` (Step 3.3 PIO vs AHCI-only
  disk) is unchanged and independent; all prior stage verdicts are
  unaffected (gate password `lomsourt` unmasks them in one line).
