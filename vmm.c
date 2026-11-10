#include <stdint.h>
#include "pmm.h"
#include "vmm.h"
#include "spinlock.h"

/* PD-entry bit marking a 2 MiB page (PS = page size).  The bootstrap maps the
 * whole low 1 GiB with such huge pages; before a 4 KiB leaf can be written at
 * a slot the covering huge page must be exploded into a real page table. */
#define VMM_PS_2MB   0x80ULL

/* Step 10.2: all page-table mutations are guarded by vmm_lock. Lock order:
 * sched_lock -> proc_lock -> vmm_lock -> pmm_lock -> heap_lock. */
spinlock_t vmm_lock;

/* ----------------------------------------------------------------------------
 *  MOP OS - Virtual Memory Manager : implementation (Step 2.3 + 5.2)
 *
 *  The bootstrap already maps low memory 1:1 (PML4[0]->PDPT[0]->PD with 2 MiB
 *  PS pages). This module extends that hierarchy with LAZILY built 4 KiB-page
 *  subtrees. Every new table page is obtained from the PMM, zeroed, and linked
 *  in with PRESENT|WRITABLE so the CPU can walk it.
 *
 *  Step 5.2 adds PER-PROCESS address spaces: vmm_clone_pml4() duplicates a
 *  whole PML4, vmm_destroy_pml4() tears the clone's slot-0 subtree down, and
 *  vmm_map_page_ex() walks an EXPLICIT root instead of the fixed
 *  VMM_PML4_BASE.  Because every hierarchy carries the low-1-GiB identity
 *  map, all table pages stay reachable through their physical address no
 *  matter which PML4 is active in CR3 right now.
 * ------------------------------------------------------------------------- */

/* Zero every 64-bit entry of a newly-allocated 4 KiB table page so stale
 * (previously freed) contents never get treated as valid entries. */
static void vmm_table_zero(uint64_t phys)
{
    uint64_t* entry = (uint64_t*)phys;
    unsigned i;

    for (i = 0; i < 512; i++)
        entry[i] = 0;   /* compiled scalar: -mno-sse keeps this a plain loop */
}

/* Forward declaration for vmm_clone_pml4 failure path. */
static void vmm_destroy_pml4_locked(uint64_t root_pml4);
static void vmm_free_user_pages_locked(uint64_t root_pml4);

void tlb_flush(uint64_t virt_addr)
{
    __asm__ volatile ("invlpg (%0)" : : "r" (virt_addr) : "memory");
}

int vmm_map_page(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags)
{
    return vmm_map_page_ex(VMM_PML4_BASE, virt_addr, phys_addr, flags);
}

