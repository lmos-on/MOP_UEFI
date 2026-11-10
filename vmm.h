#ifndef VMM_H
#define VMM_H

#include <stdint.h>
#include "spinlock.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Virtual Memory Manager (Step 2.3) : 4-level paging API
 *
 *  x86_64 canonical 48-bit virtual addresses are split by the MMU into four
 *  table indices plus a 12-bit physical-page offset:
 *
 *      virt_addr 63                                 12 11         0
 *     | PML4  | PDPT  |  PD   |   PT   | page offset |
 *     | 47:39 | 38:30 | 29:21 |  20:12 |   11:0      |
 *     | (9b)  | (9b)  | (9b)  |  (9b)  |   (12b)     |
 *
 *     PML4 index = (virt_addr >> 39) & 0x1FF          -> 512 PML4 entries
 *     PDPT index = (virt_addr >> 30) & 0x1FF          -> 512 PDPT entries
 *     PD   index = (virt_addr >> 21) & 0x1FF          -> 512 PD   entries
 *     PT   index = (virt_addr >> 12) & 0x1FF          -> 512 PT   entries
 *     offset     =  virt_addr & 0xFFF                 -> byte within page
 *
 *  Each 4 KiB table holds 512 x 8 = 4096 bytes of 64-bit entries. A page-table
 *  entry encodes the 52-bit physical frame in bits 51:12 plus permission /
 *  status flags in bits 0..11 (see the flag macros below).
 *
 *  The tables built by the UEFI loader (uefi_boot.zig) live at:
 *      PML4 = 0x1000, PDPT = 0x2000, PD = 0x3000 ; the PD identity-maps
 *      physical 0..1 GiB with 2 MiB huge pages (bits 47:21 = PA, PS bit set).
 *  Everything the kernel allocates is 4 KiB-aligned, so xx index bits are the
 *  ones shown above (no huge-page tricks inside the heap region).
 * ------------------------------------------------------------------------- */

/* Page-table entry flags (low 12 bits of a 64-bit entry). */
#define PAGE_PRESENT   0x1    /* entry is valid        */
#define PAGE_WRITABLE  0x2    /* read-write (else r/o) */
#define PAGE_USER      0x4    /* accessible in ring 3  */
#define PAGE_WRITE_THROUGH 0x8  /* PWT: uncached device-memory policy */
#define PAGE_CACHE_DISABLE 0x10 /* PCD: uncached device-memory policy */

/* Root of the active page table hierarchy (PML4 mapping 0..1 GiB
 * identity-mapped, higher index slots free for the kernel heap etc.). */
#define VMM_PML4_BASE  0x1000ULL

/* NOTE: the 4-level page table has NO 1 GiB ceiling.  The bootstrap only
 * identity-maps the low 1 GiB (PML4[0]->PDPT[0]->PD with 2 MiB huge pages),
 * but vmm_map_page_ex() lazily allocates missing PDPT/PD/PT pages on demand,
 * so any physical address up to the 48-bit canonical limit can be mapped
 * through the identity window.  This lets the kernel use RAM above 1 GiB
 * once the PMM reports it from the UEFI memory map. */

/* 4-level index extraction (see the diagram in the header comment). */
#define VMM_PML4_IDX(v)  (((v) >> 39) & 0x1FFULL)
#define VMM_PDPT_IDX(v)  (((v) >> 30) & 0x1FFULL)
#define VMM_PD_IDX(v)    (((v) >> 21) & 0x1FFULL)
#define VMM_PT_IDX(v)    (((v) >> 12) & 0x1FFULL)

/* Maps the physical page containing phys_addr to the 4 KiB virtual page
 * containing virt_addr. Walks (and lazily CREATES with pmm_alloc_block())
 * PML4/PDPT/PD/PT as needed (rooted at VMM_PML4_BASE), then flushes the TLB
 * for that virtual page.
 *   phys_addr : physical frame (must be page-aligned).
 *   flags     : PAGE_WRITABLE / PAGE_USER and optional cache policy bits;
 *               PAGE_PRESENT is always set.
 * Returns 1 when mapped, 0 if the root is invalid or table allocation fails. */
