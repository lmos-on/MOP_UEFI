#include "lkm.h"
#include "heap.h"
#include "kprintf.h"

/* Low identity-mapped image allocation (see lkm_load_elf_module).
 * PMM pages are within +-2 GiB of kernel code (kprintf @ 0x106d50) and are
 * identity-mapped P|RW|PS over 0..1 GiB (uefi_boot.zig: pd[i]|=0x83), which
 * hello.ko's R_X86_64_32S (sign-extended imm32) and R_X86_64_PLT32 (rel32)
 * relocations require.  The kernel heap at 0xffff8000... satisfies neither. */
extern void* pmm_alloc_block(void);
extern void  pmm_free_block(void* ptr);

#define LKM_IMG_HELD_MAX 64u   /* physical pages held while hunting a
                                * contiguous run (64 * 4 KiB = 256 KiB cap) */

static void lkm_free_image(uint64_t addr, uint64_t size)
{
    uint64_t npages = (size + 4095ULL) / 4096ULL;
    uint64_t i;
    for (i = 0; i < npages; i++)
        pmm_free_block((void*)(addr + i * 4096ULL));
}

/* ============================================================================
 *  MOP OS - ELF64 module loader + relocation for LKM
 *  ============================================================================
 *
 *  Module files are ELF64 ET_REL relocatable objects.  The loader:
 *    1. Allocates a contiguous kernel buffer.
 *    2. Lays out every section (aligned, .text/.data copied, .bss zeroed).
 *    3. Records each section's VA in mod->sec_va[].
 *    4. Applies .rela.text / .rela.data relocations (R_X86_64_64).
 *    5. Resolves undefined symbols against the kernel export table.
 *    6. Registers this module's defined symbols in the export table.
 * ========================================================================== */

/* ---- ELF64 types (local copy, freestanding) ----------------------------- */
/* Forward declarations: lkm_strncpy() is first used above its definition. */
static int  lkm_strcmp(const char* a, const char* b);
static void lkm_strncpy(char* dst, const char* src, uint64_t n);

#define ELF_MAGIC0   0x7Fu
#define ELF_MAGIC1   'E'
#define ELF_MAGIC2   'L'
#define ELF_MAGIC3   'F'
#define ELFCLASS64   2
#define ELFDATA2LSB  1
#define ET_REL       1          /* relocatable object file (gABI ELF64: ET_REL=1,
                                 * ET_EXEC=2, ET_DYN=3; was wrongly 3=ET_DYN) */
#define EM_X86_64    62

#define SHT_NULL          0
#define SHT_PROGBITS      1
#define SHT_SYMTAB        2
#define SHT_STRTAB        3
#define SHT_RELA          4
#define SHT_NOBITS        8     /* .bss: occupies memory, no file bytes */

#define SHF_WRITE         0x1u
#define SHF_ALLOC         0x2u
#define SHF_EXECINSTR     0x4u

#define R_X86_64_64       1u    /* absolute 64-bit relocation */
#ifndef R_X86_64_NONE
#define R_X86_64_NONE         0
#endif
#ifndef R_X86_64_64
#define R_X86_64_64           1
#endif
#ifndef R_X86_64_PC32
#define R_X86_64_PC32         2
#endif
#ifndef R_X86_64_PLT32
#define R_X86_64_PLT32        4
#endif
#ifndef R_X86_64_GOTPCREL
#define R_X86_64_GOTPCREL     9
#endif
#ifndef R_X86_64_32
#define R_X86_64_32           10
#endif
#ifndef R_X86_64_32S
#define R_X86_64_32S          11
#endif
#ifndef R_X86_64_GOTPCRELX
#define R_X86_64_GOTPCRELX    41
#endif
#ifndef R_X86_64_REX_GOTPCRELX
#define R_X86_64_REX_GOTPCRELX 42
#endif
#define SHN_UNDEF         0u

typedef struct {
    unsigned char e_ident[16];
    uint16_t      e_type;
    uint16_t      e_machine;
    uint32_t      e_version;
    uint64_t      e_entry;
    uint64_t      e_phoff;
    uint64_t      e_shoff;
    uint32_t      e_flags;
    uint16_t      e_ehsize;
    uint16_t      e_phentsize;
    uint16_t      e_phnum;
    uint16_t      e_shentsize;
    uint16_t      e_shnum;
    uint16_t      e_shstrndx;
} __attribute__((packed)) Elf64_Ehdr;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;       /* gABI: Elf64_Word (4 B); was u64 -> struct 72 B */
    uint32_t sh_info;       /* gABI: Elf64_Word (4 B); correct total = 64 B   */
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} __attribute__((packed)) Elf64_Shdr;