int vmm_map_page_ex(uint64_t root_pml4, uint64_t virt_addr,
                    uint64_t phys_addr, uint64_t flags)
{
    uint64_t* pml4;      /* current level tables, addressed via identity map */
    uint64_t* pdpt;
    uint64_t* pd;
    uint64_t* pt;
    uint64_t  table;     /* frame of a freshly allocated table page          */
    unsigned  pm4i;      /* PML4 index   = (virt >> 39) & 0x1FF              */
    unsigned  pdpti;     /* PDPT index   = (virt >> 30) & 0x1FF              */
    unsigned  pdi;       /* PD   index   = (virt >> 21) & 0x1FF              */
    unsigned  pti;       /* PT   index   = (virt >> 12) & 0x1FF              */
    uint64_t  f;

    if (root_pml4 == 0)
        return 0;

    pm4i  = VMM_PML4_IDX(virt_addr);
    pdpti = VMM_PDPT_IDX(virt_addr);
    pdi   = VMM_PD_IDX(virt_addr);
    pti   = VMM_PT_IDX(virt_addr);

    spinlock_acquire(&vmm_lock, &f);

    pml4 = (uint64_t*)root_pml4;

    /* ---- Level 1 : PML4 ---- */
    if (!(pml4[pm4i] & PAGE_PRESENT)) {
        table = (uint64_t)pmm_alloc_block();
        if (!table) {
            spinlock_release(&vmm_lock, f);
            return 0;                                 /* OOM: no mapping     */
        }
        vmm_table_zero(table);
        pml4[pm4i] = table | PAGE_PRESENT | PAGE_WRITABLE |
                     (flags & PAGE_USER ? PAGE_USER : 0);
    } else if (flags & PAGE_USER) {
        pml4[pm4i] |= PAGE_USER;
    }
    pdpt = (uint64_t*)(uint64_t)(pml4[pm4i] & ~(uint64_t)0xFFFULL);

    /* ---- Level 2 : PDPT ---- */
    if (!(pdpt[pdpti] & PAGE_PRESENT)) {
        table = (uint64_t)pmm_alloc_block();
        if (!table) {
            spinlock_release(&vmm_lock, f);
            return 0;
        }
        vmm_table_zero(table);
        pdpt[pdpti] = table | PAGE_PRESENT | PAGE_WRITABLE |
                      (flags & PAGE_USER ? PAGE_USER : 0);
    } else if (flags & PAGE_USER) {
        pdpt[pdpti] |= PAGE_USER;
    }
    pd = (uint64_t*)(uint64_t)(pdpt[pdpti] & ~(uint64_t)0xFFFULL);

    /* ---- Level 3 : PD ---- */
    if (!(pd[pdi] & PAGE_PRESENT)) {
        table = (uint64_t)pmm_alloc_block();
        if (!table) {
            spinlock_release(&vmm_lock, f);
            return 0;
        }
        vmm_table_zero(table);
        pd[pdi] = table | PAGE_PRESENT | PAGE_WRITABLE |
                  (flags & PAGE_USER ? PAGE_USER : 0);
    } else if (pd[pdi] & VMM_PS_2MB) {
        /* The bootstrap's 2 MiB identity page covers vaddr.  To write a
         * 4 KiB leaf we must SPLIT it: allocate a fresh page table that
         * re-creates the whole 2 MiB window as 512 individual identity pages
         * (so the kernel's low-memory aliases keep resolving), then overwrite
         * the target slot below.  The PD entry becomes USER-visible like any
         * other user mapping's walk node (a CPL-3 walk needs U=1 on EVERY
         * level); only the EXPLODED non-target leaves stay supervisor so that
         * vmm_clone_pml4 does not treat a whole 2 MiB window as app memory. */
        uint64_t huge_base = pd[pdi] & ~0x1FFFFFULL;
        uint64_t keep      = (pd[pdi] & (PAGE_PRESENT | PAGE_WRITABLE));
        unsigned k;

        table = (uint64_t)pmm_alloc_block();
        if (!table) {
            spinlock_release(&vmm_lock, f);
            return 0;
        }
        vmm_table_zero(table);
        for (k = 0; k < 512; k++)
            ((uint64_t*)table)[k] = (huge_base + (uint64_t)k * PAGE_SIZE) | keep;
        pd[pdi] = table | keep | PAGE_USER;     /* 4 KiB PD entry, no PS      */
    } else {
        pd[pdi] |= (flags & PAGE_USER);
    }
    pt = (uint64_t*)(uint64_t)(pd[pdi] & ~(uint64_t)0xFFFULL);

    /* ---- Level 4 : PT ---- */
    pt[pti] = (phys_addr & ~(uint64_t)0xFFFULL) | flags | PAGE_PRESENT;
    tlb_flush(virt_addr);
    spinlock_release(&vmm_lock, f);
    return 1;
}

