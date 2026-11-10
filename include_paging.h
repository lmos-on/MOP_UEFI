#ifndef MOP_PAGING_H
#define MOP_PAGING_H

#include <stdint.h>

/* ============================================================================
 *  MOP OS - x86_64 4-Level Paging Constants & Structures
 *
 *  Canonical 48-bit virtual address split:
 *
 *      [ PML4 ][ PDPT ][  PD   ][   PT   ][ page offset ]
 *      [47:39 ][38:30 ][29:21  ][20:12    ][  11:0     ]
 *      [  9b   ][  9b   ][  9b   ][   9b   ][   12b     ]
 *
 *  PTE/ PDE/ PDPTE/ PML4E format (bits 51:12 = physical frame address):
 *      Bit 0   P   Present
 *      Bit 1   R/W Read-Write (0 = read-only)
 *      Bit 2   U/S User/Supervisor (1 = ring-3 accessible)
 *      Bit 3   PWT Page-level Write-Through
 *      Bit 4   PCD Page-level Cache Disable
 *      Bit 5   A   Accessed (set by hardware on read/write)
 *      Bit 6   D   Dirty      (set by hardware on write)
 *      Bit 7   PAT Page Attribute Table
 *      Bit 8   G   Global (not flushed on CR3 change)
 *      Bit 9   AVL Available to software
 *      Bit 10  AVL Available to software
 *      Bit 11  NX  No-Execute (if EFER.NXE=1)
 *      Bit 12-51 Physical frame address (bits 12:51)
 *      Bit 52-62 Reserved (must be 0)
 *      Bit 63    XD  Execute-disable (NX)
 * ========================================================================== */

/* PTE flag bits (software-controlled low bits). */
#define PTE_P          (1ULL << 0)   /* Present */
#define PTE_RW         (1ULL << 1)   /* Read/Write */
#define PTE_USER       (1ULL << 2)   /* User/Supervisor */
#define PTE_PWT        (1ULL << 3)   /* Write-Through */
#define PTE_PCD        (1ULL << 4)   /* Cache-Disable */
#define PTE_A          (1ULL << 5)   /* Accessed (HW) */
#define PTE_D          (1ULL << 6)   /* Dirty     (HW) */
#define PTE_PAT        (1ULL << 7)   /* Page Attribute Table */
#define PTE_G          (1ULL << 8)   /* Global */
#define PTE_NX         (1ULL << 63)  /* No-Execute */

/* Common flag combinations. */
#define PTE_KERNEL_RW  (PTE_P | PTE_RW)                                  /* Ring 0 RW */
#define PTE_KERNEL_RO  (PTE_P)                                            /* Ring 0 RO */
#define PTE_USER_RW    (PTE_P | PTE_RW | PTE_USER)                        /* Ring 3 RW */
#define PTE_USER_RX    (PTE_P | PTE_USER)                                 /* Ring 3 RX */
#define PTE_USER_RX_NX (PTE_P | PTE_USER | PTE_NX)                        /* Ring 3 RX with NX */

/* 4 KiB page, 2 MiB huge-page, 1 GiB huge-page page-size bits. */
#define PDE_PS_2MB     (1ULL << 7)   /* Page Size in PD entry -> 2 MiB */
#define PDPTE_PS_1GB   (1ULL << 7)   /* Page Size in PDPT entry -> 1 GiB */

/* Index extraction macros. */
#define PML4_IDX(v)  ((((uint64_t)(v)) >> 39) & 0x1FFULL)
#define PDPT_IDX(v)  ((((uint64_t)(v)) >> 30) & 0x1FFULL)
#define PD_IDX(v)    ((((uint64_t)(v)) >> 21) & 0x1FFULL)
#define PT_IDX(v)    ((((uint64_t)(v)) >> 12) & 0x1FFULL)
#define PAGE_OFFSET(v) (((uint64_t)(v)) & 0xFFFULL)

#define PAGE_TABLE_ENTRIES 512
#define PAGE_TABLE_SIZE    (PAGE_TABLE_ENTRIES * 8)   /* 4096 bytes */

/* Canonical address check: bits 63:47 must be all-0 or all-1. */
static inline int vaddr_is_canonical(uint64_t vaddr)
{
    return ((vaddr >> 47) == 0) || ((vaddr >> 47) == 0x1FFFFULL);
}

/* Physical frame extraction from a PTE (bits 51:12). */
static inline uint64_t pte_frame(uint64_t entry)
{
    return entry & (~0ULL << 12) & (~0ULL >> 12);   /* bits 51:12 */
}

/* Make a PTE from a physical frame + flags. */
static inline uint64_t pte_make(uint64_t frame, uint64_t flags)
{
    return (frame & (~0ULL >> 12)) | (flags & 0xFFFULL) | PTE_P;
}

/* Page table base for the bootstrap identity map. */
#define BOOT_PML4_PA  0x1000ULL
#define BOOT_PDPT_PA  0x2000ULL
#define BOOT_PD_PA    0x3000ULL

#endif /* MOP_PAGING_H */