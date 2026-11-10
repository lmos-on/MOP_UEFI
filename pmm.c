#include "pmm.h"
#include "spinlock.h"
#include "kprintf.h"

#include <stdbool.h>
#include <stddef.h>

/* ============================================================================
 *  MOP OS - PMM : Physical Memory Manager, 4 KiB bitmap allocator
 *  (Step 2.2) — now driven by the UEFI memory map instead of a fixed size.
 *
 *  BITMAP ENCODING
 *  One bit per physical 4 KiB page. Page p of physical address A holds:
 *      p      = A / PAGE_SIZE            (A >> 12)
 *      word   = p / 64                   (p >> 6)  -> index into bitmap[]
 *      bit    = p % 64                   (p & 63)  -> mask within that word
 *  bitmap[word] bit (bit) == 1  -> page RESERVED / USED
 *  bitmap[word] bit (bit) == 0  -> page FREE
 *
 *  The whole address space is covered, so memory accounting is exact:
 *  free  = (# of 0 bits) * PAGE_SIZE
 *  used  = total_mem - free
 * ========================================================================== */

#define PMM_ALIGN __attribute__((aligned(PAGE_SIZE)))
#define PMM_FIRST_ALLOC_PAGE (0x00200000ULL / PAGE_SIZE)

/* Default backing store for the bitmap if the caller passes NULL. Lives in
 * the kernel .bss image; pages covering it are pinned reserved at init time.
 * Sized for up to 4 GiB of RAM (PMM_BITMAP_QWORDS qwords). */
static uint64_t s_default_bitmap[PMM_BITMAP_QWORDS] PMM_ALIGN;

static uint64_t* s_bitmap;      /* active bitmap (caller or internal). */
static uint64_t  s_mem_size;    /* managed RAM in bytes (s_pages * PAGE_SIZE). */
static uint64_t  s_pages;       /* number of managed pages.             */
static uint64_t  s_qwords;      /* s_pages / 64 (rounded up).           */
static uint64_t  s_total_available; /* total usable RAM from UEFI map (bytes). */

/* Step 10.2: bitmap word updates are read-modify-write - two CPUs grabbing
 * the same word would hand out the same page. Short irq-safe critical
 * sections (no sleeps, no nested locks: leaf in the lock order). */
static spinlock_t pmm_lock;

/* ----------------------------------------------------------------------------
 *  Bitmap primitives --------------------------------------------------------
 * ------------------------------------------------------------------------- */

static inline uint64_t pmm_word_of(uint64_t page) { return page >> 6; }
static inline uint64_t pmm_bit_of (uint64_t page) { return page & 63; }

static inline void pmm_set_reserved(uint64_t page)
{
    s_bitmap[pmm_word_of(page)] |= (1ULL << pmm_bit_of(page));
}

static inline void pmm_set_free(uint64_t page)
{
    s_bitmap[pmm_word_of(page)] &= ~(1ULL << pmm_bit_of(page));
}

/* Mark every page in [base, base+len) as RESERVED. Unaligned ranges are
 * clamped to whatever fraction of a page falls inside them. */
static void pmm_reserve_range(uint64_t base, uint64_t length)
{
    uint64_t p0 = base >> 12;                       /* first page touched  */
    uint64_t p1 = (base + length + PAGE_SIZE - 1) >> 12;   /* page AFTER last */
    uint64_t p;
    if (p1 > s_pages) p1 = s_pages;
    for (p = p0; p < p1; p++)
        pmm_set_reserved(p);
}

/* Free every page in [base, base+len). Used only on usable-map ranges. */
static void pmm_free_range(uint64_t base, uint64_t length)
{
    uint64_t p0 = base >> 12;
    uint64_t p1 = (base + length + PAGE_SIZE - 1) >> 12;
    uint64_t p;
    if (p1 > s_pages) p1 = s_pages;
    for (p = p0; p < p1; p++)
        pmm_set_free(p);
}

