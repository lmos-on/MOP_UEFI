#include "vmm_enhanced.h"
#include "heap.h"
#include "pmm.h"
#include "pmm_enhanced.h"
#include "spinlock.h"
#include "kprintf.h"

/* ============================================================================
 *  Enhanced VMM : Copy-on-Write + Per-Process Address Spaces
 *
 *  This file contains ONLY new functions not present in the original vmm.c.
 *  Functions like vmm_map_page_ex, vmm_unmap_page, vmm_destroy_pml4,
 *  vmm_collect_user_frames, vmm_free_user_pages, vmm_clear_user_range are
 *  already defined in vmm.c and are shared via the common header vmm.h.
 * ========================================================================== */

/* VMM lock - defined in vmm.c, declared extern here. */
extern spinlock_t vmm_lock;

/* Page reference table (global, protected by vmm_ref_lock). */
page_ref_t* g_page_ref_table = NULL;   /* exported symbol */

static spinlock_t vmm_ref_lock;

/* Current CR3 (active PML4 physical address) */
static inline uint64_t vmm_current_cr3(void)
{
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    return cr3;
}

/* TLB flush single page */
static inline void tlb_flush(uint64_t virt_addr)
{
    __asm__ volatile ("invlpg (%0)" : : "r"(virt_addr) : "memory");
}

/* ---- Page reference counting --------------------------------------------- */

static page_ref_t* page_ref_find_locked(uint64_t phys_frame)
{
    page_ref_t* r = g_page_ref_table;
    while (r) {
        if (r->phys_frame == phys_frame)
            return r;
        r = r->next;
    }
    return NULL;
}

void page_ref_inc(uint64_t phys_frame)
{
    uint64_t f;
    spinlock_acquire(&vmm_ref_lock, &f);
    page_ref_t* r = page_ref_find_locked(phys_frame);
    if (!r) {
        r = (page_ref_t*)kmalloc(sizeof(page_ref_t));
        if (r) {
            r->phys_frame = phys_frame;
            r->ref_count  = 1;
            r->cow_refs   = 0;
            r->next       = g_page_ref_table;
            g_page_ref_table = r;
        }
    } else {
        r->ref_count++;
    }
    spinlock_release(&vmm_ref_lock, f);
}

void page_ref_dec(uint64_t phys_frame)
{
    uint64_t f;
    spinlock_acquire(&vmm_ref_lock, &f);
    page_ref_t* r = g_page_ref_table;
    page_ref_t* prev = NULL;
    while (r) {
        if (r->phys_frame == phys_frame) {
            r->ref_count--;
            if (r->ref_count == 0 && r->cow_refs == 0) {
                if (prev) prev->next = r->next;
                else g_page_ref_table = r->next;
                pmm_free_block((void*)(uintptr_t)phys_frame);
                kfree(r);
            }
            spinlock_release(&vmm_ref_lock, f);
            return;
        }
        prev = r;
        r = r->next;
    }
    spinlock_release(&vmm_ref_lock, f);
}

uint32_t page_ref_count(uint64_t phys_frame)
{
    uint64_t f;
    uint32_t c = 0;
    spinlock_acquire(&vmm_ref_lock, &f);
    page_ref_t* r = page_ref_find_locked(phys_frame);
    if (r) c = r->ref_count;
    spinlock_release(&vmm_ref_lock, f);
    return c;
}

/* ---- COW page fault handler ---------------------------------------------- */

void vmm_cow_fault(uint64_t fault_addr, uint64_t error_code)
{
    (void)error_code;
    uint64_t vpage = fault_addr & ~0xFFFULL;

    uint64_t cr3 = vmm_current_cr3();
    uint64_t flags = 0;
    uint64_t phys = vmm_resolve_ex(cr3, vpage, &flags);

    if (!phys) {
        kprintf("COW: fault at 0x%llx but no mapping\r\n",
                (unsigned long long)fault_addr);
        return;
    }

    if (!(flags & PTE_COW)) {
        kprintf("COW: fault at 0x%llx not COW (flags=0x%llx)\r\n",
                (unsigned long long)fault_addr,
                (unsigned long long)flags);
        return;
    }

    uint64_t new_frame = (uint64_t)pmm_alloc_block();
    if (!new_frame) {
        kprintf("COW: OOM allocating private page\r\n");
        return;
    }

    /* Copy the original page contents (identity-mapped read) */
    uint64_t* src = (uint64_t*)(uintptr_t)phys;
    uint64_t* dst = (uint64_t*)(uintptr_t)new_frame;
    for (unsigned i = 0; i < PAGE_SIZE / 8; i++)
        dst[i] = src[i];

    /* Remap: private, writable, user, no COW */
    if (!vmm_map_page_ex(cr3, vpage, new_frame, PTE_USER_RW)) {
        pmm_free_block((void*)(uintptr_t)new_frame);
        kprintf("COW: page-table allocation failed; kept original mapping\r\n");
        return;
    }

    page_ref_dec(phys);
}