void vmm_unmap_page(uint64_t virt_addr)
{
    uint64_t* pml4;
    uint64_t* pdpt;
    uint64_t* pd;
    uint64_t* pt;
    uint64_t f;

    spinlock_acquire(&vmm_lock, &f);

    pml4 = (uint64_t*)VMM_PML4_BASE;

    if (!(pml4[VMM_PML4_IDX(virt_addr)] & PAGE_PRESENT)) {
        spinlock_release(&vmm_lock, f);
        return;
    }
    pdpt = (uint64_t*)(uint64_t)(pml4[VMM_PML4_IDX(virt_addr)] & ~(uint64_t)0xFFFULL);

    if (!(pdpt[VMM_PDPT_IDX(virt_addr)] & PAGE_PRESENT)) {
        spinlock_release(&vmm_lock, f);
        return;
    }
    pd = (uint64_t*)(uint64_t)(pdpt[VMM_PDPT_IDX(virt_addr)] & ~(uint64_t)0xFFFULL);

    if (!(pd[VMM_PD_IDX(virt_addr)] & PAGE_PRESENT)) {
        spinlock_release(&vmm_lock, f);
        return;
    }
    pt = (uint64_t*)(uint64_t)(pd[VMM_PD_IDX(virt_addr)] & ~(uint64_t)0xFFFULL);

    if ((pt[VMM_PT_IDX(virt_addr)] & PAGE_PRESENT) == 0) {
        spinlock_release(&vmm_lock, f);
        return;
    }

    pt[VMM_PT_IDX(virt_addr)] = 0;
    tlb_flush(virt_addr);
    spinlock_release(&vmm_lock, f);
}

uint64_t vmm_resolve(uint64_t root_pml4, uint64_t virt_addr)
{
    uint64_t* pml4;
    uint64_t* pdpt;
    uint64_t* pd;
    uint64_t* pt;
    uint64_t  e;

    if (root_pml4 == 0)
        return 0;

    pml4 = (uint64_t*)root_pml4;
    if (!(pml4[VMM_PML4_IDX(virt_addr)] & PAGE_PRESENT))
        return 0;
    pdpt = (uint64_t*)(uint64_t)(pml4[VMM_PML4_IDX(virt_addr)] & ~(uint64_t)0xFFFULL);

    if (!(pdpt[VMM_PDPT_IDX(virt_addr)] & PAGE_PRESENT))
        return 0;
    if (pdpt[VMM_PDPT_IDX(virt_addr)] & VMM_PS_2MB)        /* 1 GiB page     */
        return (pdpt[VMM_PDPT_IDX(virt_addr)] & ~0x40000000ULL);
    pd = (uint64_t*)(uint64_t)(pdpt[VMM_PDPT_IDX(virt_addr)] & ~(uint64_t)0xFFFULL);

    if (!(pd[VMM_PD_IDX(virt_addr)] & PAGE_PRESENT))
        return 0;
    e = pd[VMM_PD_IDX(virt_addr)];
    if (e & VMM_PS_2MB)                                     /* 2 MiB page     */
        return (e & ~0x1FFFFFULL) | (virt_addr & 0x1FFFFFULL);
    pt = (uint64_t*)(uint64_t)(e & ~(uint64_t)0xFFFULL);

    if (!(pt[VMM_PT_IDX(virt_addr)] & PAGE_PRESENT))
        return 0;
    return (pt[VMM_PT_IDX(virt_addr)] & ~(uint64_t)0xFFFULL) | (virt_addr & 0xFFFULL);
}

/* ---------------------------------------------------------------------------
 *  Address-space cloning (Step 5.2 fork).  Rules that keep the copies safe:
 *    * PML4 slots 1..511 are shared WHOLESALE (kernel heap at slot 256 etc.).
 *    * slot 0 gets a FRESH PDPT/PD/PT hierarchy.
 *    * 2 MiB huge leaves and supervisor 4 KiB leaves are shared BY VALUE
 *      (identity-map windows; the kernel never frees them through a process).
 *    * USER 4 KiB leaves are physically COPIED (fresh frame per leaf) - this
 *      is what makes fork children see their own stacks and .data.
 *  There is no copy-on-write; every byte a user process faults on is already
 *  private.  Table pages are written through their physical address, which is
 *  always identity-mapped in the CURRENT (already active) PML4.
 * ------------------------------------------------------------------------- */

