#ifndef MOP_LKM_SIGNATURE_H
#define MOP_LKM_SIGNATURE_H

#include <stdint.h>
#include "lkm.h"

/* ============================================================================
 *  MOP OS - LKM signature verification (SHA-256)
 * ========================================================================== */

/* Register a trusted module hash (call at boot). */
void lkm_trusted_register(const char* name, const uint8_t hash[32]);

/* One entry of the build-time trusted hash table (the root of trust).
 * Generated into lkm_trusted_gen.c by tools/gen_trusted.ps1 at build time,
 * one entry per *.ko.signed file. */
typedef struct {
    char     name[LKM_NAME_LEN];   /* e.g. "hello" */
    uint8_t  hash[32];             /* SHA-256 of the module's ELF bytes */
    uint8_t  active;               /* 1 = valid entry */
} lkm_trusted_entry_t;

/* Defined in lkm_trusted_gen.c (GENERATED - do not edit by hand). */
extern const lkm_trusted_entry_t g_lkm_trusted_builtin[];
extern const uint32_t            g_lkm_trusted_builtin_count;

/* Verify the trailing signature block of a module buffer.
 * buf = the FULL load buffer [16-byte size header|ELF|signature block];
 * the 16-byte header is skipped internally (same +16 convention as
 * lkm_load_module's ELF hand-off at lkm.c:205).
 * Returns 1 on success, 0 on failure. */
int lkm_verify_signature(const void* buf, uint64_t elf_size, uint64_t sig_size);

/* Hex-dump a 32-byte digest (debug). */
void lkm_print_hash(const char* label, const uint8_t hash[32]);

#endif /* MOP_LKM_SIGNATURE_H */