typedef struct {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} __attribute__((packed)) Elf64_Sym;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} __attribute__((packed)) Elf64_Rela;

#define ELF64_R_SYM(i)  ((i) >> 32)
#define ELF64_R_TYPE(i) ((uint32_t)(i) & 0xFFFFFFFFu)

/* --------------------------------------------------------------------------
 *  Small freestanding helpers (no libc).
 * ----------------------------------------------------------------------- */
static int elf_str_eq(const char* a, const char* b)
{
    while (*a && *a == *b) { a++; b++; }
    /* Boolean equality: 1 = equal, 0 = different.
     * Was strcmp-style difference (0 = equal), which inverted every caller:
     * `if (elf_str_eq(sname, ".text"))` fired for all sections that were
     * NOT ".text", so sec_text ended up as the LAST section (i=17) and
     * sec_sym/sec_str/rela_text were never set. */
    return (unsigned char)*a == (unsigned char)*b;
}

static void elf_memcpy(void* dst, const void* src, uint64_t n)
{
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    uint64_t i;
    for (i = 0; i < n; i++) d[i] = s[i];
}

static void elf_memset(void* dst, uint8_t val, uint64_t n)
{
    uint8_t* d = (uint8_t*)dst;
    uint64_t i;
    for (i = 0; i < n; i++) d[i] = val;
}

/* --------------------------------------------------------------------------
 *  lkm_relocate_section : apply all relocations in one .rela.* section.
 *
 *  For each entry (type R_X86_64_64):
 *    patch_va   = mod->load_addr + target_section_addr + r_offset
 *    sym_val    = value of referenced symbol (module-internal or kernel)
 *    *(u64*)patch_va = sym_val + r_addend
 * ----------------------------------------------------------------------- */
