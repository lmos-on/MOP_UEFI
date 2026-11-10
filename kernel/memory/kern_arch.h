#ifndef KERN_ARCH_H
#define KERN_ARCH_H

#include <stdint.h>
#include <stddef.h>

/* ============================================================================
 *  MOP OS - Core Architecture Constants
 *
 *  Single source of truth for page size, address splits, and PTE flags.
 *  All memory-management subsystems include this first.
 * ========================================================================== */

/* -------------------------------------------------------------------------- *
 *  Paging geometry                                                           *
 * -------------------------------------------------------------------------- */
#define PAGE_SIZE        4096ULL
#define PAGE_SHIFT       12ULL
#define PAGE_TABLE_ENTRIES 512
#define PAGE_TABLE_SIZE  (PAGE_TABLE_ENTRIES * 8ULL)   /* 4096 bytes */

/* 48-bit canonical virtual address split (x86-64): */
#define PML4_SHIFT       39
#define PDPT_SHIFT       30
#define PD_SHIFT         21
#define PT_SHIFT         12

#define PML4_IDX(v)      ((((uint64_t)(v)) >> PML4_SHIFT) & 0x1FFULL)
#define PDPT_IDX(v)      ((((uint64_t)(v)) >> PDPT_SHIFT) & 0x1FFULL)
#define PD_IDX(v)        ((((uint64_t)(v)) >> PD_SHIFT) & 0x1FFULL)
#define PT_IDX(v)        ((((uint64_t)(v)) >> PT_SHIFT) & 0x1FFULL)
#define PAGE_OFFSET(v)   (((uint64_t)(v)) & 0xFFFULL)

/* Canonical address check: bits 63:47 all-0 or all-1. */
static inline int vaddr_is_canonical(uint64_t vaddr)
{
    return ((vaddr >> 47) == 0ULL) || ((vaddr >> 47) == 0x1FFFFULL);
}

/* -------------------------------------------------------------------------- *
 *  PTE flag bits (low 12 bits of a 64-bit entry)                             *
 * -------------------------------------------------------------------------- */
#define PTE_P            (1ULL << 0)   /* Present */
#define PTE_RW           (1ULL << 1)   /* Read/Write */
#define PTE_USER         (1ULL << 2)   /* User/Supervisor (Ring 3 accessible) */
#define PTE_PWT          (1ULL << 3)   /* Page-level Write-Through */
#define PTE_PCD          (1ULL << 4)   /* Page-level Cache-Disable */
#define PTE_A            (1ULL << 5)   /* Accessed (HW) */
#define PTE_D            (1ULL << 6)   /* Dirty (HW) */
#define PTE_PAT          (1ULL << 7)   /* Page Attribute Table */
#define PTE_G            (1ULL << 8)   /* Global */
#define PTE_COW          (1ULL << 9)   /* Software: Copy-On-Write marker */
#define PTE_NX           (1ULL << 63)  /* No-Execute */

/* Common combinations */
#define PTE_KERNEL_RW    (PTE_P | PTE_RW)
#define PTE_KERNEL_RO    (PTE_P)
#define PTE_USER_RW      (PTE_P | PTE_RW | PTE_USER)
#define PTE_USER_RX      (PTE_P | PTE_USER)
#define PTE_USER_RX_NX   (PTE_P | PTE_USER | PTE_NX)

/* Page-size bits in directory entries */
#define PDE_PS_2MB       (1ULL << 7)
#define PDPTE_PS_1GB     (1ULL << 7)

/* Physical frame extraction from PTE (bits 51:12) */
static inline uint64_t pte_frame(uint64_t entry)
{
    return (entry >> 12) & 0xFFFFFFFFFFFFFULL;   /* bits 51:12 */
}

static inline uint64_t pte_make(uint64_t frame, uint64_t flags)
{
    return ((frame << 12) & (~0ULL >> 12)) | (flags & 0xFFFULL) | PTE_P;
}

/* -------------------------------------------------------------------------- *
 *  Bootstrap page-table roots                                                *
 * -------------------------------------------------------------------------- */
#define BOOT_PML4_PA     0x1000ULL
#define BOOT_PDPT_PA     0x2000ULL
#define BOOT_PD_PA       0x3000ULL

#endif /* KERN_ARCH_H */