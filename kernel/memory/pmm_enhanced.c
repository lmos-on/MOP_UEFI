#include "pmm_enhanced.h"
#include "spinlock.h"
#include "kprintf.h"

/* ============================================================================
 *  Enhanced PMM : Bitmap + Buddy Allocator
 *
 *  Bitmap: 1 bit per physical page. 1 = page is managed (usable RAM).
 *  Buddy:  power-of-2 runs carved from managed pages.
 *
 *  Per-frame metadata: first 8 bytes of each 4 KiB frame.
 *    - When FREE:  bytes[0:8] = next pointer in intrusive free list
 *    - When ALLOC: bytes[0:8] = order (low 6 bits) | ALLOCATED flag
 *                   bytes[8:16] = base_page (for coalescing validation)
 * ========================================================================== */

/* Internal state */
static uint64_t*   s_pmm_bitmap;     /* 1 bit per page: 1 = managed */
static uint64_t    s_pmm_pages;      /* total managed frames */
static uint64_t    s_pmm_mem_size;   /* total physical RAM bytes */
static uint64_t    s_pmm_bitmap_storage[4096] __attribute__((aligned(PAGE_SIZE)));
static spinlock_t  s_pmm_lock;

/* Buddy free lists - one intrusive singly-linked list per order. */
void*   g_buddy_free_lists[PMM_BUDDY_MAX_ORDER + 1] = { NULL };
uint64_t g_buddy_bitmap[4096] = { 0 };

/* Global E820 table */
e820_entry_t g_e820_map[E820_MAX_ENTRIES];
uint32_t     g_e820_count = 0;

/* Default E820 map (QEMU 128 MiB) */
static const e820_entry_t s_default_e820[] = {
    { 0x0000000000000000ULL, 0x000000000009FC00ULL, E820_TYPE_USABLE, 0 },
    { 0x000000000009FC00ULL, 0x0000000000000400ULL, E820_TYPE_RESERVED, 0 },
    { 0x00000000000A0000ULL, 0x0000000000020000ULL, E820_TYPE_RESERVED, 0 },
    { 0x00000000000C0000ULL, 0x0000000000020000ULL, E820_TYPE_RESERVED, 0 },
    { 0x00000000000E0000ULL, 0x0000000000020000ULL, E820_TYPE_RESERVED, 0 },
    { 0x0000000000100000ULL, 0x0000000007F00000ULL, E820_TYPE_USABLE, 0 },
};

/* ---- Bitmap primitives --------------------------------------------------- */

static inline uint64_t pmm_page_index(uint64_t phys_addr)
{
    return phys_addr >> PAGE_SHIFT;
}

static inline void pmm_bitmap_set(uint64_t* bm, uint64_t page)
{
    bm[page >> 6] |= (1ULL << (page & 63));
}

static inline void pmm_bitmap_clear(uint64_t* bm, uint64_t page)
{
    bm[page >> 6] &= ~(1ULL << (page & 63));
}

static inline int pmm_bitmap_test(uint64_t* bm, uint64_t page)
{
    return (bm[page >> 6] >> (page & 63)) & 1ULL;
}

/* ---- Buddy split --------------------------------------------------------- */

/* Split block at base_page of `order` down to `target_order`, inserting
 * each intermediate upper-half buddy into its order's free list. */
static void buddy_split(uint64_t base_page, unsigned order,
                        unsigned target_order)
{
    while (order > target_order) {
        unsigned child = order - 1;
        uint64_t buddy = base_page + (1ULL << child);

        /* Mark both halves as managed */
        pmm_bitmap_set(g_buddy_bitmap, base_page);
        pmm_bitmap_set(g_buddy_bitmap, buddy);

        /* Insert upper-half buddy into child's free list */
        uint64_t* buddy_ptr = (uint64_t*)((uintptr_t)buddy << PAGE_SHIFT);
        buddy_ptr[0] = (uint64_t)(uintptr_t)g_buddy_free_lists[child];
        g_buddy_free_lists[child] = (void*)(uintptr_t)(buddy << PAGE_SHIFT);

        /* Lower half continues as base_page at child order */
        order = child;
    }
}

