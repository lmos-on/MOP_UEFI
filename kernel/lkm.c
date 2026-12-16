#include "lkm.h"
#include "heap.h"
#include "kprintf.h"
#include "lkm_signature.h"

/* Serialises the module list (lkm.c) and, through the lkm.h extern, the
 * kernel export table (lkm_symbols.c).  Deliberately non-static: the
 * export-table side of each critical section lives in lkm_symbols.c.
 * Must be initialised by spinlock_init() as the FIRST thing lkm_init()
 * does, before any lkm_export_symbol() call. */
spinlock_t g_lkm_lock;

/* ============================================================================
 *  MOP OS - LKM core: module list, load/unload lifecycle
 *  ============================================================================
 *
 *  Global doubly-linked list of loaded modules.  lkm_load_module() is the
 *  single entry point used by SYS_LOAD_MODULE: it verifies the signature,
 *  loads+relocates the ELF, calls module_init(), and links the module in.
 * ========================================================================== */

static lkm_module_t* g_lkm_list = 0;
static uint32_t      g_lkm_count = 0;

/* Forward declarations: lkm_find_module() below calls lkm_strcmp() before
 * its definition further down the file. */
static int lkm_strcmp(const char* a, const char* b);

/* --------------------------------------------------------------------------
 *  lkm_module_insert : add a module to the global list (tail).
 * ----------------------------------------------------------------------- */
void lkm_module_insert(lkm_module_t* mod)
{
    uint64_t flags;
    if (!mod) return;

    spinlock_acquire(&g_lkm_lock, &flags);

    mod->next = 0;
    mod->prev = 0;

    if (!g_lkm_list) {
        g_lkm_list = mod;
    } else {
        lkm_module_t* last = g_lkm_list;
        while (last->next) last = last->next;
        last->next = mod;
        mod->prev = last;
    }
    g_lkm_count++;
    kprintf("LKM: module '%s' linked (total=%u)\r\n",
            mod->name, g_lkm_count);

    spinlock_release(&g_lkm_lock, flags);
}

/* --------------------------------------------------------------------------
 *  lkm_module_remove : unlink a module from the global list.
 * ----------------------------------------------------------------------- */
static void lkm_module_remove(lkm_module_t* mod)
{
    uint64_t flags;
    if (!mod) return;

    spinlock_acquire(&g_lkm_lock, &flags);
    if (mod->prev) mod->prev->next = mod->next;
    else           g_lkm_list = mod->next;
    if (mod->next) mod->next->prev = mod->prev;
    g_lkm_count--;
    spinlock_release(&g_lkm_lock, flags);
}

/* --------------------------------------------------------------------------
 *  lkm_find_module : locate a loaded module by name.
 * ----------------------------------------------------------------------- */
static lkm_module_t* lkm_find_module(const char* name)
{
    uint64_t flags;
    lkm_module_t* m;
    lkm_module_t* found = 0;

    spinlock_acquire(&g_lkm_lock, &flags);
    m = g_lkm_list;
    while (m) {
        if (lkm_strcmp(m->name, name) == 0) { found = m; break; }
        m = m->next;
    }
    spinlock_release(&g_lkm_lock, flags);

    return found;
}

/* --------------------------------------------------------------------------
 *  Tiny local string helpers (kept out of headers to avoid duplication).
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

/* --------------------------------------------------------------------------
 *  lkm_init : one-time setup.  Registers the core kernel symbols that
 *  every module is expected to be able to call (printk, pci_*, kmalloc, ...).
 *  Called from kernel_main after heap + VMM are up.
 * ----------------------------------------------------------------------- */
extern uint32_t pci_read_u32(uint8_t,uint8_t,uint8_t,uint8_t);  /* pci.c */
extern uint16_t pci_read_u16(uint8_t,uint8_t,uint8_t,uint8_t);
extern uint8_t  pci_read_u8 (uint8_t,uint8_t,uint8_t,uint8_t);
extern void     pci_write_u32(uint8_t,uint8_t,uint8_t,uint8_t,uint32_t);
extern void     pci_write_u16(uint8_t,uint8_t,uint8_t,uint8_t,uint16_t);
extern void*    kmalloc(uint64_t size);           /* heap.c */
extern void     kfree(void* p);
extern void*    pmm_alloc_block(void);            /* fix: matches pmm.h:148 */
extern void     pmm_free_block(void* p);
extern int      vmm_map_page(uint64_t,uint64_t,uint64_t);  /* vmm.c */
extern void     vmm_unmap_page(uint64_t);