/* ----------------------------------------------------------------------------
 *  Public API ---------------------------------------------------------------
 * ------------------------------------------------------------------------- */

uint64_t* pmm_bitmap_storage(void)
{
    return s_default_bitmap;
}

/* Legacy initializer: kept for binary compatibility. Falls back to managing
 * the fixed PMM_MAX_RAM_SUPPORTED range with no usable regions (everything
 * reserved). New code should use pmm_init_from_map(). */
void pmm_init(uint64_t mem_size, uint64_t* bitmap_buffer)
{
    (void)mem_size;
    (void)bitmap_buffer;

    spinlock_init(&pmm_lock);

    s_mem_size = PMM_MAX_RAM_SUPPORTED;
    s_pages    = PMM_MAX_PAGES;
    s_qwords   = PMM_BITMAP_QWORDS;
    s_bitmap   = s_default_bitmap;
    s_total_available = 0;

    for (uint64_t i = 0; i < s_qwords; i++)
        s_bitmap[i] = ~0ULL;

    /* Pin everything reserved; no usable ranges are known without a map. */
    pmm_reserve_range(0x00000000, 0x00200000);      /* first 2 MiB */
    pmm_reserve_range(0x00100000, 0x00100000);      /* kernel image */
}

/*
 * pmm_init_from_map : build the PMM from the UEFI memory map.
 *
 * The map and its metadata are read from the ABSOLUTE, fixed physical
 * addresses stamped by the UEFI loader (uefi_boot.zig) before
 * ExitBootServices:
 *
 *   map copy   @ 0x80000  (64 KiB window)
 *   map size   @ 0x90000  (total map bytes)
 *   desc size  @ 0x90008  (bytes per descriptor, 40 or 48)
 *   desc count @ 0x90010  (number of descriptors)
 *
 * BOOT_INFO is intentionally NOT consulted: its memory-map fields are broken
 * (kernel.c double-dereferences BOOT_INFO_MEM_MAP_ADDR and reads 0x7 as a
 * "pointer", which is exactly the map_addr=0x7 / max_page=overflow failure
 * this path replaces).  The parameters of this function are likewise ignored;
 * they remain only so kernel.c's call site keeps linking unchanged.
 *
 * Steps:
 *   1. Validate the hand-off metadata; any inconsistency halts the kernel.
 *   2. Total RAM = sum of num_pages over ALL descriptors.
 *   3. max_page = highest page touched by any MANAGED descriptor (types
 *      3/4/7); > 1 048 576 (4 GiB = the bitmap capacity) halts the kernel.
 *      (Descriptors entirely above 4 GiB - e.g. the q35 64-bit PCIe aperture,
 *      which OVMF reports as one reserved entry reaching 1 TiB - are never
 *      handed out, are excluded from max_page, and are not managed.)
 *   4. Mark all pages RESERVED (~0).
 *   5. Walk every descriptor: type 7 (EfiConventionalMemory), 3
 *      (EfiBootServicesCode) or 4 (EfiBootServicesData) -> FREE (clear bits).
 *   6. Reserve the first 2 MiB (kernel + VGA), the hand-off block, and the
 *      GOP framebuffer when it lies inside managed RAM.
 *   7. Available = popcount of free bits; Available == 0 halts the kernel.
 */
static void pmm_fatal(const char* msg)
{
    kprintf("[PMM] FATAL: %s\r\n", msg);
    for (;;)
        __asm__ volatile ("cli; hlt");
}

