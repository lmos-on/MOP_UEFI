#include <stdint.h>
#include "heap.h"
#include "pmm.h"
#include "vmm.h"
#include "spinlock.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Kernel Heap Allocator : implementation (Step 2.3)
 *
 *  The whole heap is one doubly-linked, address-sorted list of heap_block
 *  headers (see heap.h). Address arithmetic keeps it simple and deterministic:
 *
 *      next block always lives at (uintptr)block + block->size
 *
 *  so COALESCING is just: if next->free && next == block + block->size, fold
 *  next's size into block and unlink it. First-fit allocation walks the list
 *  order and splits at the exact rounded size when the leftover is big enough
 *  to hold at least HEAP_MIN_SPLIT bytes of a usable free fragment.
 * ------------------------------------------------------------------------- */

/* Header of every chunk (used AND free). sizeof == HEAP_HEADER_SIZE == 48. */
typedef struct heap_block heap_block_t;

struct heap_block
{
    uint64_t     magic;     /* HEAP_MAGIC                                   */
    uint64_t     size;      /* total size INCLUDING header, 16-aligned      */
    heap_block_t* next;     /* next block (higher address) in the list      */
    heap_block_t* prev;     /* previous block (lower address) in the list   */
    uint8_t      free;      /* 1 = free, 0 = allocated                      */
    uint8_t      reserved0;
    uint16_t     reserved1;
    uint32_t     reserved2; /* layout: 8+8+8+8+1+1+2+4 = 48 bytes           */
};

/* Head of the block list (= the block at HEAP_BASE). Never moves. */
static heap_block_t* s_head = 0;

/* Step 10.2: first-fit/split/coalesce mutates shared list links - one
 * irq-safe lock for the whole allocator (leaf: never sleeps, never nests;
 * heap never calls back into the PMM after heap_init). */
static spinlock_t heap_lock;

/* ---------------------------------------------------------------------------
 *  heap_init : reserve virtual space, map physical pages, seed free block.
 *
 *  Maps HEAP_PAGES through vmm_map_page: the 16 MiB virtual heap occupies
 *  eight page tables below one PD. Then [HEAP_BASE, HEAP_BASE+HEAP_CAPACITY)
 *  becomes ONE free block of HEAP_CAPACITY bytes (header + payload).
 * ------------------------------------------------------------------------ */
void heap_init(void)
{
    uint64_t virt;
    uint64_t phys;
    uint64_t failed_at;
    heap_block_t* h;

    spinlock_init(&heap_lock);
    for (virt = 0; virt < HEAP_CAPACITY; virt += PAGE_SIZE) {
        phys = (uint64_t)pmm_alloc_block();
        if (!phys || !vmm_map_page(HEAP_BASE + virt, phys,
                                    PAGE_PRESENT | PAGE_WRITABLE)) {
            failed_at = virt;
            if (phys)
                pmm_free_block((void*)phys);
            while (virt != 0) {
                uint64_t mapped_va;
                uint64_t mapped_phys;
                virt -= PAGE_SIZE;
                mapped_va = HEAP_BASE + virt;
                mapped_phys = vmm_resolve(VMM_PML4_BASE, mapped_va) &
                              ~(uint64_t)(PAGE_SIZE - 1u);
                vmm_unmap_page(mapped_va);
                if (mapped_phys)
                    pmm_free_block((void*)mapped_phys);
            }
            kprintf("HEAP: initialization failed at offset 0x%llx; required 16 MiB, free RAM=%llu KiB\r\n",
                    (unsigned long long)failed_at,
                    (unsigned long long)(pmm_get_free_memory() / 1024u));
            for (;;)
                __asm__ volatile ("hlt");
        }
    }

    h           = (heap_block_t*)HEAP_BASE;
    h->magic    = HEAP_MAGIC;
    h->size     = HEAP_CAPACITY;   /* entire heap, already 16-aligned       */
    h->next     = 0;
    h->prev     = 0;
    h->free     = 1;
    s_head      = h;
    kprintf("HEAP: initialized 16 MiB (%llu pages) at 0x%llx\r\n",
            (unsigned long long)HEAP_PAGES,
            (unsigned long long)HEAP_BASE);
}

