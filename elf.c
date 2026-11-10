#include <stdint.h>
#include <stddef.h>
#include "elf.h"
#include "vfs.h"
#include "heap.h"
#include "pmm.h"
#include "vmm.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - ELF64 loader : implementation (Step 4.3)
 *
 *  SEGMENT MEMORY + PAGE-ALIGNMENT HANDLING
 *
 *  p_vaddr does not have to be page aligned and p_filesz does not have to be
 *  a multiple of 4096.  The loader therefore maps WHOLE pages:
 *
 *     start_page = p_vaddr & ~0xFFF        (the page that CONTAINS p_vaddr)
 *     end        = p_vaddr + p_memsz
 *
 *  For every 4 KiB page [page, page+4096) that intersects [start_page, end):
 *     1. a fresh physical block is taken from the PMM,
 *     2. vmm_map_page() installs it at `page` with USER|WRITABLE (and warns
 *        the boot 2 MiB huge page so the leaf is a 4 KiB entry),
 *     3. bytes are copied from the file image for the slice that lies inside
 *        [p_vaddr, p_vaddr + p_filesz) - everything later in that page or in
 *        later pages up to p_vaddr + p_memsz is WRITTEN AS ZERO, performing
 *        the mandatory BSS fill.
 *
 *  The copy is expressed in VIRTUAL addresses; the kernel writes through the
 *  just-mapped U/S pages exactly as a ring-0 writer is allowed to.
 *
 *  BSS ZERO-FILL
 *  .bss lives in a PT_LOAD whose p_memsz > p_filesz (the SHT_NOBITS section
 *  contributes footprint but no bytes).  Filesz bytes are copied, the rest of
 *  [vaddr+filesz, vaddr+memsz) is zeroed page by page, so an application that
 *  later reads its BSS sees the C guarantee of zero-initialized statics.
 * ------------------------------------------------------------------------- */

/* Map + fill one PT_LOAD segment.  `pg`/`pgnr` is a per-load registry of
 * {virtual page, physical frame} pairs already handed out, so two PT_LOADs
 * sharing a boundary page (a tiny text read followed by a read-only rodata
 * that starts in the SAME 4 KiB page - perfectly ordinary for a small ET_EXEC)
 * do NOT clobber each other: the first segment to touch a page allocates +
 * maps it, the later segment reuses the pair and only stamps its own byte
 * range.  Since PT_LOAD virtual ranges are monotonically ordered and never
 * overlap, a byte ever belongs to exactly one segment.  Returns 0 / negative
 * error code. */
#define ELF_MAX_TRACKED_PAGES 9216 /* 36 MiB of mapped PT_LOAD pages */

typedef struct {
    uint64_t va;            /* virtual page (USER|WRITABLE in root_pml4)   */
    uint64_t pa;            /* physical frame behind that page             */
} elf_page_t;

