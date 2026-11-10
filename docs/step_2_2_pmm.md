# Lomsourt OS - Step 2.2 : Physical Memory Manager (PMM)

A 4 KiB page-based **bitmap physical memory allocator** for the 64-bit
monolithic kernel. This document describes the bitmap indexing algorithm,
the memory-map handling, the API, the build pipeline, and the on-screen
verification logs.

---

## 1. Data structures

### 1.1 The bitmap

Physical memory is tracked with **one bit per 4 KiB page**:

| Bit value | Meaning                       |
|-----------|-------------------------------|
| `1`       | page is **reserved / used**   |
| `0`       | page is **free**              |

The bitmap is a flat array of 64-bit words (`uint64_t`) living in the
kernel image (`.bss`). For `PMM_MEM_SIZE = 128 MiB`:

```
pages_per_word = 64
total_pages    = 128 MiB / 4 KiB            = 32768
bitmap_words   = ceil(32768 / 64)           = 512
bitmap_bytes   = 512 * 8                    = 4096   (exactly one 4 KiB page)
```

### 1.2 Memory-map descriptor

The E820/E801-style entry struct accepts the ranges provided by a
bootloader-collected map; until that integration exists, `pmm.c` ships a
hardcoded bootstrap snapshot that models QEMU's default layout:

```c
struct PmmMemRegion {
    uint64_t  base;
    uint64_t  length;
    uint32_t  type;     /* 1 = usable, 2 = reserved (E820 semantics) */
};
```

---

## 2. Bitmap indexing algorithm

Given a physical address `A`:

```
page_number = A >> 12               // divide by PAGE_SIZE (4096)
word_index  = page_number >> 6      // which uint64_t slot (divide by 64)
bit_index   = page_number & 63      // bit position inside that word
```

The classic power-of-two decomposition means every index computation is a
**shift + mask**, no division or modulo hardware is required:

| Operation              | C expression                                                |
|------------------------|-------------------------------------------------------------|
| mark used (set bit)    | `bitmap[word]  |=   1ULL << bit;`                           |
| mark free (clear)      | `bitmap[word]  &= ~(1ULL << bit);`                          |
| query (is reserved?)   | `(bitmap[word] >> bit) & 1ULL`                              |
| find first free page   | `ctz(~bitmap[word])` on the first word that is not `~0ULL`  |

### 2.1 Allocation walk (`pmm_alloc_block`)

1. Scan `word = 0 .. s_qwords-1`.
2. Skip words equal to `~0ULL` (all bits set = every page in that word used).
3. For the first word with any zero bit, `ctz(~w)` returns the bit number
   of the **least-significant free page**; bit 0 is the lowest address.
4. `page = (word << 6) | bit`; set the bit (now used); return `page << 12`.

The LSB-first scan returns the **lowest free physical address**, which makes
the self-test below perfectly deterministic: the first three blocks are
`0x200000`, `0x201000`, `0x202000`.

### 2.2 Freeing (`pmm_free_block`)

`page = ptr >> 12`, then `bitmap[page >> 6] &= ~(1ULL << (page & 63))`.

### 2.3 Memory accounting

```
free = popcount(~bitmap[word]) summed over all words  *  PAGE_SIZE
used = total_memory - free
```

Each `popcount` is the exact number of zero bits in a word, so the
footprints are exact down to the byte.

### 2.4 Initialization (`pmm_init`)

1. Store global bounds (`s_mem_size`, `s_pages`, `s_qwords`). The bitmap may
   be caller-supplied or the internal `.bss` buffer.
2. **Set every bit to 1** (whole space reserved).
3. Walk `pmm_mem_map[]`; for `type == 1` regions, clear the bits (free).
4. **Pin critical structures back to reserved**:
   - `0x0    .. 0x100000` — the ENTIRE first MiB (conventional policy):
     real-mode IVT/BDA, PML4/PDPT/PD (`0x1000/0x2000/0x3000`), IDT
     (`0x5000`), boot chain + kernel staging (`0x7C00..`), early stack
     (`0x90000`), VGA frame buffer (`0xA0000..0xC0000`).
   - `0x100000 .. 0x200000` — the kernel image (its executable/rodata/data/
     bss, including the bitmap page itself).

   Because the first MiB is lumped as reserved and the kernel owns the next,
   the first *free* page is exactly `0x200000`.

### 2.5 Address map summary (QEMU default, 128 MiB)