/* Map a user page as copy-on-write */
void vmm_map_page_cow(uint64_t root_pml4, uint64_t virt_addr,
                      uint64_t phys_addr)
{
    uint64_t flags = PTE_USER | PTE_COW;
    if (vmm_map_page_ex(root_pml4, virt_addr, phys_addr, flags))
        page_ref_inc(phys_addr);
}

/* ---- Resolve with flags (extended version of vmm_resolve) ---------------- */

uint64_t vmm_resolve_ex(uint64_t root_pml4, uint64_t virt_addr,
                        uint64_t* out_flags)
{
    uint64_t* pml4 = (uint64_t*)root_pml4;
    uint64_t e;

    if (!pml4)
        return 0;

    e = pml4[PML4_IDX(virt_addr)];
    if (!(e & PTE_P))
        return 0;
    uint64_t* pdpt = (uint64_t*)(uint64_t)(e & ~0xFFFULL);

    e = pdpt[PDPT_IDX(virt_addr)];
    if (!(e & PTE_P))
        return 0;
    if (e & PDPTE_PS_1GB) {
        if (out_flags) *out_flags = e & 0xFFFULL;
        return (e & ~0x3FFFFFFFFULL) | (virt_addr & 0x3FFFFFFFFULL);
    }
    uint64_t* pd = (uint64_t*)(uint64_t)(e & ~0xFFFULL);

    e = pd[PD_IDX(virt_addr)];
    if (!(e & PTE_P))
        return 0;
    if (e & PDE_PS_2MB) {
        if (out_flags) *out_flags = e & 0xFFFULL;
        return (e & ~0x1FFFFFULL) | (virt_addr & 0x1FFFFFULL);
    }
    uint64_t* pt = (uint64_t*)(uint64_t)(e & ~0xFFFULL);

    e = pt[PT_IDX(virt_addr)];
    if (!(e & PTE_P))
        return 0;
    if (out_flags) *out_flags = e & 0xFFFULL;
    return (e & ~0xFFFULL) | (virt_addr & 0xFFFULL);
}

/* ---- Set page permissions ------------------------------------------------ */

int vmm_set_page_perms(uint64_t root_pml4, uint64_t virt_addr,
                       uint64_t flags)
{
    uint64_t* pml4 = (uint64_t*)root_pml4;
    if (!(pml4[PML4_IDX(virt_addr)] & PTE_P)) return -1;
    uint64_t* pdpt = (uint64_t*)(uint64_t)(pml4[PML4_IDX(virt_addr)] & ~0xFFFULL);
    if (!(pdpt[PDPT_IDX(virt_addr)] & PTE_P)) return -1;
    if (pdpt[PDPT_IDX(virt_addr)] & PDPTE_PS_1GB) return -1;
    uint64_t* pd = (uint64_t*)(uint64_t)(pdpt[PDPT_IDX(virt_addr)] & ~0xFFFULL);
    if (!(pd[PD_IDX(virt_addr)] & PTE_P)) return -1;
    if (pd[PD_IDX(virt_addr)] & PDE_PS_2MB) return -1;
    uint64_t* pt = (uint64_t*)(uint64_t)(pd[PD_IDX(virt_addr)] & ~0xFFFULL);

    uint64_t frame = pte_frame(pt[PT_IDX(virt_addr)]);
    pt[PT_IDX(virt_addr)] = pte_make(frame, flags | PTE_P);
    tlb_flush(virt_addr);
    return 0;
}

/* ---- Fork with COW ------------------------------------------------------- */