static int elf_map_segment(const uint8_t* fimage, uint32_t fsize,
                           const Elf64_Phdr* ph, uint64_t root_pml4,
                           elf_page_t* pg, uint32_t* pgnr)
{
    uint64_t   vaddr = ph->p_vaddr;
    uint64_t   fsz   = ph->p_filesz;
    uint64_t   msz   = ph->p_memsz;
    uint64_t   start = vaddr & ~0xFFFULL;         /* first WHOLE page touched   */
    uint64_t   end   = vaddr + msz;               /* exclusive end (no wrap:     */
                                                  /*  caller bounds-checked)    */
    uint64_t   fend  = vaddr + fsz;               /* exclusive end of file data  */
    uint64_t   cur   = vmm_current_cr3();         /* the space active right now  */
    uint64_t   page;

    /* Sanity: the whole segment must stay well inside the 4 KiB page space. */
    if ((end - start) > (16ULL << 30))
        return -10;

    for (page = start; page < end; page += PAGE_SIZE) {
        uint8_t* dst;
        uint64_t plim = page + PAGE_SIZE < end ? page + PAGE_SIZE : end;
        uint64_t pa   = 0;
        uint64_t a;
        uint32_t i;
        int      seen = 0;

        for (i = 0; i < *pgnr; i++) {            /* already handed out before? */
            if (pg[i].va == page) { seen = 1; pa = pg[i].pa; break; }
        }
        if (!seen) {
            if (*pgnr >= ELF_MAX_TRACKED_PAGES)
                return -12;                      /* registry overrun (sanity)  */
            pa = (uint64_t)pmm_alloc_block();
            if (pa == 0)
                return -11;                      /* pmm exhausted mid-segment  */
            if (!vmm_map_page_ex(root_pml4, page, pa,
                                 PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER)) {
                pmm_free_block((void*)pa);
                return -16;                      /* page-table allocation OOM */
            }
            pg[*pgnr].va = page;
            pg[*pgnr].pa = pa;
            (*pgnr)++;
        }

        /* Write the segment bytes through the RIGHT alias for this load:
         *   - Loading into the CURRENT address space: the page was just mapped
         *     at `page`, so write through its virtual address.
         *   - Loading a SKELETON process (SPAWN): `page`'s new PTE lives in a
         *     PML4 that is NOT in CR3 yet, so it cannot be written through a
         *     virtual address; write through the PA identity alias instead -
         *     low memory is identity-mapped in every alive address space, and
         *     the freshly allocated frame is guaranteed not to be a user leaf
         *     of the active space (the PMM never hands out a live frame). */
        dst = (root_pml4 == cur) ? (uint8_t*)(uintptr_t)page : (uint8_t*)(uintptr_t)pa;

        /* Copy file bytes -> zero fill, walking the VA window of this page. */
        for (a = page; a < plim; a++) {
            if (a < fend) {
                uint64_t foff = ph->p_offset + (a - vaddr);
                if (foff >= fsize)               /* defensive: filesz clamp   */
                    dst[a - page] = 0;
                else
                    dst[a - page] = fimage[foff];
            } else {
                dst[a - page] = 0;               /* BSS byte                  */
            }
        }
    }
    return 0;
}

