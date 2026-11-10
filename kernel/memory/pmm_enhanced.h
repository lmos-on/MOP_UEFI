#ifndef PMM_ENHANCED_H
#define PMM_ENHANCED_H

#include <stdint.h>
#include <stddef.h>
#include "kern_arch.h"

/* ============================================================================
 *  Enhanced Physical Memory Manager
 *
 *  Two-tier allocator:
 *    Tier 1: Bitmap (1 bit per 4 KiB page) - tracks managed vs unmanaged RAM.
 *    Tier 2: Buddy allocator on top - power-of-2 contiguous runs.
 *
 *  Every byte of physical RAM is accounted for via the E820 map.
 * ========================================================================== */

/* E820 memory types (INT 0x15, EAX=0xE820) */
#define E820_TYPE_USABLE     1
#define E820_TYPE_RESERVED   2
#define E820_TYPE_ACPI       3
#define E820_TYPE_NVS        4
#define E820_TYPE_BADRAM     5

#define E820_MAX_ENTRIES     128

typedef struct e820_entry {
    uint64_t base_addr;
    uint64_t length;
    uint32_t type;
    uint32_t acpi_extended_attributes;
} __attribute__((packed)) e820_entry_t;

/* Global E820 table, filled by bootloader before kernel entry. */
extern e820_entry_t g_e820_map[E820_MAX_ENTRIES];
extern uint32_t     g_e820_count;

/* Buddy allocator: MAX_ORDER = 10 => max run = 2^10 pages = 4 MiB. */
#define PMM_BUDDY_MAX_ORDER  10
#define PMM_BUDDY_MAX_PAGES  (1ULL << PMM_BUDDY_MAX_ORDER)
#define PMM_BUDDY_MAX_BYTES  (PMM_BUDDY_MAX_PAGES * PAGE_SIZE)

/* Page metadata encoding (first 8 bytes of each frame):
 *   Allocated: bit0-5 = order (0..63), bit7 = allocated flag, bits 8+ = base_page
 *   Free:      intrusive next pointer (first 8 bytes), order implied by list index
 */
#define PAGE_META_ALLOCATED 0x80ULL

/* Initialize the enhanced PMM from an E820 map.
 *   e820       = pointer to E820 entries (or NULL for compiled-in default)
 *   e820_n     = number of entries
 *   bitmap_out = caller-supplied bitmap storage (ceil(pages/64) qwords) or NULL
 */
void pmm_enhanced_init(const e820_entry_t* e820, uint32_t e820_n,
                       uint64_t* bitmap_out);

/* Allocate 2^order contiguous 4 KiB pages. Order 0 = 4 KiB.
 * Returns physical address or NULL on failure. */
void* pmm_alloc_buddy(unsigned order);

/* Free a buddy allocation. `addr` must be base returned by alloc; `order`
 * must match the allocation order. Coalesces with buddies upward. */
void pmm_free_buddy(void* addr, unsigned order);

/* Convenience wrappers for single-page alloc/free. */
static inline void* pmm_alloc_page(void)
{
    return pmm_alloc_buddy(0);
}
static inline void pmm_free_page(void* addr)
{
    pmm_free_buddy(addr, 0);
}

/* Query functions */
uint64_t pmm_enhanced_free_memory(void);
uint64_t pmm_enhanced_used_memory(void);
uint64_t pmm_enhanced_total_memory(void);

/* Mark a physical range as reserved (removed from buddy pool). */
void pmm_enhanced_reserve_range(uint64_t base, uint64_t length);

/* Debug: dump buddy free-list histogram. */
void pmm_enhanced_dump(void);

/* Exported globals for other modules */
extern void*   g_buddy_free_lists[PMM_BUDDY_MAX_ORDER + 1];
extern uint64_t g_buddy_bitmap[4096];   /* sized for up to 256k pages */

#endif /* PMM_ENHANCED_H */