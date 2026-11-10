#ifndef PMM_H
#define PMM_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Physical Memory Manager (Step 2.2) : 4 KiB bitmap allocator
 *
 *  The allocator now derives the physical memory map from the UEFI memory map
 *  passed by the bootloader (uefi_boot.zig -> kernel.c -> pmm_init_from_map),
 *  instead of the old hardcoded PMM_MEM_SIZE / pmm_mem_map[] snapshot.
 *
 *  DATA STRUCTURE
 *  One bit per physical 4 KiB page. Page p of physical address A holds:
 *      p      = A / PAGE_SIZE            (A >> 12)
 *      word   = p / 64                   (p >> 6)  -> index into bitmap[]
 *      bit    = p % 64                   (p & 63)  -> mask within that word
 *  bitmap[word] bit (bit) == 1  -> page RESERVED / USED
 *  bitmap[word] bit (bit) == 0  -> page FREE
 *
 *  The whole managed address space is covered, so memory accounting is exact:
 *  free  = (# of 0 bits) * PAGE_SIZE
 *  used  = total_mem - free
 * ------------------------------------------------------------------------- */

#define PAGE_SIZE                4096UL
#define MiB                      (1024UL * 1024UL)

/*
 * Bitmap sizing: the default backing bitmap must be large enough to describe
 * the maximum RAM we intend to support (the user target is up to 4 GiB).
 *
 *   4 GiB = 4 * 1024^3 bytes = 1 048 576 pages = 16 384 bitmap qwords
 *                                            = 131 072 bytes (128 KiB)
 *
 * If the UEFI map reports RAM beyond this ceiling, the excess is simply not
 * managed (the kernel does not crash; it caps at the bitmap capacity).
 */
#define PMM_MAX_RAM_SUPPORTED    (4UL * 1024UL * 1024UL * 1024UL)  /* 4 GiB */
#define PMM_MAX_PAGES            (PMM_MAX_RAM_SUPPORTED / PAGE_SIZE) /* 1 048 576 */
#define PMM_BITMAP_QWORDS        ((PMM_MAX_PAGES + 63) / 64)       /* 16 384 qwords */
#define PMM_BITMAP_BYTES         (PMM_BITMAP_QWORDS * 8)           /* 131 072 bytes */

/* ----------------------------------------------------------------------------
 *  Fixed physical hand-off block written by the UEFI loader (uefi_boot.zig)
 *  BEFORE ExitBootServices.  The kernel reads the map from these ABSOLUTE
 *  addresses instead of BOOT_INFO (whose memory-map fields are broken:
 *  kernel.c double-derefs BOOT_INFO_MEM_MAP_ADDR and reads 0x7 as a pointer).
 *
 *  0x80000 .. 0x90000  : verbatim copy of the UEFI memory map (64 KiB window)
 *  0x90000             : map size in bytes
 *  0x90008             : descriptor size
 *  0x90010             : descriptor count
 *  0x90018             : framebuffer physical base (0 if none)
 *  0x90020             : framebuffer size in bytes (0 if none)
 * ------------------------------------------------------------------------- */
#define PMM_MAP_PHYS_ADDR        0x80000ULL  /* map copy (64 KiB)            */
#define PMM_MAP_REGION_BYTES     (64ULL * 1024ULL)
#define PMM_MAP_SIZE_ADDR        0x90000ULL  /* total map bytes              */
#define PMM_MAP_DESC_SIZE_ADDR   0x90008ULL  /* bytes per descriptor         */
#define PMM_MAP_DESC_COUNT_ADDR  0x90010ULL  /* number of descriptors        */
#define PMM_MAP_FB_BASE_ADDR     0x90018ULL  /* GOP framebuffer phys base    */
#define PMM_MAP_FB_SIZE_ADDR     0x90020ULL  /* GOP framebuffer size (bytes) */
/* Map copy + metadata page, reserved so the PMM never hands either out. */
#define PMM_MAP_TOTAL_BYTES      0x11000ULL  /* 0x80000 .. 0x91000           */

/* ----------------------------------------------------------------------------
 *  UEFI memory types (EFI_MEMORY_DESCRIPTOR.Type), matching the UEFI spec and
 *  the Zig bindings in std/os/uefi/tables.zig.
 * ------------------------------------------------------------------------- */
#define EfiReservedMemoryType      0u
#define EfiLoaderCode              1u
#define EfiLoaderData              2u
#define EfiBootServicesCode        3u
#define EfiBootServicesData        4u
#define EfiRuntimeServicesCode     5u
#define EfiRuntimeServicesData     6u
#define EfiConventionalMemory      7u
#define EfiUnusableMemory          8u
#define EfiACPIReclaimMemory       9u
#define EfiACPIMemoryNVS          10u
#define EfiMemoryMappedIO         11u
#define EfiMemoryMappedIOPortSpace 12u
#define EfiPalCode                13u
#define EfiPersistentMemory       14u
#define EfiUnacceptedMemory       15u
#define EfiMaxMemoryType          16u

/* UEFI memory descriptor, matching the UEFI spec / Zig extern struct exactly:
 *   UINT32 Type; UINT32 Padding; UINT64 PhysicalStart; UINT64 VirtualStart;
 *   UINT64 NumberOfPages; UINT64 Attribute;
 *
 * Size = 40 bytes, alignment = 8, NO trailing padding.  The loader passes the
 * real descriptor size (desc_size) so firmware revisions with LARGER
 * descriptors (e.g. 48 bytes on some OVMF builds) are handled safely: the
 * parser always strides by desc_size, never by sizeof(efi_memory_desc_t).
 */
typedef struct {
    uint32_t type;
    uint32_t pad;
    uint64_t phys_start;
    uint64_t virt_start;
    uint64_t num_pages;
    uint64_t attribute;
} efi_memory_desc_t;

/* Compile-time guarantee: the wire format is exactly 40 bytes. */
_Static_assert(sizeof(efi_memory_desc_t) == 40,
               "efi_memory_desc_t must be exactly 40 bytes (UEFI spec)");

/* ----------------------------------------------------------------------------
 *  Public API
 * ------------------------------------------------------------------------- */

/* Initialize the PMM by reading the UEFI memory map from the fixed physical
 * hand-off block (0x80000 map copy; metadata at 0x90000/0x90008/0x90010).
 * BOOT_INFO is deliberately NOT used - its memory-map fields are broken.
 *
 *   efi_map        = ignored (kept for ABI compatibility with kernel.c)
 *   map_size_bytes = ignored
 *   desc_size      = ignored
 *
 *  1. Reads and validates the hand-off metadata; anything inconsistent
 *     (zero size, desc_size out of range, page-count overflow, or a top
 *     page beyond the 4 GiB bitmap among the MANAGED types 3/4/7) triggers
 *     "[PMM] FATAL: Memory map corrupted" and halts - an empty or garbage
 *     map is never used.  Reserved/MMIO entries above 4 GiB (normal on
 *     q35 OVMF) are not managed and do not trip the check.
 *  2. Total RAM = sum of num_pages over ALL descriptors.
 *  3. Clears the bitmap (all pages reserved), then walks every descriptor:
 *     EfiConventionalMemory (7), EfiBootServicesCode (3) and
 *     EfiBootServicesData (4) are marked FREE; everything else stays RESERVED.
 *  4. Reserves the first 2 MiB (kernel + VGA), the hand-off block itself,
 *     and the GOP framebuffer if it lies inside managed RAM.
 *  5. Available = popcount of free pages; 0 available halts the kernel.
 */
void      pmm_init_from_map(void* efi_map, uint64_t map_size_bytes,
                            uint64_t desc_size);

/* Legacy initializer kept for compatibility (no-op when the map path is used). */
void      pmm_init(uint64_t mem_size, uint64_t* bitmap_buffer);

/* Storage backing pmm_init when bitmap_buffer == NULL. */
uint64_t* pmm_bitmap_storage(void);

/* Allocate one 4 KiB block. Returns its physical address (== virtual in the
 * identity map), or NULL when the bitmap is exhausted. */
void*     pmm_alloc_block(void);

/* Free one 4 KiB block. ptr must be page-aligned and inside the managed range. */
void      pmm_free_block(void* ptr);

/* Query memory footprints. */
uint64_t  pmm_get_free_memory(void);
uint64_t  pmm_get_used_memory(void);
uint64_t  pmm_get_total_memory(void);

/* Total RAM reported as available by the UEFI map (usable ranges only). */
uint64_t  pmm_get_available_memory(void);

#endif