void pmm_init_from_map(void* efi_map, uint64_t map_size_bytes, uint64_t desc_size)
{
    /* BOOT_INFO is broken on this kernel; the loader stamps the hand-off
     * block at fixed physical addresses instead (see uefi_boot.zig). */
    (void)efi_map;
    (void)map_size_bytes;
    (void)desc_size;

    uint64_t i;
    uint64_t max_page       = 0;
    uint64_t total_ram_pages = 0;
    uint64_t map_size;
    uint64_t dsc_size;
    uint64_t dsc_count;
    uint64_t count          = 0;
    const uint8_t* map      = (const uint8_t*)PMM_MAP_PHYS_ADDR;

    spinlock_init(&pmm_lock);

    s_bitmap          = s_default_bitmap;
    s_mem_size        = 0;
    s_pages           = 0;
    s_qwords          = PMM_BITMAP_QWORDS;
    s_total_available = 0;

    /* ---- 1. Read the fixed hand-off block left by the UEFI loader ------ */
    map_size  = *(volatile uint64_t*)PMM_MAP_SIZE_ADDR;
    dsc_size  = *(volatile uint64_t*)PMM_MAP_DESC_SIZE_ADDR;
    dsc_count = *(volatile uint64_t*)PMM_MAP_DESC_COUNT_ADDR;

    kprintf("[PMM] Map Addr: 0x80000, Size: %llu, Desc Size: %llu, Count: %llu\r\n",
            (unsigned long long)map_size,
            (unsigned long long)dsc_size,
            (unsigned long long)dsc_count);

    /* ---- 2. Validate the hand-off metadata before walking anything ----- */
    if (map_size == 0 || map_size > PMM_MAP_REGION_BYTES)
        pmm_fatal("Memory map corrupted");          /* zero or dangling size */
    if (dsc_size < sizeof(efi_memory_desc_t) || dsc_size > 4096)
        pmm_fatal("Memory map corrupted");          /* not a descriptor size */

    /* The stamped descriptor count is advisory; the map size is ground truth.
     * Step strictly by dsc_size so both 40 and 48 byte descriptors work. */
    count = map_size / dsc_size;
    if (dsc_count != 0 && dsc_count < count)
        count = dsc_count;                          /* never read past stamp */
    if (count == 0)
        pmm_fatal("Memory map corrupted");          /* no descriptors at all  */

    /* ---- 3. Total RAM = sum of num_pages over ALL descriptors; track the
     *         highest page touched -------------------------------------- */
    uint64_t max_all_page   = 0;   /* every descriptor (informational)      */
    max_page                = 0;   /* managed set only (types 3/4/7)        */
    for (i = 0; i < count; i++)
    {
        const efi_memory_desc_t* desc =
            (const efi_memory_desc_t*)(map + i * dsc_size);

        if (desc->num_pages > (~0ULL) / PAGE_SIZE)
            pmm_fatal("Memory map corrupted");      /* num_pages wraps        */

        uint64_t end_addr = desc->phys_start + desc->num_pages * PAGE_SIZE;
        if (end_addr < desc->phys_start)
            pmm_fatal("Memory map corrupted");      /* address wrapped        */

        uint64_t end_page = end_addr >> 12;
        total_ram_pages += desc->num_pages;
        if (end_page > max_all_page)
            max_all_page = end_page;

        /* The allocator can only hand out types 3/4/7 (the spec's FREE set),
         * so the 4 GiB bitmap check is applied to exactly those.  Reserved /
         * MMIO descriptors may legally extend above 4 GiB on real firmware
         * (e.g. the q35 64-bit PCIe aperture, reported by OVMF as one
         * EfiReservedMemoryType entry reaching 1 TiB); they are never freed,
         * need no bitmap bits, and are simply not managed. */
        bool usable = (desc->type == EfiConventionalMemory) ||   /* 7 */
                      (desc->type == EfiBootServicesCode)   ||   /* 3 */
                      (desc->type == EfiBootServicesData);        /* 4 */
        if (usable && end_page > max_page)
            max_page = end_page;
    }

    kprintf("[PMM] Total RAM: %llu pages (%llu MB), max_page=%llu (all) / %llu (managed)\r\n",
            (unsigned long long)total_ram_pages,
            (unsigned long long)(total_ram_pages / 256),   /* 256 pages = 1 MiB */
            (unsigned long long)max_all_page,
            (unsigned long long)max_page);

    /* ---- 4. SAFETY: max_page must fit the 4 GiB bitmap ------------------ */
    if (max_page > PMM_MAX_PAGES)                   /* 1 048 576 pages = 4 GB */
        pmm_fatal("Memory map corrupted");

    s_pages = max_page;
    if (s_pages == 0)
        s_pages = 1;   /* avoid divide-by-zero in the bitmap loops */
    s_qwords   = (s_pages + 63) / 64;
    s_mem_size = s_pages * PAGE_SIZE;

    /* ---- 5. Everything RESERVED by default ------------------------------ */
    for (i = 0; i < PMM_BITMAP_QWORDS; i++)
        s_bitmap[i] = ~0ULL;

    /* ---- 6. Free the usable ranges reported by UEFI ----------------------
     * Only EfiConventionalMemory (7), EfiBootServicesCode (3) and
     * EfiBootServicesData (4) are returned to the allocator.  Everything
     * else (Reserved, ACPI NVS/Reclaim, MMIO, RuntimeServices, ...) stays
     * reserved for good. */
    for (i = 0; i < count; i++)
    {
        const efi_memory_desc_t* desc =
            (const efi_memory_desc_t*)(map + i * dsc_size);

        bool usable = (desc->type == EfiConventionalMemory) ||   /* 7 */
                      (desc->type == EfiBootServicesCode)   ||   /* 3 */
                      (desc->type == EfiBootServicesData);        /* 4 */

        if (usable)
        {
            uint64_t base = desc->phys_start;
            uint64_t end  = base + desc->num_pages * PAGE_SIZE;

            /* Clamp to the managed range so we never touch bits beyond
             * s_pages, and skip wrapped ranges outright. */
            if (end < base)
                continue;
            if (base < s_mem_size)
            {
                if (end > s_mem_size)
                    end = s_mem_size;
                if (end > base)
                    pmm_free_range(base, end - base);
            }
        }
    }

    /* ---- 7. Pin system-critical structures back to RESERVED -------------
     * The ENTIRE first 2 MiB is off-limits: real-mode IVT/BDA, the loader's
     * PML4/PDPT/PD (0x1000/0x2000/0x3000), IDT (0x5000), BOOT_INFO (0x500),
     * halt stub (0x8000), GDT (0x9000), font buffer (0x6000), VGA (0xA0000..)
     * and the kernel image (0x100000..0x200000). */
    pmm_reserve_range(0x00000000, 0x00200000);      /* 0x0     .. 0x200000  */

    /* The UEFI memory-map copy and its metadata block (0x80000..0x91000):
     * the kernel must never hand out the frames holding the map itself.
     * (Already covered by the 2 MiB lump; stamped explicitly for clarity.) */
    pmm_reserve_range(PMM_MAP_PHYS_ADDR, PMM_MAP_TOTAL_BYTES);

    /* The kernel binary: link base 0x100000 .. ~1 MiB. */
    pmm_reserve_range(0x00100000, 0x00100000);      /* 0x100000 .. 0x200000 */

    /* ---- 8. Pin the GOP framebuffer if it lies inside managed RAM ------ */
    {
        uint64_t fb_base = *(volatile uint64_t*)PMM_MAP_FB_BASE_ADDR;
        uint64_t fb_size = *(volatile uint64_t*)PMM_MAP_FB_SIZE_ADDR;

        if (fb_base != 0 && fb_size != 0)
        {
            if (fb_base < s_mem_size)
            {
                uint64_t fb_end = fb_base + fb_size;
                if (fb_end < fb_base || fb_end > s_mem_size)
                    fb_end = s_mem_size;
                pmm_reserve_range(fb_base, fb_end - fb_base);
                kprintf("[PMM] Reserved framebuffer 0x%llx..0x%llx\r\n",
                        (unsigned long long)fb_base,
                        (unsigned long long)(fb_end - 1));
            }
            else
            {
                kprintf("[PMM] Framebuffer at 0x%llx is above managed RAM - not reserved\r\n",
                        (unsigned long long)fb_base);
            }
        }
    }

    /* ---- 9. Available RAM = popcount of the FREE bits --------------------
     * Exact: every page outside [0, s_pages) stays reserved, the first
     * 2 MiB / map copy / framebuffer are pinned above, so this count is
     * precisely the memory the allocator will hand out. */
    {
        uint64_t w, free_bits = 0;
        for (w = 0; w < s_qwords; w++)
            free_bits += (uint64_t)__builtin_popcountll(~s_bitmap[w]);
        s_total_available = free_bits * PAGE_SIZE;
    }

    /* ---- 10. SAFETY: never continue with zero usable memory ------------- */
    if (s_total_available == 0)
        pmm_fatal("No available memory (Available = 0)");

    kprintf("[PMM] PMM initialized: total=%llu MB available=%llu MB free_pages=%llu\r\n",
            (unsigned long long)(s_mem_size / MiB),
            (unsigned long long)(s_total_available / MiB),
            (unsigned long long)(s_total_available / PAGE_SIZE));
}