/* Allocate a fresh frame and copy the 4 KiB at src_va (a physical address
 * seen through the identity map) into it.  Returns the frame or 0 on OOM. */
static uint64_t vmm_copy_user_leaf(uint64_t src_va)
{
    uint64_t frame = (uint64_t)pmm_alloc_block();
    unsigned q;

    if (!frame)
        return 0;
    for (q = 0; q < PAGE_SIZE / 8; q++)
        ((uint64_t*)frame)[q] = ((volatile uint64_t*)src_va)[q];
    return frame;
}

uint64_t vmm_clone_pml4(uint64_t src_pml4)
{
    uint64_t  new_root;
    uint64_t  failed = 0;
    uint64_t* sroot;
    uint64_t* droot;
    unsigned  i;
    uint64_t  f;

    if (src_pml4 == 0)
        return 0;

    spinlock_acquire(&vmm_lock, &f);

    new_root = (uint64_t)pmm_alloc_block();
    if (!new_root) {
        spinlock_release(&vmm_lock, f);
        return 0;
    }
    vmm_table_zero(new_root);

    sroot = (uint64_t*)src_pml4;
    droot = (uint64_t*)new_root;

    for (i = 1; i < 512; i++)        /* higher half: shared kernel memory   */
        droot[i] = sroot[i];

    if (sroot[0] & PAGE_PRESENT) {
        uint64_t npdpt = (uint64_t)pmm_alloc_block();
        uint64_t* spdpt;
        uint64_t* dpdpt;

        if (!npdpt) {
            pmm_free_block((void*)new_root);
            spinlock_release(&vmm_lock, f);
            return 0;
        }
        vmm_table_zero(npdpt);
        droot[0] = npdpt | (sroot[0] & 0xFFFULL) | PAGE_PRESENT;
        spdpt = (uint64_t*)(uint64_t)(sroot[0] & ~(uint64_t)0xFFFULL);
        dpdpt = (uint64_t*)npdpt;

        for (i = 0; i < 512; i++) {
            uint64_t  pe = spdpt[i];
            uint64_t* spd;
            uint64_t* dpd;
            uint64_t  npd;
            unsigned  k;

            if (!(pe & PAGE_PRESENT))
                continue;
            if (pe & VMM_PS_2MB) {      /* 1 GiB leaf (unused): share as-is */
                dpdpt[i] = pe;
                continue;
            }
            npd = (uint64_t)pmm_alloc_block();
            if (!npd) { failed = 1; break; }
            vmm_table_zero(npd);
            dpdpt[i] = npd | (pe & 0xFFFULL) | PAGE_PRESENT;
            spd = (uint64_t*)(uint64_t)(pe & ~(uint64_t)0xFFFULL);
            dpd = (uint64_t*)npd;

            for (k = 0; k < 512; k++) {
                uint64_t  le = spd[k];
                uint64_t* spt;
                uint64_t* dpt;
                uint64_t  npt;
                unsigned  m;

                if (!(le & PAGE_PRESENT))
                    continue;
                if (le & VMM_PS_2MB) {  /* 2 MiB identity leaf: shared value */
                    dpd[k] = le;
                    continue;
                }
                npt = (uint64_t)pmm_alloc_block();
                if (!npt) { failed = 1; break; }
                vmm_table_zero(npt);
                dpd[k] = npt | (le & 0xFFFULL) | PAGE_PRESENT;
                spt = (uint64_t*)(uint64_t)(le & ~(uint64_t)0xFFFULL);
                dpt = (uint64_t*)npt;

                for (m = 0; m < 512; m++) {
                    uint64_t e = spt[m];
                    uint64_t copy;
                    if (!(e & PAGE_PRESENT))
                        continue;
                    if (e & PAGE_USER) {
                        copy = vmm_copy_user_leaf((uint64_t)(e & ~(uint64_t)0xFFFULL));
                        if (!copy) { failed = 1; break; }
                        dpt[m] = (copy & ~(uint64_t)0xFFFULL) | (e & 0xFFFULL) | PAGE_PRESENT;
                    } else {
                        dpt[m] = e;      /* supervisor leaf: shared by value */
                    }
                }
                if (failed)
                    break;
            }
            if (failed)
                break;
        }
    }

    if (failed) {
        /* Caller holds lock; vmm_destroy_pml4_locked assumes lock is held. */
        vmm_free_user_pages_locked(new_root);
        vmm_destroy_pml4_locked(new_root);
        spinlock_release(&vmm_lock, f);
        return 0;
    }
    spinlock_release(&vmm_lock, f);
    return new_root;
}

