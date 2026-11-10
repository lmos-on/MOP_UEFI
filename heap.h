#ifndef HEAP_H
#define HEAP_H

#include <stddef.h>
#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Kernel Heap Allocator (Step 2.3) : kmalloc / kfree
 *
 *  The heap lives in the CANONICAL HIGHER HALF of the virtual address space.
 *  Choosing 0xFFFF800000000000 forces the VMM to build a complete 4-level
 *  page-tree in PML4 index 256 (see heap_init), proving the full 39:12 walk
 *  works end-to-end instead of reusing the identity-mapped low 1 GiB.
 *
 *      heap base     = 0xFFFF800000000000   (PML4[256], PDPT[0], PD[0], PT[0])
 *      heap capacity = 16 MiB               (4096 x 4 KiB pages)
 *
 *  CHUNK HEADER (48 bytes, 16-aligned so payloads stay 16-aligned):
 *      +0  magic   uint64  HEAP_MAGIC sanity marker
 *      +8  size    uint64  total block size INCLUDING this header (16-aligned)
 *      +16 next    ptr     next  block in the address-sorted block list
 *      +24 prev    ptr     previous block in the block list
 *      +32 free    uint8   1 = free, 0 = allocated
 *      +33 pad     uint8+uint16+uint32 reserved for future use / tagging
 *  All blocks (used + free) form a doubly linked list sorted by address. The
 *  FIRST-FIT strategy scans it; SPLITS use the free tail; KFREE joins
 *  contiguous free neighbours (coalescing) to fight fragmentation.
 *
 *  Layout after a split (allocate `size` bytes rounded up to 16):
 *      [ hdr | payload ] [ hdr | payload ] ... [ remaining free block ]
 *          16-aligned       16-aligned
 *  kmalloc returns payload = block + 48; the block itself stays 16-aligned
 *  because all split points are multiples of 16.
 * ------------------------------------------------------------------------- */

#define HEAP_BASE       0xFFFF800000000000ULL   /* virtual heap start       */
#define HEAP_CAPACITY   (16UL * 1024UL * 1024UL) /* 16 MiB initial capacity */
#define HEAP_PAGES      (HEAP_CAPACITY / PAGE_SIZE)  /* 4096 x 4 KiB pages */

#define HEAP_ALIGN      16UL                /* payload alignment            */
#define HEAP_HEADER_SIZE 48UL               /* sizeof(heap_block) aligned   */
#define HEAP_MIN_SPLIT   (HEAP_HEADER_SIZE + HEAP_ALIGN)  /* 64 min free blk */
#define HEAP_MAGIC      0x4D534F4C57524F4DULL   /* "LOSURT.." marker        */

/* Maps HEAP_CAPACITY of physical pages into [HEAP_BASE, HEAP_BASE+HEAP_CAP)
 * through the VMM and seeds the single free block that spans all of it. */
void    heap_init(void);

/* Allocate >= `size` bytes: first-fit scan, split if possible, payload
 * 16-aligned. Returns NULL on OOM / size==0. */
void*   kmalloc(size_t size);

/* Release a kmalloc'd pointer: mark free, then merge with any contiguous
 * free predecessor/successor so adjacent chunks collapse into one block. */
void    kfree(void* ptr);

/* Introspection for the coalescing self-test: number of free blocks in the
 * list, and the sum of free block sizes (incl. headers). */
uint64_t heap_free_blocks(void);
uint64_t heap_total_free(void);

#endif /* HEAP_H */