static int lkm_relocate_section(lkm_module_t* mod,
                                const Elf64_Shdr* target_sec, /* section being patched */
                                const Elf64_Shdr* rela_sec,   /* .rela.text / .rela.data */
                                const Elf64_Shdr* sym_sec,    /* .symtab */
                                const Elf64_Shdr* str_sec,    /* .strtab */
                                const uint8_t*  file_base)    /* start of ELF file */
{
    const Elf64_Rela* relas;
    const Elf64_Sym*  syms;
    const char*       strtab;
    uint64_t          nrela;
    uint64_t          i;

    if (!rela_sec || rela_sec->sh_size == 0 || rela_sec->sh_entsize == 0)
        return 0;

    nrela  = rela_sec->sh_size / rela_sec->sh_entsize;
    relas  = (const Elf64_Rela*)(file_base + rela_sec->sh_offset);
    syms   = (const Elf64_Sym*)(file_base + sym_sec->sh_offset);
    strtab = (const char*)(file_base + str_sec->sh_offset);

    kprintf("LKM: relocating %llu entries into section vaddr=0x%llx\r\n",
            (unsigned long long)nrela,
            (unsigned long long)(mod->load_addr + target_sec->sh_addr));

    for (i = 0; i < nrela; i++) {
        uint64_t sym_idx = ELF64_R_SYM(relas[i].r_info);
        uint32_t rtype   = ELF64_R_TYPE(relas[i].r_info);
        uint64_t patch_va;
        uint64_t sym_val = 0;
        uint32_t write_sz;
        int      resolved = 0;

        /* Bytes this relocation type writes - drives the bounds check. */
        switch (rtype) {
        case R_X86_64_NONE:   write_sz = 0; break;
        case R_X86_64_64:     write_sz = 8; break;
        case R_X86_64_PC32:
        case R_X86_64_PLT32:
        case R_X86_64_32:
        case R_X86_64_32S:    write_sz = 4; break;
        default:              write_sz = 0; break; /* GOTPCREL/unknown:
                                 * rejected explicitly by the apply switch */
        }

        /* Address to patch inside the relocated target section. */
        patch_va = mod->load_addr + target_sec->sh_addr + relas[i].r_offset;

        /* Bounds check: the patched bytes must lie entirely inside the
         * target section, or a corrupt r_offset would write past its end.
         * (|| short-circuits, so sh_size - r_offset never underflows.) */
        if (relas[i].r_offset > target_sec->sh_size ||
            write_sz > target_sec->sh_size - relas[i].r_offset) {
            kprintf("LKM: ERROR - reloc %llu r_offset=0x%llx write_sz=%u "
                    "exceeds section size 0x%llx\r\n",
                    (unsigned long long)i,
                    (unsigned long long)relas[i].r_offset,
                    (unsigned)write_sz,
                    (unsigned long long)target_sec->sh_size);
            return LKM_ERR_BAD_ELF;
        }

        /* ---- Resolve the referenced symbol ---- */
        if (sym_idx > 0 &&
            sym_idx < sym_sec->sh_size / sizeof(Elf64_Sym)) {
            const Elf64_Sym* sym = &syms[sym_idx];
            const char*      sname = strtab + sym->st_name;
            uint16_t         shndx = sym->st_shndx;

            /* Symbol defined in another section of THIS module. */
            if (shndx != SHN_UNDEF && shndx < mod->n_secs &&
                mod->sec_va[shndx] != 0) {
                sym_val = mod->sec_va[shndx] + sym->st_value;
                resolved = 1;
            }

            /* Undefined in this module -> look up in the kernel export table
             * (or symbols exported by previously loaded modules). */
            if (!resolved) {
                sym_val = lkm_lookup_symbol(sname);
                if (sym_val != 0) {
                    resolved = 1;
                } else {
                    kprintf("LKM: unresolved symbol '%s' (reloc %llu)\r\n",
                            sname, (unsigned long long)i);
                }
            }

            /* Bookkeeping: remember which kernel symbol this module needs. */
            if (resolved && mod->n_required < LKM_MAX_REQUIRED) {
                const Elf64_Sym* sym = &syms[sym_idx];
                const char* sname = strtab + sym->st_name;
                lkm_strncpy(mod->required_names[mod->n_required], sname,
                            LKM_NAME_LEN - 1u);
                mod->required_addrs[mod->n_required] = sym_val;
                mod->n_required++;
            }
        }

        if (!resolved) {
            kprintf("LKM: ERROR - cannot resolve reloc %llu (type %u)\r\n",
                    (unsigned long long)i, rtype);
            return LKM_ERR_UNRESOLVED;
        }

        /* ---- Apply relocation ---- */
        switch (rtype) {
        case R_X86_64_NONE:
            break;
        case R_X86_64_64: {                    /* 1: S + A, 8 bytes */
            *(uint64_t*)(uintptr_t)patch_va = sym_val + (uint64_t)relas[i].r_addend;
            break;
        }
        case R_X86_64_PC32:                    /* 2: S + A - P, 4 bytes */
        case R_X86_64_PLT32: {                 /* 4: S + A - P, 4 bytes (P = patch_va) */
            int64_t val = (int64_t)sym_val + relas[i].r_addend - (int64_t)patch_va;
            *(uint32_t*)(uintptr_t)patch_va = (uint32_t)(val & 0xFFFFFFFF);
            break;
        }
        case R_X86_64_32: {                    /* 10: S + A, 4 bytes unsigned */
            uint64_t val = sym_val + (uint64_t)relas[i].r_addend;
            if (val > 0xFFFFFFFFULL) {
                kprintf("LKM: R_X86_64_32 value 0x%llx overflows 32-bit\r\n",
                        (unsigned long long)val);
                return LKM_ERR_UNRESOLVED;
            }
            *(uint32_t*)(uintptr_t)patch_va = (uint32_t)val;
            break;
        }
        case R_X86_64_32S: {                   /* 11: S + A, 4 bytes signed */
            int64_t val = (int64_t)sym_val + relas[i].r_addend;
            if (val > 2147483647LL || val < -2147483648LL) {
                kprintf("LKM: R_X86_64_32S value 0x%llx out of signed range\r\n",
                        (unsigned long long)val);
                return LKM_ERR_UNRESOLVED;
            }
            *(int32_t*)(uintptr_t)patch_va = (int32_t)val;
            break;
        }
        case R_X86_64_GOTPCREL:                /* 9 */
        case R_X86_64_GOTPCRELX:               /* 41 */
        case R_X86_64_REX_GOTPCRELX: {         /* 42 */
            /* GOT-based relocations require a real GOT; we do not implement it.
             * Refuse explicitly so the module is rejected rather than mislinked. */
            kprintf("LKM: GOTPCREL relocation not supported (needs GOT)\r\n");
            return LKM_ERR_UNRESOLVED;
        }
        default:
            kprintf("LKM: unsupported relocation type %u at r_offset=0x%llx\r\n",
                    rtype, (unsigned long long)relas[i].r_offset);
            return LKM_ERR_UNRESOLVED;
        }
    }
    return 0;
}