/* ---------------------------------------------------------------------------
 *  kmalloc : first-fit allocator with splitting.
 *
 *  requested size is rounded to HEAP_ALIGN (16), then HEAP_HEADER_SIZE (48)
 *  is added for the new block's own header. Walk the sorted list; the first
 *  FREE block big enough is taken. If it can shed a fragment >= HEAP_MIN_SPLIT
 *  (64) a new free block is spliced in right after it; otherwise the whole
 *  block is handed over (a few bytes of internal waste is fine).
 * ------------------------------------------------------------------------ */
void* kmalloc(size_t size)
{
    heap_block_t*  b;                /* candidate free block                */
    heap_block_t*  nb;               /* split-off remainder (free)          */
    uint64_t       need;             /* full size of the new used block     */
    uint64_t       f;
    void*          ret = 0;

    if (size == 0)
        return 0;

    need = (uint64_t)(size + HEAP_ALIGN - 1) & ~(uint64_t)(HEAP_ALIGN - 1);
    need += HEAP_HEADER_SIZE;

    spinlock_acquire(&heap_lock, &f);
    for (b = s_head; b; b = b->next) {
        if (!b->free || b->size < need)
            continue;

        /* Split: enough left over to form a usable free fragment?          */
        if (b->size >= need + HEAP_MIN_SPLIT) {
            nb           = (heap_block_t*)((uint8_t*)b + need);
            nb->magic    = HEAP_MAGIC;
            nb->size     = b->size - need;
            nb->free     = 1;
            nb->next     = b->next;
            nb->prev     = b;
            if (b->next)
                b->next->prev = nb;
            b->next      = nb;
            b->size      = need;     /* shrink used block down to `need`    */
        }

        b->free = 0;                 /* mark allocated                      */
        ret = (void*)((uint8_t*)b + HEAP_HEADER_SIZE);   /* 16-aligned    */
        break;
    }
    spinlock_release(&heap_lock, f);
    return ret;                        /* 0 when full                       */
}

/* ---------------------------------------------------------------------------
 *  kfree : mark free and COALESCE with adjacent free neighbours.
 *
 *  After marking, first try to merge with the NEXT block: it is contiguous
 *  (same list order == ascending addresses) when next->free && next is
 *  exactly b + b->size. Fold and repeat while the tail stays free. Then try
 *  the PREVIOUS block the same way (prev->free && b == prev + prev->size);
 *  merging upward keeps the surviving header at the lower address, so the
 *  address-sorted order is preserved.
 * ------------------------------------------------------------------------ */
void kfree(void* ptr)
{
    heap_block_t* b;
    heap_block_t* p;
    uint64_t      f;

    if (!ptr)
        return;

    b = (heap_block_t*)((uint8_t*)ptr - HEAP_HEADER_SIZE);
    if (b->magic != HEAP_MAGIC)      /* corrupt / foreign pointer           */
        return;

    spinlock_acquire(&heap_lock, &f);
    b->free = 1;

    /* Merge with next block(s). */
    while (b->next && b->next->free &&
           (uint64_t)b->next == (uint64_t)b + b->size) {
        b->size += b->next->size;
        b->next  = b->next->next;
        if (b->next)
            b->next->prev = b;
    }

    /* Merge with previous block. */
    p = b->prev;
    if (p && p->free && (uint64_t)b == (uint64_t)p + p->size) {
        p->size += b->size;
        p->next  = b->next;
        if (b->next)
            b->next->prev = p;
    }
    spinlock_release(&heap_lock, f);
}

/* ---------------------------------------------------------------------------
 *  Introspection used by the coalescing self-test in kernel_main.
 * ------------------------------------------------------------------------ */
uint64_t heap_free_blocks(void)
{
    heap_block_t* b;
    uint64_t      n = 0;
    uint64_t      f;

    spinlock_acquire(&heap_lock, &f);
    for (b = s_head; b; b = b->next)
        if (b->free)
            n++;
    spinlock_release(&heap_lock, f);
    return n;
}

uint64_t heap_total_free(void)
{
    heap_block_t* b;
    uint64_t      t = 0;
    uint64_t      f;

    spinlock_acquire(&heap_lock, &f);
    for (b = s_head; b; b = b->next)
        if (b->free)
            t += b->size;    /* includes the 48-byte headers of free blocks */
    spinlock_release(&heap_lock, f);
    return t;
}