void lkm_init(void)
{
    spinlock_init(&g_lkm_lock);   /* before ANY export/lookup below */
    kprintf("LKM: initialising kernel export table...\r\n");

    /* Core console */
    lkm_export_symbol("kprintf",       (uint64_t)(uintptr_t)kprintf,   LKM_SYM_FUNC);
    /* PCI config space (for drivers that need to talk to their device). */
    lkm_export_symbol("pci_read_u32",  (uint64_t)(uintptr_t)pci_read_u32,  LKM_SYM_FUNC);
    lkm_export_symbol("pci_read_u16",  (uint64_t)(uintptr_t)pci_read_u16,  LKM_SYM_FUNC);
    lkm_export_symbol("pci_read_u8",   (uint64_t)(uintptr_t)pci_read_u8,   LKM_SYM_FUNC);
    lkm_export_symbol("pci_write_u32", (uint64_t)(uintptr_t)pci_write_u32, LKM_SYM_FUNC);
    lkm_export_symbol("pci_write_u16", (uint64_t)(uintptr_t)pci_write_u16, LKM_SYM_FUNC);
    /* Memory */
    lkm_export_symbol("kmalloc",       (uint64_t)(uintptr_t)kmalloc,   LKM_SYM_FUNC);
    lkm_export_symbol("kfree",         (uint64_t)(uintptr_t)kfree,     LKM_SYM_FUNC);
    lkm_export_symbol("pmm_alloc_block",(uint64_t)(uintptr_t)pmm_alloc_block, LKM_SYM_FUNC);
    lkm_export_symbol("pmm_free_block", (uint64_t)(uintptr_t)pmm_free_block, LKM_SYM_FUNC);
    lkm_export_symbol("vmm_map_page",   (uint64_t)(uintptr_t)vmm_map_page,  LKM_SYM_FUNC);
    lkm_export_symbol("vmm_unmap_page", (uint64_t)(uintptr_t)vmm_unmap_page,LKM_SYM_FUNC);

    /* Trusted hashes now come from the build-time table
     * (g_lkm_trusted_builtin, generated into lkm_trusted_gen.c by
     * tools/gen_trusted.ps1) - the old dummy registration is gone. */

    kprintf("LKM: %u kernel symbols exported, %u trusted hashes registered\r\n",
            g_lkm_ksym_count, 0);
}

/* --------------------------------------------------------------------------
 *  lkm_load_module : load a module from a memory buffer.
 *
 *  buf layout: [ ELF bytes (elf_size) ][ signature block (sig_size) ]
 *
 *  Steps:
 *    1. Verify the signature (rejects unsigned / tampered modules).
 *    2. Load + relocate + link the ELF (lkm_load_elf_module).
 *    3. Call module_init() if present.
 *    4. Mark ACTIVE.
 * ----------------------------------------------------------------------- */
int lkm_load_module(const void* buf, uint64_t buf_len,
                    lkm_module_t** out_mod)
{
    const uint8_t* p = (const uint8_t*)buf;
    uint64_t       elf_size, sig_size;
    int            rc;

    if (!buf || buf_len == 0 || !out_mod)
        return LKM_ERR_NO_MEMORY;

    /* ---- Parse the load header: first 16 bytes describe sizes. ----
     * User-space driver manager fills this before invoking SYS_LOAD_MODULE. */
    {
        uint64_t hdr_elf = 0, hdr_sig = 0;
        /* Read little-endian u64 from buf[0..7] and buf[8..15]. */
        for (int i = 0; i < 8; i++) {
            hdr_elf  |= ((uint64_t)p[i] << (8u * i));
            hdr_sig  |= ((uint64_t)p[8 + i] << (8u * i));
        }
        elf_size = hdr_elf;
        sig_size = hdr_sig;
    }

    if (elf_size == 0 || elf_size > buf_len)
        return LKM_ERR_BAD_ELF;
    if (elf_size + sig_size > buf_len)
        return LKM_ERR_BAD_ELF;

    /* ---- 1) Signature verification (security gate). ---- */
    if (!lkm_verify_signature(buf, elf_size, sig_size)) {
        kprintf("LKM: signature verification FAILED - refusing to load\r\n");
        return LKM_ERR_BAD_SIG;
    }

    /* ---- 2) Load + relocate + link the ELF module. ---- */
    /* buf is const void*; skip the 16-byte size header via uint8_t arithmetic. */
    rc = lkm_load_elf_module((const uint8_t*)buf + 16,
                             elf_size,
                             out_mod);
    if (rc != 0) {
        kprintf("LKM: ELF load failed (%d)\r\n", rc);
        return rc;
    }

    /* ---- 3) Call module_init() if present. ---- */
    {
        lkm_module_t* mod = *out_mod;
        if (mod->entry_point != 0) {
            int (*module_init)(void) = (int (*)(void))(uintptr_t)mod->entry_point;
            kprintf("LKM: calling module_init() at 0x%llx\r\n",
                    (unsigned long long)mod->entry_point);
            int init_rc = module_init();
            kprintf("LKM: module_init() returned %d\r\n", init_rc);
            mod->state = LKM_STATE_ACTIVE;
        } else {
            mod->state = LKM_STATE_ACTIVE;
            kprintf("LKM: no module_init entry - loaded as passive module\r\n");
        }
    }

    return LKM_ERR_OK;
}