int vmm_collect_user_frames(uint64_t root_pml4, uint64_t* out, int cap)
{
    uint64_t* pml4;
    uint64_t* pdpt;
    int       n = 0;
    unsigned  j, k, m;

    if (root_pml4 == 0)
        return 0;
    pml4 = (uint64_t*)root_pml4;
    if (!(pml4[0] & PAGE_PRESENT))
        return 0;
    pdpt = (uint64_t*)(uint64_t)(pml4[0] & ~(uint64_t)0xFFFULL);

    for (j = 0; j < 512; j++) {
        uint64_t* pd;
        if (!(pdpt[j] & PAGE_PRESENT) || (pdpt[j] & VMM_PS_2MB))
            continue;
        pd = (uint64_t*)(uint64_t)(pdpt[j] & ~(uint64_t)0xFFFULL);
        for (k = 0; k < 512; k++) {
            uint64_t* pt;
            if (!(pd[k] & PAGE_PRESENT) || (pd[k] & VMM_PS_2MB))
                continue;
            pt = (uint64_t*)(uint64_t)(pd[k] & ~(uint64_t)0xFFFULL);
            for (m = 0; m < 512; m++) {
                uint64_t e = pt[m];
                if ((e & PAGE_PRESENT) && (e & PAGE_USER)) {
                    if (n < cap)
                        out[n] = (uint64_t)(e & ~(uint64_t)0xFFFULL);
                    n++;
                }
            }
        }
    }
    return n;
}

static void vmm_free_user_pages_locked(uint64_t root_pml4)
{
    uint64_t* pml4;
    uint64_t* pdpt;
    unsigned  j, k, m;

    if (root_pml4 == 0 || root_pml4 == VMM_PML4_BASE)
        return;

    pml4 = (uint64_t*)root_pml4;
    if (!(pml4[0] & PAGE_PRESENT))
        return;

    pdpt = (uint64_t*)(uint64_t)(pml4[0] & ~(uint64_t)0xFFFULL);
    for (j = 0; j < 512; j++) {
        uint64_t* pd;
        if (!(pdpt[j] & PAGE_PRESENT) || (pdpt[j] & VMM_PS_2MB))
            continue;
        pd = (uint64_t*)(uint64_t)(pdpt[j] & ~(uint64_t)0xFFFULL);
        for (k = 0; k < 512; k++) {
            uint64_t* pt;
            if (!(pd[k] & PAGE_PRESENT) || (pd[k] & VMM_PS_2MB))
                continue;
            pt = (uint64_t*)(uint64_t)(pd[k] & ~(uint64_t)0xFFFULL);
            for (m = 0; m < 512; m++) {
                uint64_t entry = pt[m];
                if ((entry & (PAGE_PRESENT | PAGE_USER)) ==
                    (PAGE_PRESENT | PAGE_USER)) {
                    pmm_free_block((void*)(uint64_t)(entry & ~(uint64_t)0xFFFULL));
                    pt[m] = 0;
                }
            }
        }
    }
}

