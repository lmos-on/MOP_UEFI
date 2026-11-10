#ifndef VMM_ENHANCED_H
#define VMM_ENHANCED_H

#include <stdint.h>
#include <stddef.h>
#include "kern_arch.h"

/* ============================================================================
 *  Enhanced Virtual Memory Manager
 *
 *  x86_64 4-level paging (PML4 -> PDPT -> PD -> PT) with:
 *    * Copy-on-write (COW) using software PTE bit 9
 *    * Per-process address spaces (PML4 root per task)
 *    * Ring 0 / Ring 3 permission enforcement (PTE_USER bit)
 *    * NX enforcement on data/stack pages
 *    * Demand-zero paging and high-water mark tracking
 * ========================================================================== */

/* Map a 4 KiB page: phys_addr -> virt_addr, rooted at root_pml4.
 * Lazily allocates PML4/PDPT/PD/PT table pages via pmm_alloc_page().
 * flags: PAGE_PRESENT | PAGE_RW | PAGE_USER etc. Returns 1 on success. */
int  vmm_map_page_ex(uint64_t root_pml4, uint64_t virt_addr,
                     uint64_t phys_addr, uint64_t flags);

/* Unmap a virtual page (clear PTE, flush TLB). Frame not freed to PMM. */
void vmm_unmap_page(uint64_t virt_addr);

/* Resolve virtual -> physical through root_pml4. Returns physical frame
 * (offset flattened) or 0 if unmapped. If out_flags non-null, stores PTE
 * flag bits. */
uint64_t vmm_resolve_ex(uint64_t root_pml4, uint64_t virt_addr,
                        uint64_t* out_flags);

/* Change permissions on an existing mapped page. */
int vmm_set_page_perms(uint64_t root_pml4, uint64_t virt_addr,
                       uint64_t flags);

/* Map a user page as copy-on-write (present, read-only, user, COW marker). */
void vmm_map_page_cow(uint64_t root_pml4, uint64_t virt_addr,
                      uint64_t phys_addr);

/* Handle a COW page fault: allocate private copy, remap as private RW. */
void vmm_cow_fault(uint64_t fault_addr, uint64_t error_code);

/* Fork an address space with COW: user pages shared read-only with COW;
 * supervisor pages shared by value. Returns new PML4 PA or 0. */
uint64_t vmm_fork_pml4(uint64_t src_pml4);

/* Destroy a cloned PML4 and all its table pages (leaf frames NOT freed). */
void vmm_destroy_pml4(uint64_t root_pml4);

/* Collect all user 4 KiB leaf frames under slot 0 of root_pml4 (for process
 * reap on exit/exec). Writes frames to out[], returns count (capped). */
int vmm_collect_user_frames(uint64_t root_pml4, uint64_t* out, int cap);

/* Free all user leaf frames under root_pml4. */
void vmm_free_user_pages(uint64_t root_pml4);

/* Zero-fill a newly allocated user page on demand (demand-zero paging). */
int vmm_demand_zero(uint64_t root_pml4, uint64_t virt_addr);

/* Protect a virtual range as read-only (e.g. code segment after relocation). */
int vmm_protect_range_ro(uint64_t root_pml4, uint64_t start, uint64_t end);

/* High-water mark of mapped user virtual address (for stack growth/brk). */
uint64_t vmm_get_user_hwm(uint64_t root_pml4);
void     vmm_set_user_hwm(uint64_t root_pml4, uint64_t hwm);

/* Page reference counting (for COW frame lifetime) */
typedef struct page_ref {
    uint64_t phys_frame;
    uint32_t ref_count;
    uint32_t cow_refs;
    struct page_ref* next;
} page_ref_t;

extern page_ref_t* g_page_ref_table;

void page_ref_inc(uint64_t phys_frame);
void page_ref_dec(uint64_t phys_frame);
uint32_t page_ref_count(uint64_t phys_frame);

#endif /* VMM_ENHANCED_H */