/* --------------------------------------------------------------------------
 *  lkm_strncpy / lkm_strcmp : tiny local copies (avoid header dependency).
 * ----------------------------------------------------------------------- */
static int lkm_strcmp(const char* a, const char* b)
{
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static void lkm_strncpy(char* dst, const char* src, uint64_t n)
{
    uint64_t i = 0;
    while (i < n && src[i]) { dst[i] = src[i]; i++; }
    while (i < n) { dst[i] = 0; i++; }
}

/* Extract a module name for display and trusted-hash lookup.
 * Priority: (1) .modinfo "name=..." string if present,
 *           (2) first 8 hex chars of CRC32 of the raw ELF,
 *           (3) fallback "module".
 * out must be LKM_NAME_LEN bytes; always NUL-terminated. */
static void lkm_elf_extract_name(const uint8_t* file, uint64_t size,
                                 const Elf64_Shdr* shdrs,
                                 uint16_t shnum,
                                 const char* shstrtab,
                                 char* out)
{
    uint16_t i;
    /* Default: fallback name. */
    out[0] = 'm'; out[1] = 'o'; out[2] = 'd'; out[3] = 'u';
    out[4] = 'l'; out[5] = 'e'; out[6] = '\0';

    /* Try .modinfo section. */
    for (i = 0; i < shnum; i++) {
        const Elf64_Shdr* s = &shdrs[i];
        const char* nm;
        if (s->sh_name >= size) continue;
        nm = shstrtab + s->sh_name;
        if (lkm_strcmp(nm, ".modinfo") != 0) continue;
        if (s->sh_offset + s->sh_size > size) break;

        /* Scan "key=value\0" pairs for key="name". */
        const char* p = (const char*)file + s->sh_offset;
        uint64_t end = s->sh_offset + s->sh_size;
        uint64_t cur = s->sh_offset;
        while (cur < end) {
            uint64_t klen = 0;
            while (cur + klen < end && p[klen] != '\0') klen++;
            if (klen >= 5 && klen < LKM_NAME_LEN &&
                p[0]=='n' && p[1]=='a' && p[2]=='m' &&
                p[3]=='e' && p[4]=='=') {
                uint64_t vlen = klen - 5;
                uint64_t j;
                for (j = 0; j < vlen && j < LKM_NAME_LEN - 1; j++)
                    out[j] = p[5 + j];
                out[j] = '\0';
                return;
            }
            cur += klen + 1;
            p   += klen + 1;
        }
        break;
    }

    /* Optional: append 8-char CRC if no .modinfo name= found. */
    {
        uint32_t crc = 0xFFFFFFFFu;
        uint64_t b;
        for (b = 0; b < size; b++) {
            unsigned k;
            crc ^= file[b];
            for (k = 0; k < 8; k++)
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
        crc ^= 0xFFFFFFFFu;
        /* Keep first 8 chars "module" then append "-xxxxxxxx". */
        {
            char suffix[10];
            int k;
            suffix[0] = '-';
            for (k = 0; k < 8; k++)
                suffix[1 + k] = "0123456789abcdef"[(crc >> (28 - 4*k)) & 0xF];
            suffix[9] = '\0';
            /* Copy suffix after "module" */
            {
                int base = 6;  /* len("module") */
                int kk = 0;
                while (suffix[kk] && base < (int)LKM_NAME_LEN - 1)
                    out[base++] = suffix[kk++];
                out[base] = '\0';
            }
        }
    }
}

/* --------------------------------------------------------------------------
 *  lkm_load_elf_module : load + relocate + link one ET_REL module.
 * ----------------------------------------------------------------------- */
int lkm_load_elf_module(const void* buf, uint64_t size,
                        lkm_module_t** out_mod)
{
    const Elf64_Ehdr* eh;
    const Elf64_Shdr* shdrs;
    const uint8_t*    file = (const uint8_t*)buf;
    lkm_module_t*     mod;
    uint64_t          load_addr;
    uint64_t          total_size;
    uint16_t          i;
    int               rc;

    /* ---- Validate ELF header ---- */
    if (size < sizeof(Elf64_Ehdr))
        return LKM_ERR_BAD_ELF;

    eh = (const Elf64_Ehdr*)file;
    if (eh->e_ident[0] != ELF_MAGIC0 || eh->e_ident[1] != ELF_MAGIC1 ||
        eh->e_ident[2] != ELF_MAGIC2 || eh->e_ident[3] != ELF_MAGIC3)
        return LKM_ERR_BAD_ELF;
    if (eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB)
        return LKM_ERR_BAD_ELF;
    if (eh->e_type != ET_REL) {
        kprintf("LKM: module type=%u, need ET_REL=%u\r\n",
                (unsigned)eh->e_type, (unsigned)ET_REL);
        return LKM_ERR_BAD_ELF;
    }
    if (eh->e_machine != EM_X86_64)
        return LKM_ERR_BAD_ELF;
    if (eh->e_shoff == 0 || eh->e_shnum == 0 || eh->e_shentsize == 0)
        return LKM_ERR_BAD_ELF;

    shdrs = (const Elf64_Shdr*)(file + eh->e_shoff);

    /* ---- Allocate module descriptor ---- */
    mod = (lkm_module_t*)kmalloc(sizeof(lkm_module_t));
    if (!mod) return LKM_ERR_NO_MEMORY;
    elf_memset(mod, 0, sizeof(*mod));
    mod->state = LKM_STATE_LOADING;
    mod->n_secs = eh->e_shnum;

    /* ---- Compute total image size (aligned sections) ---- */
    total_size = 0;
    for (i = 0; i < eh->e_shnum; i++) {
        uint64_t align = shdrs[i].sh_addralign;
        if (align < 4096u) align = 4096u;
        total_size = (total_size + align - 1u) & ~(align - 1u);
        total_size += shdrs[i].sh_size;  /* .bss (NOBITS) still reserves */
    }

    /* Allocate the image as ONE contiguous run of physical pages in the low
     * identity-mapped region.  The kernel heap (0xffff8000...) is unusable
     * here: hello.ko's R_X86_64_32S string references need sign-extended
     * 32-bit addresses (a heap VA cannot be encoded) and its R_X86_64_PLT32
     * `call kprintf` needs rel32 (+-2 GiB) reach to kernel code at 0x106d50.
     * PMM pages are < 2 GiB and identity-mapped P|RW|PS, so both work.
     * Section VAs are laid out linearly from load_addr, so the run must be
     * contiguous; held[] keeps already-issued pages allocated while the run
     * restarts after a hole (freeing them would make the first-fit
     * allocator hand them straight back). */
    {
        uint64_t held[LKM_IMG_HELD_MAX];
        uint64_t npages = (total_size + 4095ULL) / 4096ULL;
        uint64_t streak_base = 0;
        uint64_t streak = 0;
        uint64_t k;
        int      nheld = 0;
        int      failed = 0;

        load_addr = 0;
        while (streak < npages && nheld < (int)LKM_IMG_HELD_MAX) {
            uint64_t pg = (uint64_t)pmm_alloc_block();
            if (!pg) { failed = 1; break; }
            held[nheld++] = pg;
            if (streak && pg == streak_base + streak * 4096ULL) {
                streak++;
            } else {
                streak_base = pg;
                streak = 1;
            }
        }
        if (streak < npages) failed = 1;
        if (!failed) load_addr = streak_base;

        /* Release every held page that is not part of the winning run. */
        for (k = 0; k < (uint64_t)nheld; k++) {
            uint64_t pg = held[k];
            if (load_addr && pg >= load_addr &&
                pg < load_addr + npages * 4096ULL)
                continue;
            pmm_free_block((void*)pg);
        }
        if (failed) {
            kprintf("LKM: no contiguous %llu-page image run (held %d)\r\n",
                    (unsigned long long)npages, nheld);
            kfree(mod);
            return LKM_ERR_NO_MEMORY;
        }
    }
    elf_memset((void*)load_addr, 0, total_size);
    mod->load_addr = load_addr;
    mod->module_size = total_size;

    kprintf("LKM: allocated 0x%llx bytes at 0x%llx\r\n",
            (unsigned long long)total_size, (unsigned long long)load_addr);

    /* ---- Section VA table (persistent in mod->sec_va) ---- */
    mod->sec_va = (uint64_t*)kmalloc(eh->e_shnum * sizeof(uint64_t));
    if (!mod->sec_va) {
        lkm_free_image(load_addr, total_size);
        kfree(mod);
        return LKM_ERR_NO_MEMORY;
    }
    elf_memset(mod->sec_va, 0, eh->e_shnum * sizeof(uint64_t));

    /* ---- Single pass: layout + copy + record VA per section ---- */
    {
        uint64_t cur_off = 0;
        const Elf64_Shdr* strsec_hdr = &shdrs[eh->e_shstrndx];
        const char* shstrtab = (const char*)(file + strsec_hdr->sh_offset);

        /* Real module name BEFORE the export loop below: .modinfo
         * "name=...", else "module-<crc32>".  (Replaces the hardcoded
         * mod->name = "module" that used to sit at the finish step.) */
        lkm_elf_extract_name(file, size, shdrs, eh->e_shnum, shstrtab,
                             mod->name);

        /* Section pointers (found by name below). */
        const Elf64_Shdr* sec_text  = 0;
        const Elf64_Shdr* sec_data  = 0;
        const Elf64_Shdr* sec_bss   = 0;
        const Elf64_Shdr* sec_sym   = 0;
        const Elf64_Shdr* sec_str   = 0;
        const Elf64_Shdr* rela_text = 0;
        const Elf64_Shdr* rela_data = 0;

        for (i = 0; i < eh->e_shnum; i++) {
            const Elf64_Shdr* sec = &shdrs[i];
            uint64_t align = sec->sh_addralign;
            if (align < 4096u) align = 4096u;
            cur_off = (cur_off + align - 1u) & ~(align - 1u);
            mod->sec_va[i] = load_addr + cur_off;

            if (sec->sh_type != SHT_NOBITS && sec->sh_size > 0) {
                elf_memcpy((void*)(uintptr_t)mod->sec_va[i],
                           file + sec->sh_offset, sec->sh_size);
            } else if (sec->sh_type == SHT_NOBITS) {
                elf_memset((void*)(uintptr_t)mod->sec_va[i], 0,
                           sec->sh_size);
            }
            cur_off += sec->sh_size;

            /* Identify sections by name. */
            const char* sname = shstrtab + sec->sh_name;
            if (elf_str_eq(sname, ".text"))    sec_text  = sec;
            else if (elf_str_eq(sname, ".data")) sec_data = sec;
            else if (elf_str_eq(sname, ".bss"))   sec_bss  = sec;
            else if (elf_str_eq(sname, ".symtab")) sec_sym = sec;
            else if (elf_str_eq(sname, ".strtab")) sec_str = sec;
            else if (elf_str_eq(sname, ".rela.text")) rela_text = sec;
            else if (elf_str_eq(sname, ".rela.data")) rela_data = sec;
        }

        /* ---- Find entry point: symbol "module_init" ---- */
        if (sec_sym && sec_str) {
            const Elf64_Sym* syms = (const Elf64_Sym*)(file + sec_sym->sh_offset);
            const char*      strtab = (const char*)(file + sec_str->sh_offset);
            uint64_t nsym = sec_sym->sh_size / sizeof(Elf64_Sym);
            for (i = 0; i < nsym; i++) {
                const char* sname = strtab + syms[i].st_name;
                if (lkm_strcmp(sname, "module_init") == 0) {
                    uint16_t shndx = syms[i].st_shndx;
                    if (shndx != SHN_UNDEF && shndx < eh->e_shnum &&
                        mod->sec_va[shndx] != 0) {
                        mod->entry_point = mod->sec_va[shndx] + syms[i].st_value;
                        kprintf("LKM: module_init @ 0x%llx\r\n",
                                (unsigned long long)mod->entry_point);
                    }
                    break;
                }
            }
        }

        /* ---- Relocate .text ---- */
        if (sec_text && rela_text && sec_sym && sec_str) {
            rc = lkm_relocate_section(mod, sec_text, rela_text,
                                      sec_sym, sec_str, file);
            if (rc != 0) goto fail;
        }
        /* ---- Relocate .data ---- */
        if (sec_data && rela_data && sec_sym && sec_str) {
            rc = lkm_relocate_section(mod, sec_data, rela_data,
                                      sec_sym, sec_str, file);
            if (rc != 0) goto fail;
        }

        /* ---- Export this module's defined symbols ---- */
        if (sec_sym && sec_str) {
            const Elf64_Sym* syms = (const Elf64_Sym*)(file + sec_sym->sh_offset);
            const char*      strtab = (const char*)(file + sec_str->sh_offset);
            uint64_t nsym = sec_sym->sh_size / sizeof(Elf64_Sym);
            uint32_t exported = 0;

            for (i = 0; i < nsym; i++) {
                uint16_t shndx = syms[i].st_shndx;
                if (shndx == SHN_UNDEF || shndx == 0) continue;
                if (syms[i].st_value == 0 && syms[i].st_size == 0) continue;

                /* Only export STB_GLOBAL symbols. Static/local (STB_LOCAL=0)
                 * symbols like .modinfo arrays belong to the module only. */
                if (((syms[i].st_info >> 4) & 0xF) != 1) continue;   /* STB_GLOBAL=1 */

                uint64_t s_va = 0;
                if (shndx < eh->e_shnum && mod->sec_va[shndx] != 0)
                    s_va = mod->sec_va[shndx] + syms[i].st_value;
                else
                    continue;

                const char* sname = strtab + syms[i].st_name;
                uint8_t type = ((syms[i].st_info & 0xF) == 2) ? LKM_SYM_FUNC : LKM_SYM_DATA;

                /* (A.2) Capture module_exit's VA at load time so unload can
                 * call it directly, and export it as "<name>_exit" instead of
                 * the shared "module_exit" slot: a second module exporting
                 * "module_exit" used to hit "already exported", and unload
                 * would then call the FIRST module's exit routine. */
                if (((syms[i].st_info & 0xF) == 2) &&
                    lkm_strcmp(sname, "module_exit") == 0) {
                    char xname[LKM_NAME_LEN];
                    uint64_t n = 0;
                    mod->module_exit_addr = s_va;
                    while (mod->name[n] && n < LKM_NAME_LEN - 6u) {
                        xname[n] = mod->name[n];
                        n++;
                    }
                    xname[n++] = '_';
                    xname[n++] = 'e';
                    xname[n++] = 'x';
                    xname[n++] = 'i';
                    xname[n++] = 't';
                    xname[n] = '\0';
                    lkm_export_symbol(xname, s_va, type);
                    exported++;
                    continue;
                }

                /* Export the entry point under the module's real name
                 * (.modinfo name=..., else "module-<crc>") instead of the
                 * raw "module_init": several modules would otherwise all
                 * collide on one export-table slot, and the log shows the
                 * module's actual name. */
                if (mod->entry_point != 0 && s_va == mod->entry_point)
                    lkm_export_symbol(mod->name, s_va, type);
                else
                    lkm_export_symbol(sname, s_va, type);
                exported++;
            }
            kprintf("LKM: exported %u symbols from module\r\n", exported);
        }
    }

    /* ---- Finish descriptor ---- */
    mod->state = LKM_STATE_LOADED;

    /* Insert into global module list (defined in lkm.c). */
    lkm_module_insert(mod);

    *out_mod = mod;
    kprintf("LKM: module loaded OK (state=LOADED, entry=%p)\r\n",
            (void*)(uintptr_t)mod->entry_point);
    return LKM_ERR_OK;

fail:
    kfree(mod->sec_va);
    lkm_free_image(load_addr, total_size);
    kfree(mod);
    return rc;
}

/* --------------------------------------------------------------------------
 *  lkm_unload_elf_module : free all memory for a module.
 * ----------------------------------------------------------------------- */
void lkm_unload_elf_module(lkm_module_t* mod)
{
    if (!mod) return;
    if (mod->sec_va)     kfree(mod->sec_va);
    if (mod->load_addr)  lkm_free_image(mod->load_addr, mod->module_size);
    kfree(mod);
}