void vmm_free_user_pages(uint64_t root_pml4)
{
    uint64_t f;

    if (root_pml4 == 0 || root_pml4 == VMM_PML4_BASE)
        return;
    spinlock_acquire(&vmm_lock, &f);
    vmm_free_user_pages_locked(root_pml4);
    spinlock_release(&vmm_lock, f);
}

void vmm_clear_user_range(uint64_t root_pml4, uint64_t va_start, uint64_t va_end)
{
    uint64_t a;
    uint64_t f;

    if (root_pml4 == 0)
        return;

    spinlock_acquire(&vmm_lock, &f);

    for (a = va_start & ~(uint64_t)0xFFFULL; a < va_end; a += PAGE_SIZE) {
        uint64_t* pml4;
        uint64_t* pdpt;
        uint64_t* pd;
        uint64_t* pt;

        pml4 = (uint64_t*)root_pml4;
        if (!(pml4[VMM_PML4_IDX(a)] & PAGE_PRESENT))
            continue;
        pdpt = (uint64_t*)(uint64_t)(pml4[VMM_PML4_IDX(a)] & ~(uint64_t)0xFFFULL);
        if (!(pdpt[VMM_PDPT_IDX(a)] & PAGE_PRESENT) ||
            (pdpt[VMM_PDPT_IDX(a)] & VMM_PS_2MB))
            continue;
        pd = (uint64_t*)(uint64_t)(pdpt[VMM_PDPT_IDX(a)] & ~(uint64_t)0xFFFULL);
        if (!(pd[VMM_PD_IDX(a)] & PAGE_PRESENT) || (pd[VMM_PD_IDX(a)] & VMM_PS_2MB))
            continue;
        pt = (uint64_t*)(uint64_t)(pd[VMM_PD_IDX(a)] & ~(uint64_t)0xFFFULL);
        if (!(pt[VMM_PT_IDX(a)] & PAGE_PRESENT))
            continue;
        if ((pt[VMM_PT_IDX(a)] & PAGE_USER) == 0)
            continue;

        pt[VMM_PT_IDX(a)] = 0;
        tlb_flush(a);
    }
    spinlock_release(&vmm_lock, f);
}

/* Internal variant: caller already holds vmm_lock. Used by vmm_clone_pml4
 * on failure path to avoid deadlock. */
void vmm_destroy_pml4_locked(uint64_t root_pml4)
{
    uint64_t* pml4;
    uint64_t* pdpt;
    unsigned  j, k;

    if (root_pml4 == 0 || root_pml4 == VMM_PML4_BASE)
        return;

    pml4 = (uint64_t*)root_pml4;
    if (!(pml4[0] & PAGE_PRESENT)) {
        pmm_free_block((void*)root_pml4);
        return;
    }
    pdpt = (uint64_t*)(uint64_t)(pml4[0] & ~(uint64_t)0xFFFULL);

    for (j = 0; j < 512; j++) {
        uint64_t* pd;
        if (!(pdpt[j] & PAGE_PRESENT) || (pdpt[j] & VMM_PS_2MB))
            continue;
        pd = (uint64_t*)(uint64_t)(pdpt[j] & ~(uint64_t)0xFFFULL);
        for (k = 0; k < 512; k++) {
            if (!(pd[k] & PAGE_PRESENT) || (pd[k] & VMM_PS_2MB))
                continue;
            pmm_free_block((void*)(uint64_t)(pd[k] & ~(uint64_t)0xFFFULL));
        }
        pmm_free_block((void*)pdpt[j]);
    }
    pmm_free_block((void*)pdpt);
    pmm_free_block((void*)root_pml4);
}

void vmm_destroy_pml4(uint64_t root_pml4)
{
    uint64_t f;

    spinlock_acquire(&vmm_lock, &f);
    vmm_destroy_pml4_locked(root_pml4);
    spinlock_release(&vmm_lock, f);
}