/* --------------------------------------------------------------------------
 *  lkm_unload_module : unload by name.  Runs module_exit() if present,
 *  then frees all memory and unlinks.
 * ----------------------------------------------------------------------- */
int lkm_unload_module(const char* name)
{
    lkm_module_t* mod = lkm_find_module(name);
    if (!mod) return LKM_ERR_NOT_FOUND;

    if (mod->state != LKM_STATE_ACTIVE)
        return LKM_ERR_ERROR;

    /* Call module_exit() if the module exported one. */
    if (mod->entry_point != 0) {
        /* Captured at load time (lkm_elf.c export loop) - no global-name
         * lookup, so a second module can never hijack this call. */
        uint64_t exit_addr = mod->module_exit_addr;
        if (exit_addr != 0) {
            void (*module_exit)(void) = (void (*)(void))(uintptr_t)exit_addr;
            kprintf("LKM: calling module_exit() at 0x%llx\r\n",
                    (unsigned long long)exit_addr);
            module_exit();
        }
    }

    /* Purge this module's exports BEFORE unlinking: the image is freed
     * right after, and a stale entry would be a use-after-free target
     * for any module loaded later. */
    lkm_remove_all_symbols_of(mod);

    lkm_module_remove(mod);
    lkm_unload_elf_module(mod);
    kprintf("LKM: module '%s' unloaded\r\n", name);
    return LKM_ERR_OK;
}

/* --------------------------------------------------------------------------
 *  lkm_lookup_symbol : public wrapper (defined in lkm_symbols.c).
 * ----------------------------------------------------------------------- */
uint64_t lkm_lookup_symbol(const char* name);

/* --------------------------------------------------------------------------
 *  lkm_call_init : manually invoke a loaded module's init entry.
 * ----------------------------------------------------------------------- */
int lkm_call_init(lkm_module_t* mod)
{
    if (!mod || mod->entry_point == 0) return -1;
    int (*init)(void) = (int (*)(void))(uintptr_t)mod->entry_point;
    return init();
}

/* --------------------------------------------------------------------------
 *  lkm_list_modules : debug dump of all loaded modules.
 * ----------------------------------------------------------------------- */
void lkm_list_modules(void)
{
    lkm_module_t* m = g_lkm_list;
    kprintf("===== Loaded LKM modules (%u) =====\r\n", g_lkm_count);
    while (m) {
        kprintf("  %-16s state=%u load=0x%llx size=0x%llx entry=%p req=%u\r\n",
                m->name, (unsigned)m->state,
                (unsigned long long)m->load_addr,
                (unsigned long long)m->module_size,
                (void*)(uintptr_t)m->entry_point,
                (unsigned)m->n_required);
        m = m->next;
    }
    kprintf("====================================\r\n");
}

/* --------------------------------------------------------------------------
 *  lkm_strncpy / lkm_strcmp exported for lkm_symbols.c and lkm_elf.c
 *  (those files have their own local static copies; this is just the
 *  single canonical implementation used by lkm.c itself).
 * ----------------------------------------------------------------------- */