/* ---- Allocation ---------------------------------------------------------- */

void* pmm_alloc_buddy(unsigned order)
{
    uint64_t f;
    void* ret = NULL;

    if (order > PMM_BUDDY_MAX_ORDER)
        return NULL;

    spinlock_acquire(&s_pmm_lock, &f);

    /* Find smallest order >= `order` with a non-empty free list */
    unsigned found = order;
    while (found <= PMM_BUDDY_MAX_ORDER &&
           g_buddy_free_lists[found] == NULL)
        found++;

    if (found <= PMM_BUDDY_MAX_ORDER) {
        /* Pop head from free list at `found` */
        void* head = g_buddy_free_lists[found];
        uint64_t base_page = ((uint64_t)(uintptr_t)head) >> PAGE_SHIFT;

        uint64_t* page_ptr = (uint64_t*)((uintptr_t)(base_page << PAGE_SHIFT));
        g_buddy_free_lists[found] = (void*)(uintptr_t)page_ptr[0];
        pmm_bitmap_clear(g_buddy_bitmap, base_page);

        /* Split down to requested order */
        if (found > order)
            buddy_split(base_page, found, order);

        /* Mark allocated: store order + base page in metadata */
        uint64_t* hdr = (uint64_t*)((uintptr_t)(base_page << PAGE_SHIFT));
        hdr[0] = (uint64_t)order | PAGE_META_ALLOCATED;
        hdr[1] = base_page;

        ret = (void*)(uintptr_t)(base_page << PAGE_SHIFT);
    }

    spinlock_release(&s_pmm_lock, f);
    return ret;
}

/* ---- Free with coalescing ------------------------------------------------ */

void pmm_free_buddy(void* addr, unsigned order)
{
    uint64_t f;
    uint64_t base_page = ((uint64_t)(uintptr_t)addr) >> PAGE_SHIFT;

    if (!addr || order > PMM_BUDDY_MAX_ORDER)
        return;
    if (base_page >= s_pmm_pages)
        return;

    spinlock_acquire(&s_pmm_lock, &f);

    /* Validate: page must be allocated (has ALLOCATED flag set) */
    uint64_t* hdr = (uint64_t*)((uintptr_t)(base_page << PAGE_SHIFT));
    if ((hdr[0] & PAGE_META_ALLOCATED) == 0) {
        /* Already free or not in buddy pool - double-free guard */
        spinlock_release(&s_pmm_lock, f);
        return;
    }

    /* Coalesce upward */
    unsigned cur_order = order;
    uint64_t cur_page = base_page;

    while (cur_order < PMM_BUDDY_MAX_ORDER) {
        uint64_t buddy = cur_page ^ (1ULL << cur_order);

        /* Check if buddy is a free head at cur_order */
        int buddy_free = 0;
        void* node = g_buddy_free_lists[cur_order];
        while (node) {
            uint64_t np = ((uint64_t)(uintptr_t)node) >> PAGE_SHIFT;
            if (np == buddy) { buddy_free = 1; break; }
            node = *(void**)node;
        }

        if (!buddy_free)
            break;

        /* Unlink buddy from free list at cur_order */
        void** head = (void**)&g_buddy_free_lists[cur_order];
        void* prev = NULL;
        node = *head;
        while (node) {
            uint64_t np = ((uint64_t)(uintptr_t)node) >> PAGE_SHIFT;
            if (np == buddy) {
                if (prev) *(void**)prev = *(void**)node;
                else *head = *(void**)node;
                break;
            }
            prev = node;
            node = *(void**)node;
        }
        pmm_bitmap_clear(g_buddy_bitmap, buddy);

        /* Merged block base is lower address */
        if (buddy < cur_page)
            cur_page = buddy;
        cur_order++;
    }

    /* Insert merged block into free list at cur_order */
    {
        void** head = (void**)&g_buddy_free_lists[cur_order];
        uint64_t* page_ptr = (uint64_t*)((uintptr_t)(cur_page << PAGE_SHIFT));
        page_ptr[0] = (uint64_t)(uintptr_t)*head;
        *head = (void*)(uintptr_t)(cur_page << PAGE_SHIFT);
        pmm_bitmap_set(g_buddy_bitmap, cur_page);
    }

    spinlock_release(&s_pmm_lock, f);
}