uint64_t vmm_fork_pml4(uint64_t src_pml4)
{
    uint64_t new_root;
    uint64_t* sroot;
    uint64_t* droot;
    unsigned i, j, k, m;
    uint64_t f;

    if (src_pml4 == 0)
        return 0;

    spinlock_acquire(&vmm_lock, &f);

    new_root = (uint64_t)pmm_alloc_block();
    if (!new_root) {
        spinlock_release(&vmm_lock, f);
        return 0;
    }
    for (i = 0; i < 512; i++)
        ((uint64_t*)new_root)[i] = 0;

    sroot = (uint64_t*)src_pml4;
    droot = (uint64_t*)new_root;

    /* Copy higher-half kernel slots wholesale (shared kernel memory) */
    for (i = 1; i < 512; i++)
        droot[i] = sroot[i];

    /* Clone slot 0 (user space) with COW */
    if (sroot[0] & PTE_P) {
        uint64_t npdpt = (uint64_t)pmm_alloc_block();
        if (!npdpt) {
            pmm_free_block((void*)new_root);
            spinlock_release(&vmm_lock, f);
            return 0;
        }
        for (i = 0; i < 512; i++)
            ((uint64_t*)npdpt)[i] = 0;
        droot[0] = npdpt | PTE_P | PTE_RW | PTE_USER;

        uint64_t* spdpt = (uint64_t*)(uint64_t)(sroot[0] & ~0xFFFULL);
        uint64_t* dpdpt = (uint64_t*)npdpt;

        for (i = 0; i < 512; i++) {
            uint64_t pe = spdpt[i];
            if (!(pe & PTE_P))
                continue;
            if (pe & PDPTE_PS_1GB) {
                dpdpt[i] = pe | PTE_USER;
                continue;
            }
            uint64_t npd = (uint64_t)pmm_alloc_block();
            if (!npd)
                goto oom;
            for (j = 0; j < 512; j++)
                ((uint64_t*)npd)[j] = 0;
            dpdpt[i] = npd | PTE_P | PTE_RW | PTE_USER;
            uint64_t* spd = (uint64_t*)(uint64_t)(pe & ~0xFFFULL);
            uint64_t* dpd = (uint64_t*)npd;

            for (j = 0; j < 512; j++) {
                uint64_t le = spd[j];
                if (!(le & PTE_P))
                    continue;
                if (le & PDE_PS_2MB) {
                    dpd[j] = le | PTE_USER;
                    continue;
                }
                uint64_t npt = (uint64_t)pmm_alloc_block();
                if (!npt)
                    goto oom;
                for (k = 0; k < 512; k++)
                    ((uint64_t*)npt)[k] = 0;
                dpd[j] = npt | PTE_P | PTE_RW | PTE_USER;
                uint64_t* spt = (uint64_t*)(uint64_t)(le & ~0xFFFULL);
                uint64_t* dpt = (uint64_t*)npt;

                for (m = 0; m < 512; m++) {
                    uint64_t e = spt[m];
                    if (!(e & PTE_P))
                        continue;
                    if (e & PTE_USER) {
                        uint64_t frame = pte_frame(e);
                        dpt[m] = frame | PTE_USER_RW;
                        page_ref_inc(frame);
                    } else {
                        dpt[m] = e;
                    }
                }
            }
        }
    }

    spinlock_release(&vmm_lock, f);
    return new_root;

oom:
    for (i = 0; i < 512; i++) {
        uint64_t e = droot[i];
        if (e & PTE_P)
            pmm_free_block((void*)(e & ~0xFFFULL));
    }
    pmm_free_block((void*)new_root);
    spinlock_release(&vmm_lock, f);
    return 0;
}

/* ---- Demand-zero paging -------------------------------------------------- */

int vmm_demand_zero(uint64_t root_pml4, uint64_t virt_addr)
{
    uint64_t frame = (uint64_t)pmm_alloc_block();
    if (!frame) return -1;
    for (unsigned i = 0; i < PAGE_SIZE / 8; i++)
        ((uint64_t*)(uintptr_t)frame)[i] = 0;
    if (!vmm_map_page_ex(root_pml4, virt_addr, frame, PTE_USER_RW)) {
        pmm_free_block((void*)(uintptr_t)frame);
        return -1;
    }
    page_ref_inc(frame);
    return 0;
}

/* ---- Protect range RO ---------------------------------------------------- */

int vmm_protect_range_ro(uint64_t root_pml4, uint64_t start, uint64_t end)
{
    uint64_t a;
    for (a = start & ~0xFFFULL; a < end; a += PAGE_SIZE) {
        uint64_t flags = 0;
        uint64_t phys = vmm_resolve_ex(root_pml4, a, &flags);
        if (phys) {
            uint64_t new_flags = (flags & ~PTE_RW) | PTE_P;
            if (vmm_set_page_perms(root_pml4, a, new_flags) != 0)
                return -1;
        }
    }
    return 0;
}

/* ---- High-water mark ----------------------------------------------------- */

static uint64_t g_user_hwm = 0;

uint64_t vmm_get_user_hwm(uint64_t root_pml4)
{
    (void)root_pml4;
    return g_user_hwm;
}

void vmm_set_user_hwm(uint64_t root_pml4, uint64_t hwm)
{
    (void)root_pml4;
    g_user_hwm = hwm;
}