int elf_load_file_ex(struct vfs_node* file_node, uint64_t root_pml4,
                     uint64_t* out_entry, uint64_t* out_va_start,
                     uint64_t* out_va_end)
{
    const Elf64_Ehdr* eh;
    const Elf64_Phdr* ph;
    uint8_t*          fimage;
    uint32_t          fsize;
    uint32_t          got;
    uint16_t          n;
    uint64_t          va_start = 0;
    uint64_t          va_end   = 0;
    int               rc = 0;

    if (file_node == 0 || out_entry == 0)
        return -1;
    if (root_pml4 == 0)
        return -15;
    if (file_node->size < ELF64_EHDR_SIZE)
        return -2;                               /* too small for any header   */

    fsize = file_node->size;
    fimage = (uint8_t*)kmalloc(fsize);
    if (fimage == 0)
        return -3;

    got = vfs_read(file_node, 0, fsize, fimage);
    if (got < ELF64_EHDR_SIZE) {
        kfree(fimage);
        return -4;
    }

    /* ---- 1) signature / machine validation ---- */
    if (fimage[0] != ELF_MAGIC0 || fimage[1] != ELF_MAGIC1 ||
        fimage[2] != ELF_MAGIC2 || fimage[3] != ELF_MAGIC3) {
        kprintf("ELF: '%s' bad magic - not an ELF file\r\n", file_node->name);
        kfree(fimage);
        return -5;
    }
    if (fimage[4] != ELFCLASS64) {
        kprintf("ELF: '%s' not ELFCLASS64 (class=%u)\r\n",
                file_node->name, (unsigned)fimage[4]);
        kfree(fimage);
        return -6;
    }
    if (fimage[5] != ELFDATA2LSB) {
        kprintf("ELF: '%s' not little endian (data=%u)\r\n",
                file_node->name, (unsigned)fimage[5]);
        kfree(fimage);
        return -7;
    }

    eh = (const Elf64_Ehdr*)fimage;
    if (eh->e_machine != EM_X86_64) {
        kprintf("ELF: '%s' machine=%u (need EM_X86_64=%u)\r\n",
                file_node->name, (unsigned)eh->e_machine, (unsigned)EM_X86_64);
        kfree(fimage);
        return -8;
    }
    if (eh->e_type != ET_EXEC) {
        kprintf("ELF: '%s' type=%u (need ET_EXEC=%u)\r\n",
                file_node->name, (unsigned)eh->e_type, (unsigned)ET_EXEC);
        kfree(fimage);
        return -9;
    }

    /* ---- 2) program header table bounds ----
     * e_phentsize must be 56 (the size this kernel expects).  We honour the
     * file's stated value for the walk stride, so a different entry size is
     * a guaranteed misparse - reject it loudly. */
    n = eh->e_phnum;
    if (eh->e_phentsize != ELF64_PHDR_SIZE) {
        kprintf("ELF: '%s' phentsize=%u (need %u)\r\n",
                file_node->name, (unsigned)eh->e_phentsize,
                (unsigned)ELF64_PHDR_SIZE);
        kfree(fimage);
        return -10;
    }
    if ((uint64_t)eh->e_phoff + (uint64_t)n * ELF64_PHDR_SIZE > fsize) {
        kprintf("ELF: '%s' program header table out of file bounds\r\n",
                file_node->name);
        kfree(fimage);
        return -11;
    }

    kprintf("ELF: '%s' %u bytes: class=64 data=LSB type=EXEC machine=EM_X86_64\r\n",
            file_node->name, (unsigned)fsize);
    kprintf("ELF: entry=%p  %u PT_LOAD headers @ file+0x%x"
            "  (addr-space pml4=%p)\r\n",
            (void*)(uintptr_t)eh->e_entry, (unsigned)n,
            (unsigned)eh->e_phoff, (void*)(uintptr_t)root_pml4);

    /* ---- 3) walk program headers, load every PT_LOAD ---- */
    {
        /* per-load registry of {va,pa} pages stripped out so far */
        elf_page_t* pg = (elf_page_t*)kmalloc(ELF_MAX_TRACKED_PAGES *
                                              sizeof(elf_page_t));
        uint32_t    pgnr = 0;

        if (pg == 0) {
            kfree(fimage);
            return -13;
        }

        ph = (const Elf64_Phdr*)(fimage + eh->e_phoff);
        while (n-- > 0) {
            if (ph->p_type == PT_LOAD) {
                /* reject any segment whose file/VA range wraps past 4 GiB. */
                if (ph->p_vaddr + ph->p_memsz < ph->p_vaddr) {
                    kprintf("ELF: '%s' PT_LOAD vaddr wrap - reject\r\n",
                            file_node->name);
                    rc = -14;
                    break;
                }
                rc = elf_map_segment(fimage, fsize, ph, root_pml4, pg, &pgnr);
                if (rc < 0) {
                    kprintf("ELF: '%s' PT_LOAD @ 0x%llx map FAIL (%d)\r\n",
                            file_node->name, (unsigned long long)ph->p_vaddr, rc);
                    break;
                }
                {
                    /* widen the load footprint reported back to the caller  */
                    uint64_t s = ph->p_vaddr & ~0xFFFULL;
                    uint64_t e = ph->p_vaddr + ph->p_memsz;
                    if (va_start == 0 || s < va_start)
                        va_start = s;
                    if (e > va_end)
                        va_end = e;
                }
                kprintf("ELF: PT_LOAD vaddr=0x%llx memsz=%llu filesz=%llu flags=%c%c%c -> mapped 0x%llx..0x%llx\r\n",
                        (unsigned long long)ph->p_vaddr,
                        (unsigned long long)ph->p_memsz,
                        (unsigned long long)ph->p_filesz,
                        (ph->p_flags & PF_R) ? 'R' : '-',
                        (ph->p_flags & PF_W) ? 'W' : '-',
                        (ph->p_flags & PF_X) ? 'X' : '-',
                        (unsigned long long)(ph->p_vaddr & ~0xFFFULL),
                        (unsigned long long)(ph->p_vaddr + ph->p_memsz));
            }
            ph = (const Elf64_Phdr*)((uintptr_t)ph + eh->e_phentsize);
        }
        kprintf("ELF: mapped %u unique 4K virtual pages for '%s'\r\n",
                (unsigned)pgnr, file_node->name);
        if (rc != 0) {
            uint32_t i;
            for (i = 0; i < pgnr; i++) {
                vmm_clear_user_range(root_pml4, pg[i].va,
                                     pg[i].va + PAGE_SIZE);
                pmm_free_block((void*)(uintptr_t)pg[i].pa);
            }
        }
        kfree(pg);
    }

    if (rc == 0) {
        *out_entry = eh->e_entry;
        if (out_va_start)
            *out_va_start = va_start;
        if (out_va_end)
            *out_va_end = va_end;
    }

    kfree(fimage);
    return rc;
}

int elf_load_file(struct vfs_node* file_node, uint64_t* out_entry)
{
    return elf_load_file_ex(file_node, VMM_PML4_BASE, out_entry, 0, 0);
}