/* ---- Initialization from E820 ------------------------------------------- */

void pmm_enhanced_init(const e820_entry_t* e820, uint32_t e820_n,
                       uint64_t* bitmap_out)
{
    uint64_t i, j;
    uint64_t max_addr = 0;

    spinlock_init(&s_pmm_lock);

    /* Clear buddy lists and bitmap */
    for (i = 0; i <= PMM_BUDDY_MAX_ORDER; i++)
        g_buddy_free_lists[i] = NULL;
    for (i = 0; i < 4096; i++)
        g_buddy_bitmap[i] = 0;

    s_pmm_bitmap = bitmap_out ? bitmap_out : s_pmm_bitmap_storage;

    /* Determine total memory from E820 or default */
    s_pmm_mem_size = 0;
    if (e820 && e820_n > 0) {
        g_e820_count = e820_n;
        for (i = 0; i < e820_n && i < E820_MAX_ENTRIES; i++) {
            g_e820_map[i] = e820[i];
            if (e820[i].type == E820_TYPE_USABLE) {
                uint64_t end = e820[i].base_addr + e820[i].length;
                if (end > s_pmm_mem_size)
                    s_pmm_mem_size = end;
            }
        }
    } else {
        g_e820_count = sizeof(s_default_e820) / sizeof(s_default_e820[0]);
        for (i = 0; i < g_e820_count; i++) {
            g_e820_map[i] = s_default_e820[i];
            if (s_default_e820[i].type == E820_TYPE_USABLE) {
                uint64_t end = s_default_e820[i].base_addr +
                               s_default_e820[i].length;
                if (end > s_pmm_mem_size)
                    s_pmm_mem_size = end;
            }
        }
    }

    s_pmm_pages = s_pmm_mem_size >> PAGE_SHIFT;
    if (s_pmm_pages > (256ULL * 1024ULL))   /* cap at 256k pages (1 GiB) */
        s_pmm_pages = 256ULL * 1024ULL;

    /* Step 1: Mark all pages in usable E820 ranges as managed */
    for (i = 0; i < g_e820_count; i++) {
        if (g_e820_map[i].type != E820_TYPE_USABLE)
            continue;
        uint64_t base = g_e820_map[i].base_addr;
        uint64_t len  = g_e820_map[i].length;
        uint64_t p0   = base >> PAGE_SHIFT;
        uint64_t p1   = (base + len + PAGE_SIZE - 1) >> PAGE_SHIFT;
        if (p1 > s_pmm_pages) p1 = s_pmm_pages;
        for (j = p0; j < p1; j++) {
            if (j < (0x00200000ULL >> PAGE_SHIFT))
                continue;   /* never mark page tables / kernel / stacks as managed */
            pmm_bitmap_set(g_buddy_bitmap, j);
        }
    }

    /* Step 2: Insert every *managed* page as order-0 free blocks.
     * CRITICAL: only touch pages whose buddy_bitmap bit is set (usable RAM).
     * Pages 0x0..0x200000 hold the boot page tables (PML4/PDPT/PD at
     * 0x1000/0x2000/0x3000), the IDT, the kernel image, etc. Writing the
     * buddy free-list pointer into them corrupts the page tables and causes
     * a Page Fault at 0x3000. Skip any page that is not marked managed. */
    for (j = 0; j < s_pmm_pages; j++) {
        if (pmm_bitmap_test(g_buddy_bitmap, j) == 0)
            continue;   /* not managed RAM - do not touch */
        /* Never use the first 2 MiB (page tables, IDT, kernel, stacks). */
        if (j < (0x00200000ULL >> PAGE_SHIFT))
            continue;
        uint64_t* page_ptr = (uint64_t*)((uintptr_t)(j << PAGE_SHIFT));
        page_ptr[0] = (uint64_t)(uintptr_t)g_buddy_free_lists[0];
        g_buddy_free_lists[0] = (void*)(uintptr_t)(j << PAGE_SHIFT);
    }

    /* Step 3: Initial coalescing pass - merge adjacent order-0 blocks upward */
    for (unsigned ord = 0; ord < PMM_BUDDY_MAX_ORDER; ord++) {
        void* node = g_buddy_free_lists[ord];
        while (node) {
            uint64_t np = ((uint64_t)(uintptr_t)node) >> PAGE_SHIFT;
            uint64_t buddy = np ^ (1ULL << ord);

            int buddy_free = 0;
            void* n2 = g_buddy_free_lists[ord];
            while (n2) {
                uint64_t n2p = ((uint64_t)(uintptr_t)n2) >> PAGE_SHIFT;
                if (n2p == buddy) { buddy_free = 1; break; }
                n2 = *(void**)n2;
            }

            if (buddy_free && buddy < np) {
                /* Remove both from order ord */
                void** head = (void**)&g_buddy_free_lists[ord];
                void* prev = NULL;
                void* n = *head;
                while (n) {
                    uint64_t npp = ((uint64_t)(uintptr_t)n) >> PAGE_SHIFT;
                    if (npp == np || npp == buddy) {
                        if (prev) *(void**)prev = *(void**)n;
                        else *head = *(void**)n;
                        break;
                    }
                    prev = n;
                    n = *(void**)n;
                }
                uint64_t merged = (np < buddy) ? np : buddy;
                void** h2 = (void**)&g_buddy_free_lists[ord + 1];
                uint64_t* mp = (uint64_t*)((uintptr_t)(merged << PAGE_SHIFT));
                mp[0] = (uint64_t)(uintptr_t)*h2;
                *h2 = (void*)(uintptr_t)(merged << PAGE_SHIFT);
            }
            node = *(void**)node;
        }
    }
    
    kprintf("PMM: enhanced init complete - %llu MiB RAM, %llu managed pages\r\n",
            (unsigned long long)(s_pmm_mem_size / (1024ULL * 1024ULL)),
            (unsigned long long)s_pmm_pages);
}