/* Allocate one 4 KiB block. */
void* pmm_alloc_block(void)
{
    uint64_t w, bit, page;
    uint64_t f;
    void*    ret = 0;

    spinlock_acquire(&pmm_lock, &f);
    for (w = 0; w < s_qwords; w++)
    {
        if (s_bitmap[w] == ~0ULL)
            continue;                       /* this word: all pages used. */
        bit = (uint64_t)__builtin_ctzll(~s_bitmap[w]);
        page = (w << 6) | bit;
        if (page >= s_pages) {
            ret = 0;                        /* beyond declared RAM. */
            break;
        }
        if (page < PMM_FIRST_ALLOC_PAGE) {
            /* Bootstrap tables, the AP trampoline, and early stacks stay
             * reserved even if a bad free corrupts their bitmap bits. */
            s_bitmap[w] |= (1ULL << bit);
            continue;
        }
        s_bitmap[w] |= (1ULL << bit);       /* reserve it. */
        ret = (void*)(page << 12);
        if (page < 0x200) {
            kprintf("PMM: alloc returning low page=0x%llx phys=0x%llx\n",
                    (unsigned long long)page, (unsigned long long)page << 12);
        }
        break;
    }
    spinlock_release(&pmm_lock, f);
    return ret;
}

void pmm_free_block(void* ptr)
{
    uint64_t page = (uint64_t)ptr >> 12;
    uint64_t f;

    if (page >= s_pages)
        return;                             /* out of the managed range. */
    if (page < (0x00200000ULL >> 12)) {
        kprintf("PMM: refused free of reserved low frame 0x%x\r\n",
                (unsigned)(page << 12));
        return;
    }
    spinlock_acquire(&pmm_lock, &f);
    s_bitmap[pmm_word_of(page)] &= ~(1ULL << pmm_bit_of(page));
    spinlock_release(&pmm_lock, f);
}

uint64_t pmm_get_free_memory(void)
{
    uint64_t w, free_bits = 0;
    uint64_t f, ret;

    spinlock_acquire(&pmm_lock, &f);
    for (w = 0; w < s_qwords; w++)
        free_bits += (uint64_t)__builtin_popcountll(~s_bitmap[w]);
    ret = free_bits * PAGE_SIZE;
    spinlock_release(&pmm_lock, f);
    return ret;
}

uint64_t pmm_get_used_memory(void)
{
    return s_mem_size - pmm_get_free_memory();
}

uint64_t pmm_get_total_memory(void)
{
    return s_mem_size;
}

uint64_t pmm_get_available_memory(void)
{
    return s_total_available;
}