int  vmm_map_page(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags);

/* Same as vmm_map_page but roots the walk at an EXPLICIT PML4 (a cloned
 * per-process address space).  The table pages stay reachable through their
 * physical address because every PML4 identity-maps the low 1 GiB.
 * Returns 1 on success, 0 when table allocation fails. */
int  vmm_map_page_ex(uint64_t root_pml4, uint64_t virt_addr,
                     uint64_t phys_addr, uint64_t flags);

/* Clears the PT entry for virt_addr (drops the mapping) and flushes the TLB.
 * The physical frame is NOT released back to the PMM (caller's decision). */
void vmm_unmap_page(uint64_t virt_addr);

/* Walk root_pml4 for virt_addr and return the physical frame mapped at the
 * leaf (offset flattened into the page), or 0 if any level is absent. */
uint64_t vmm_resolve(uint64_t root_pml4, uint64_t virt_addr);

/* THE Step 5.2 primitive: duplicate a whole address space, root to root.
 *   - PML4 slots 1..511 are shared WHOLESALE (the higher-half kernel heap at
 *     slot 256, etc.) - kernel memory is common to every process.
 *   - Slot 0 is deep-copied: a FRESH PDPT/PD/PT hierarchy is built under it.
 *     2 MiB huge leaves and supervisor 4 KiB leaves are SHARED by value (the
 *     identity map must stay identical and is never freed by a process).
 *     USER 4 KiB leaves are COPIED to fresh frames (process-private), which
 *     is what gives fork its copy-isolation for stacks and data.
 * Returns the new PML4 physical address, or 0 on allocation failure. */
uint64_t vmm_clone_pml4(uint64_t src_pml4);

/* Free every USER 4 KiB LEAF FRAME under root_pml4's slot 0 (the process's
 * application + stack pages).  Table pages are kept - SYS_EXEC re-fills them
 * under the SAME hierarchy, so the process's own tables stay private while
 * the next image is mapped.  Never touches VMM_PML4_BASE (the boot tables). */
void vmm_free_user_pages(uint64_t root_pml4);

/* Zero (drop) every present USER 4 KiB leaf PTE in the virtual range
 * [va_start, va_end) without freeing the backing frame.  SYS_EXEC uses this to
 * detach the PREVIOUS image's page-table slots before the loader maps the new
 * one in, so a later frame collection can never re-account the old frames. */
void vmm_clear_user_range(uint64_t root_pml4, uint64_t va_start, uint64_t va_end);

/* Tear the whole slot-0 subtree of a CLONE down: frees the clone's own
 * PML4 page and every PDPT/PD/PT table page under it, plus the root PML4
 * itself.  LEAF frames are intentionally NOT freed here - process.c owns them
 * through its tracked-frame list (vmm_free_user_pages / process reap) so an
 * exec'd address space can never be double-freed.  Slots 1..511 and the boot
 * tables are never touched.  A no-op on VMM_PML4_BASE. */
void vmm_destroy_pml4(uint64_t root_pml4);

/* Walk root_pml4 and record the physical frame of every present USER 4 KiB
 * leaf under slot 0 (the frame list process.c must free on exit/exec).
 * Returns the total count found (truncated at cap; caller's list stays
 * safely finite). */
int vmm_collect_user_frames(uint64_t root_pml4, uint64_t* out, int cap);

/* Physical address of the PML4 currently in CR3 (the active address space).
 * Used by the ELF loader to decide whether app bytes can be written through
 * the mapped virtual page (same address space) or must go through the raw
 * physical identity mapping (loading into a different process). */
static inline uint64_t vmm_current_cr3(void)
{
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    return cr3;
}

/* Execute invlpg for a single virtual page. After any change to a present
 * page-table entry the old translation must be thrown away; invlpg is the
 * single-page variant (no global cr3 reload, no full TLB shootdown). */
void tlb_flush(uint64_t virt_addr);

/* Step 10.2: VMM lock guards all page-table mutations (map/unmap/clone/
 * destroy). Never held across PMM calls (lock order: sched -> proc -> vmm ->
 * pmm -> heap). */
extern spinlock_t vmm_lock;

#endif /* VMM_H */