/* ---- Queries ------------------------------------------------------------- */

uint64_t pmm_enhanced_free_memory(void)
{
    uint64_t free = 0;
    uint64_t f;
    unsigned ord;

    spinlock_acquire(&s_pmm_lock, &f);
    for (ord = 0; ord <= PMM_BUDDY_MAX_ORDER; ord++) {
        void* node = g_buddy_free_lists[ord];
        while (node) {
            free += (1ULL << ord);
            node = *(void**)node;
        }
    }
    spinlock_release(&s_pmm_lock, f);
    return free * PAGE_SIZE;
}

uint64_t pmm_enhanced_used_memory(void)
{
    return s_pmm_mem_size - pmm_enhanced_free_memory();
}

uint64_t pmm_enhanced_total_memory(void)
{
    return s_pmm_mem_size;
}

/* ---- Reserve range ------------------------------------------------------- */

void pmm_enhanced_reserve_range(uint64_t base, uint64_t length)
{
    uint64_t f;
    uint64_t p0 = base >> PAGE_SHIFT;
    uint64_t p1 = (base + length + PAGE_SIZE - 1) >> PAGE_SHIFT;
    if (p1 > s_pmm_pages) p1 = s_pmm_pages;

    spinlock_acquire(&s_pmm_lock, &f);
    for (uint64_t j = p0; j < p1; j++)
        pmm_bitmap_clear(g_buddy_bitmap, j);
    spinlock_release(&s_pmm_lock, f);
}

/* ---- Debug dump ---------------------------------------------------------- */

void pmm_enhanced_dump(void)
{
    kprintf("PMM buddy state:\r\n");
    for (unsigned ord = 0; ord <= PMM_BUDDY_MAX_ORDER; ord++) {
        uint64_t count = 0;
        void* node = g_buddy_free_lists[ord];
        while (node) { count++; node = *(void**)node; }
        if (count)
            kprintf("  order %u: %llu free block(s) of %llu KiB\r\n",
                    ord, (unsigned long long)count,
                    (unsigned long long)((1ULL << ord) * 4ULL));
    }
}