| Range                        | Use                         | PMM state  |
|------------------------------|-----------------------------|------------|
| `0x00000000 - 0x0009FC00`    | real-mode legacy (partial)  | reserved   |
| `0x0009FC00 - 0x000A0000`    | EBDA                        | reserved   |
| `0x000A0000 - 0x000C0000`    | VGA frame buffer            | reserved   |
| `0x000C0000 - 0x000E0000`    | Option ROM / VGA BIOS       | reserved   |
| `0x000E0000 - 0x00100000`    | Motherboard BIOS ROM        | reserved   |
| `0x00100000 - 0x00200000`    | kernel image + PMM bitmap   | reserved   |
| `0x00200000 - 0x08000000`    | usable RAM                  | **free**   |

---

## 3. Public API (`pmm.h`)

| Function                       | Description                                      |
|--------------------------------|--------------------------------------------------|
| `void pmm_init(uint64_t size, uint64_t* bitmap_buffer)` | Init bounds, reserve all, free usable map ranges, pin critical structures |
| `void* pmm_alloc_block(void)`  | Return a free 4 KiB page's physical address      |
| `void pmm_free_block(void* ptr)`| Release that page back to the free pool          |
| `uint64_t pmm_get_free_memory(void)` | Exact free RAM in bytes                     |
| `uint64_t pmm_get_used_memory(void)` | Exact used RAM in bytes                     |
| `uint64_t pmm_get_total_memory(void)`| Total RAM in bytes                          |
| `uint64_t* pmm_bitmap_storage(void)` | Address of the internal bitmap buffer      |

All addresses returned are physical *and* (thanks to the identity map) valid
virtual addresses the kernel can dereference directly.

---

## 4. Build pipeline

`build.ps1` (Zig 0.16 freestanding toolchain + NASM):

```
Compile kernel.c, vga.c, pmm.c   ->  -ffreestanding -mno-red-zone -m64
                                      -fno-pic -mno-sse* -mno-avx* (kernel
                                      uses no FP/SSE until FPU context
                                      switching exists)
Link kernel.elf                  ->  linker.ld (base 0x100000)
objcopy -O binary                ->  kernel.bin (flat blob)
nasm boot.asm -DKERNEL_SECTORS=N ->  bootstrap part (sectors 1-7)
pad+concat                       ->  lomsourt_os.bin / lomsourt_os_test.bin
```

`kernel.bin` size determines `KERNEL_SECTORS` automatically; the bootstrap
stages those sectors after its payload and copies them to `0x100000` before
calling `kernel_main`.

---

## 5. Verification logs (QEMU)

### 5.1 Main image (`lomsourt_os.bin`)

`qemu-system-x86_64 -drive format=raw,file=lomsourt_os.bin` — VGA text RAM:

```
Lomsourt OS: C kernel entry (freestanding, 64-bit)
Now in ring 0, long mode, paging ON (identity map).

===== Step 2.2 : Physical Memory Manager (PMM) =====
PMM Initialized: Total RAM: 128 MiB | Used: 2 MiB | Free: 126 MiB
Free blocks: 32256

Allocation test: 3 sequential 4 KiB blocks
  b1 @ 0x200000  b2 @ 0x201000  b3 @ 0x202000
  Contiguity check: PASS (b2-b1 == 0x1000 == b3-b2)

  Freeing all 3 blocks...
  Free blocks after release: 32256
```

Observations confirming correctness:

- `Total 128 MiB - Used 2 MiB = Free 126 MiB`, and
  `32256 blocks x 4 KiB = 126 MiB` — exact arithmetic agreement.
- Allocations are **page-contiguous**: `0x200000 -> 0x201000 -> 0x202000`
  (each exactly `0x1000` ahead), matching the LSB-first bitmap walk.
- After freeing all three blocks the free count returns to `32256`,
  proving the bits were cleared (`used` dropped back by `3 x 4 KiB = 12 KiB`).
- CPU parked in kernel loop: `RIP=0x100281`, `HLT=1`, no exception fired.

### 5.2 IDT regression (`lomsourt_os_test.bin`, `DEMO_FAULT`)

The Step 1.5 exception path is unchanged:

```
*** LOMSURT OS - KERNEL PANIC ***
Divide Error
RIP : 0000000000007E2C
RSP 0000000000090000
```

The `DEMO_FAULT` image still traps `#DE` through the IDT and dumps the
correct saved-RSP frame before the PMM ever runs — so adding the PMM did not
disturb the earlier memory layout.

---

## 6. Next steps (roadmap)

1. Replace the hardcoded map with a real bootloader-collected E820 table.
2. Slab/buddy allocator on top of the page allocator for small objects.
3. Virtual Memory Manager (VMM) using the free pages handed out here.