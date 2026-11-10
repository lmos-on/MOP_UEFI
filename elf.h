#ifndef MOP_ELF_H
#define MOP_ELF_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - ELF64 executable loader API (Step 4.3)
 *
 *  The user space story goes: VFS/initrd holds a finished, unrelocated ELF64
 *  ET_EXEC image (built off-tree, linked at a fixed virtual base).  The kernel
 *  reads the file bytes, validates the ELF header, walks every PT_LOAD program
 *  header, allocates anonymous physical pages for each virtual page and maps
 *  them ring-3 accessible, then hands the entry point to switch_to_user().
 *
 *  FILE LAYOUT
 *    ELF starts with the 64-byte Elf64_Ehdr; e_phoff/e_phnum point at the
 *    program header table.  Each Elf64_Phdr is 56 bytes.  PT_LOAD (type 1)
 *    describes a chunk of virtual memory that must exist at load time:
 *      p_offset  file offset of the segment's start
 *      p_vaddr   virtual address it must appear at
 *      p_filesz  bytes to take from the file
 *      p_memsz   bytes of virtual footprint (>= p_filesz; the extra, "BSS",
 *                part must be zeroed by the loader)
 * ------------------------------------------------------------------------- */

/* ---- ELF identification bytes (e_ident) ---------------------------------- */
#define ELF_MAGIC0      0x7FULL          /* first four bytes spell "\x7fELF"  */
#define ELF_MAGIC1      'E'
#define ELF_MAGIC2      'L'
#define ELF_MAGIC3      'F'
#define ELFCLASS64      2                /* e_ident[EI_CLASS]: 64-bit file     */
#define ELFDATA2LSB     1                /* e_ident[EI_DATA] : little endian   */

/* ---- Header fields -------------------------------------------------------- */
#define ET_EXEC         2                /* e_type : unrelocated executable    */
#define EM_X86_64       62               /* e_machine : AMD/Intel x86-64       */
#define ELF_VERSION     1                /* e_version / e_ident[EI_VERSION]    */

/* ---- Program header types / flags ----------------------------------------- */
#define PT_LOAD         1                /* p_type : loadable segment          */
#define PF_X            1                /* p_flags : executable               */
#define PF_W            2                /* p_flags : writable                 */
#define PF_R            4                /* p_flags : readable                 */

/* 64-bit ELF file header (SDM/ELF spec; naturally aligned, 64 bytes).        */
typedef struct {
    unsigned char e_ident[16];           /* +0x00  magic + class + data + ver   */
    uint16_t      e_type;                /* +0x10  object file type (ET_EXEC)   */
    uint16_t      e_machine;             /* +0x12  architecture (EM_X86_64)     */
    uint32_t      e_version;             /* +0x14  version (1)                  */
    uint64_t      e_entry;               /* +0x18  virtual entry point          */
    uint64_t      e_phoff;               /* +0x20  program header table offset  */
    uint64_t      e_shoff;               /* +0x28  section header table offset  */
    uint32_t      e_flags;               /* +0x30  processor-specific flags     */
    uint16_t      e_ehsize;              /* +0x34  ELF header size (64)         */
    uint16_t      e_phentsize;           /* +0x36  program header entry size    */
    uint16_t      e_phnum;               /* +0x38  number of program headers    */
    uint16_t      e_shentsize;           /* +0x3A  section header entry size    */
    uint16_t      e_shnum;               /* +0x3C  number of sections           */
    uint16_t      e_shstrndx;            /* +0x3E  section name string table    */
} __attribute__((packed)) Elf64_Ehdr;

/* 64-bit program header (56 bytes).                                          */
typedef struct {
    uint32_t      p_type;                /* +0x00  PT_LOAD for loadable segs    */
    uint32_t      p_flags;               /* +0x04  PF_R / PF_W / PF_X           */
    uint64_t      p_offset;              /* +0x08  offset in the ELF file       */
    uint64_t      p_vaddr;               /* +0x10  virtual load address         */
    uint64_t      p_paddr;               /* +0x18  physical (unused on x64)     */
    uint64_t      p_filesz;              /* +0x20  size in the file             */
    uint64_t      p_memsz;               /* +0x28  size in memory (>= p_filesz) */
    uint64_t      p_align;               /* +0x30  alignment constraint         */
} __attribute__((packed)) Elf64_Phdr;

#define ELF64_PHDR_SIZE   56             /* sizeof(Elf64_Phdr) for the sanity   */
#define ELF64_EHDR_SIZE   64             /* sizeof(Elf64_Ehdr) for the sanity   */

struct vfs_node;                         /* forward decl: elf.h does not need   *
                                          * vfs.h, only a pointer tag for the   *
                                          * loader's file argument              */

/* Parse `file_node` (a VFS file: ELF bytes readable via vfs_read) and map every
 * PT_LOAD segment into ring-3 virtual address space, returning the entry point.
 *
 *   root_pml4 : the address space to load into.  Passing VMM_PML4_BASE maps
 *               into the kernel's own (Step 4.3 launch); passing a clone's
 *               PML4 maps into a private process (Step 5.2 spawn/fork-exec).
 *   out_entry : receives the ELF entry point on success.
 *   out_va_start / out_va_end : (optional) receive the page-aligned virtual
 *               range the load touched (SYS_EXEC uses them to detach the
 *               previous image, app_va_start/app_va_end in the PCB).
 *
 * Page writes are routed through the RIGHT alias for the target address
 * space: if root_pml4 is the space currently in CR3 the loader writes through
 * the fresh mapped virtual page, otherwise through the low-memory identity
 * mapping (which every alive address space shares).  Returns 0 on success,
 * negative on any validation/load failure.  Maps use PAGE_USER|PAGE_WRITABLE;
 * BSS (p_memsz > p_filesz) is zero-filled by the loader. */
int elf_load_file_ex(struct vfs_node* file_node, uint64_t root_pml4,
                     uint64_t* out_entry, uint64_t* out_va_start,
                     uint64_t* out_va_end);

/* Wrapper for the original boot-AP launch path: load into the kernel PML4. */
int elf_load_file(struct vfs_node* file_node, uint64_t* out_entry);

#endif /* MOP_ELF_H */