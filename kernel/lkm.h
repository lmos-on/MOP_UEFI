#ifndef MOP_LKM_H
#define MOP_LKM_H

#include <stdint.h>
#include <stddef.h>
#include "spinlock.h"   /* spinlock_t: g_lkm_lock guards the export table
                         * and the module list (see the extern below). */

/* ============================================================================
 *  MOP OS - Loadable Kernel Modules (LKM) infrastructure
 *  ============================================================================
 *
 *  This subsystem lets the kernel load an external driver (a .elf module)
 *  at runtime, map it into kernel memory, resolve its symbol references
 *  against a kernel export table, run its init entry, and later unload it.
 *
 *  Design goals (Bare-metal, no libc):
 *    - Pure C, freestanding, no dynamic libc.
 *    - Module files are ELF64 ET_REL objects (section-based relocation).
 *    - Kernel exports a fixed symbol table (printk, pci_*, kmalloc, ...).
 *    - Every module is cryptographically verified (SHA-256 signature) before
 *      it is allowed to execute in Ring 0.
 * ========================================================================== */

#define LKM_MAGIC           0x4C4B4D4Fu   /* "LKMO" */
#define LKM_MAX_MODULES     32u
#define LKM_MAX_SYMBOLS     256u
#define LKM_NAME_LEN        32u
#define LKM_MAX_REQUIRED    64u

/* Module life-cycle states. */
#define LKM_STATE_UNLOADED  0u
#define LKM_STATE_LOADING   1u
#define LKM_STATE_LOADED    2u
#define LKM_STATE_ACTIVE    3u
#define LKM_STATE_ERROR     4u

/* Symbol kinds. */
#define LKM_SYM_FUNC        0u
#define LKM_SYM_DATA        1u

/* Load errors (negative return codes from lkm_load_module). */
#define LKM_ERR_OK          0
#define LKM_ERR_NO_MEMORY  -1
#define LKM_ERR_BAD_ELF    -2
#define LKM_ERR_BAD_SIG    -3
#define LKM_ERR_UNRESOLVED -4
#define LKM_ERR_TABLE_FULL -5
#define LKM_ERR_ALREADY    -6
#define LKM_ERR_NOT_FOUND  -7
#define LKM_ERR_ERROR      -8

/* --------------------------------------------------------------------------
 *  Kernel-exported symbol: one entry in the kernel's export table.
 *  A module's undefined symbols are matched by name against this table.
 * ----------------------------------------------------------------------- */
typedef struct {
    char   name[LKM_NAME_LEN]; /* NUL-terminated symbol name */
    uint64_t addr;             /* kernel virtual address of the symbol */
    uint8_t  type;             /* LKM_SYM_FUNC or LKM_SYM_DATA */
    uint8_t  pad[7];
} lkm_ksym_t;

/* --------------------------------------------------------------------------
 *  Loaded module descriptor.  Kept in a doubly-linked list owned by lkm.c.
 * ----------------------------------------------------------------------- */
typedef struct lkm_module {
    char           name[LKM_NAME_LEN];
    uint16_t       vendor_id;
    uint16_t       device_id;
    uint8_t        state;
    uint8_t        pad0[7];

    /* Where the module lives in kernel memory. */
    uint64_t       load_addr;     /* base VA where ELF sections were mapped */
    uint64_t       module_size;   /* total bytes mapped (incl. BSS) */
    uint64_t       entry_point;   /* module_init() VA (0 = none) */
    uint64_t       module_exit_addr; /* module_exit() VA captured at load (0 = none) */

    /* Symbols this module exports for other modules / kernel. */
    lkm_ksym_t     *exports;
    uint32_t       n_exports;

    /* Resolved addresses of kernel symbols this module needs. */
    uint64_t       required_addrs[LKM_MAX_REQUIRED];
    char           required_names[LKM_MAX_REQUIRED][LKM_NAME_LEN];
    uint32_t       n_required;

    /* Per-section virtual addresses (indexed by section header index),
     * filled at load time so cross-section relocations can resolve. */
    uint64_t*      sec_va;
    uint16_t       n_secs;

    struct lkm_module *next;
    struct lkm_module *prev;
} lkm_module_t;

/* --------------------------------------------------------------------------
 *  Module registration info passed by the user-space driver manager via
 *  SYS_LOAD_MODULE.  The buffer passed to the syscall contains:
 *    [ raw ELF bytes ][ optional trailing signature block ]
 * ----------------------------------------------------------------------- */
typedef struct {
    uint64_t  elf_size;           /* size of the ELF image in bytes */
    uint64_t  sig_size;           /* size of the signature block (0 = none) */
    uint8_t   reserved[16];
} lkm_load_hdr_t;

/* --------------------------------------------------------------------------
 *  Public API (implemented in lkm.c / lkm_elf.c / lkm_signature.c)
 * ----------------------------------------------------------------------- */

/* Initialise the LKM subsystem (call once from kernel_main after heap + VMM). */
void lkm_init(void);

/* Load a module from a memory buffer.  `buf` must remain valid until the
 * call returns (the loader copies what it needs).  Returns 0 or negative
 * LKM_ERR_* code.  On success *out_mod is set to the module descriptor. */
int  lkm_load_module(const void* buf, uint64_t buf_len,
                     lkm_module_t** out_mod);

/* Unload a module by name.  Runs module_exit() if present, frees memory. */
int  lkm_unload_module(const char* name);

/* Look up a symbol exported by any loaded module (or the kernel). */
uint64_t lkm_lookup_symbol(const char* name);

/* Call a loaded module's init entry (if any).  Returns the init code. */
int  lkm_call_init(lkm_module_t* mod);

/* Dump the module list to the console (debug). */
void lkm_list_modules(void);

/* ELF backend (implemented in lkm_elf.c). */
int  lkm_load_elf_module(const void* buf, uint64_t size,
                         lkm_module_t** out_mod);
void lkm_unload_elf_module(lkm_module_t* mod);

/* Register a kernel symbol so modules can resolve it.  Called by each
 * subsystem at boot (printk, pci, heap, ...). */
void lkm_export_symbol(const char* name, uint64_t addr, uint8_t type);

/* Remove every export owned by `mod` (addresses inside the module's
 * image) from the kernel export table.  Called on unload so a later
 * module can never bind to a stale, freed address. */
void lkm_remove_all_symbols_of(const lkm_module_t* mod);

/* Link a freshly-loaded module into the global list (lkm.c). */
void lkm_module_insert(lkm_module_t* mod);

/* --------------------------------------------------------------------------
 *  The kernel's built-in export table (populated at boot).
 * ----------------------------------------------------------------------- */
extern lkm_ksym_t g_lkm_ksym_table[];
extern uint32_t   g_lkm_ksym_count;

/* LKM subsystem lock (defined in lkm.c, initialised by lkm_init() before
 * the first export).  Guards g_lkm_ksym_table AND the module list; every
 * critical section is short, non-sleeping, and never nested. */
extern spinlock_t g_lkm_lock;

#endif /* MOP_LKM_H */