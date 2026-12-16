#include "lkm.h"
#include "kprintf.h"

/* ============================================================================
 *  MOP OS - Kernel exported symbol table for LKM
 *  ============================================================================
 *
 *  This is the only gateway a module has into the kernel.  A module's
 *  undefined symbols are resolved by name against this table at load time.
 *  Each subsystem registers its own public entry points here during init.
 *
 *  NOTE: This table is deliberately small and auditable.  It is NOT exposed
 *  to Ring 3 - only LKM code (Ring 0) may call lkm_lookup_symbol().
 * ========================================================================== */

#define LKM_KSYM_MAX  64u

/* Forward declarations: both helpers are used below before their
 * definitions further down the file. */
static int  lkm_strcmp(const char* a, const char* b);
static void lkm_strncpy(char* dst, const char* src, uint64_t n);

lkm_ksym_t g_lkm_ksym_table[LKM_KSYM_MAX];
uint32_t   g_lkm_ksym_count = 0u;

/* --------------------------------------------------------------------------
 *  lkm_export_symbol : register one kernel symbol so modules can bind to it.
 * ----------------------------------------------------------------------- */
void lkm_export_symbol(const char* name, uint64_t addr, uint8_t type)
{
    uint32_t i;
    uint64_t flags;

    spinlock_acquire(&g_lkm_lock, &flags);

    if (g_lkm_ksym_count >= LKM_KSYM_MAX) {
        kprintf("LKM: export table full - cannot export '%s'\r\n", name);
        spinlock_release(&g_lkm_lock, flags);
        return;
    }

    /* Reject duplicates. */
    for (i = 0; i < g_lkm_ksym_count; i++) {
        if (g_lkm_ksym_table[i].name[0] &&
            lkm_strcmp(g_lkm_ksym_table[i].name, name) == 0) {
            kprintf("LKM: symbol '%s' already exported - skipping\r\n", name);
            spinlock_release(&g_lkm_lock, flags);
            return;
        }
    }

    lkm_strncpy(g_lkm_ksym_table[g_lkm_ksym_count].name, name,
                LKM_NAME_LEN - 1u);
    g_lkm_ksym_table[g_lkm_ksym_count].addr = addr;
    g_lkm_ksym_table[g_lkm_ksym_count].type = type;
    g_lkm_ksym_count++;

    kprintf("LKM: exported '%s' @ 0x%llx\r\n", name,
            (unsigned long long)addr);

    spinlock_release(&g_lkm_lock, flags);
}

/* --------------------------------------------------------------------------
 *  lkm_lookup_symbol : find a kernel symbol by name.
 *  Returns the address, or 0 if not found.
 * ----------------------------------------------------------------------- */
uint64_t lkm_lookup_symbol(const char* name)
{
    uint32_t i;
    uint64_t flags;
    uint64_t found = 0;

    spinlock_acquire(&g_lkm_lock, &flags);

    for (i = 0; i < g_lkm_ksym_count; i++) {
        if (g_lkm_ksym_table[i].name[0] &&
            lkm_strcmp(g_lkm_ksym_table[i].name, name) == 0) {
            found = g_lkm_ksym_table[i].addr;
            break;
        }
    }

    spinlock_release(&g_lkm_lock, flags);
    return found;
}

/* --------------------------------------------------------------------------
 *  lkm_remove_all_symbols_of : purge every export owned by `mod`.
 *
 *  Ownership = the symbol's address lies inside the module's image
 *  [load_addr, load_addr + module_size).  Called from lkm_unload_module()
 *  BEFORE the image is freed, so no stale entry can ever resolve to a
 *  dangling address (use-after-free) that a later module could bind to.
 * ----------------------------------------------------------------------- */
void lkm_remove_all_symbols_of(const lkm_module_t* mod)
{
    uint32_t i, j = 0;
    uint32_t removed = 0;
    uint64_t flags;

    if (!mod || mod->load_addr == 0 || mod->module_size == 0)
        return;

    /* Caller (lkm_unload_module) does NOT hold g_lkm_lock - the lock is
     * taken exactly once here, at the function that needs it (no nesting). */
    spinlock_acquire(&g_lkm_lock, &flags);

    /* Compact: keep every symbol NOT owned by this module. */
    for (i = 0; i < g_lkm_ksym_count; i++) {
        uint64_t a = g_lkm_ksym_table[i].addr;
        if (a >= mod->load_addr && a < mod->load_addr + mod->module_size) {
            removed++;
            continue;
        }
        if (j != i)
            g_lkm_ksym_table[j] = g_lkm_ksym_table[i];
        j++;
    }

    /* Scrub the vacated tail so a stale name can never match again. */
    for (i = j; i < g_lkm_ksym_count; i++) {
        lkm_strncpy(g_lkm_ksym_table[i].name, "", LKM_NAME_LEN);
        g_lkm_ksym_table[i].addr = 0;
        g_lkm_ksym_table[i].type = 0;
    }
    g_lkm_ksym_count = j;

    kprintf("LKM: removing %u symbols for '%s'\r\n", removed, mod->name);

    spinlock_release(&g_lkm_lock, flags);
}

/* --------------------------------------------------------------------------
 *  Tiny freestanding string helpers (no libc).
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