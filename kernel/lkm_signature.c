#include "lkm.h"
#include "kprintf.h"
#include "lkm_signature.h"   /* lkm_trusted_entry_t + lkm_trusted_register */
#include "ed25519.h"         /* ed25519_verify()  (TweetNaCl crypto_sign_open) */
#include "ed25519_pubkey.h"  /* g_ed25519_pubkey[32] (burned in at build time) */

/* ============================================================================
 *  MOP OS - LKM signature verification (Ed25519 / RFC 8032)
 *  ============================================================================
 *
 *  Every module presented to SYS_LOAD_MODULE carries a detached Ed25519
 *  signature over the ELF bytes only.  The public key is compiled into the
 *  kernel (kernel/ed25519_pubkey.c); there is no mutable hash allowlist.
 *
 *  Load buffer layout produced by tools/sign_tool.py (little-endian):
 *      [elf_size: u64][sig_size=88: u64][ELF bytes]
 *      ["ED25" : 4][Ed25519 signature : 64][reserved : 20]
 *  Total = 16 + elf_size + 88 bytes.
 * ========================================================================== */

#define LKM_SIG_BLOCK   88u

/* Local copy of the tiny string helper (each LKM translation unit keeps its
 * own static copy to avoid header coupling - same pattern as lkm_elf.c). */
static void lkm_strncpy(char* dst, const char* src, uint64_t n)
{
    uint64_t i = 0;
    while (i < n && src[i]) { dst[i] = src[i]; i++; }
    while (i < n) { dst[i] = 0; i++; }
}

/* Kept for API compatibility (unused by the Ed25519 gate). */
typedef struct {
    uint8_t  hash[32];
    char     name[LKM_NAME_LEN];
    uint8_t  active;
    uint8_t  pad[7];
} lkm_trusted_t;

#define LKM_TRUSTED_MAX  16u
static lkm_trusted_t g_lkm_trusted[LKM_TRUSTED_MAX];

/* --------------------------------------------------------------------------
 *  lkm_trusted_register : add one approved module hash (call at boot).
 * ----------------------------------------------------------------------- */
void lkm_trusted_register(const char* name, const uint8_t hash[32])
{
    uint32_t i;
    for (i = 0; i < LKM_TRUSTED_MAX; i++) {
        if (!g_lkm_trusted[i].active) {
            lkm_strncpy(g_lkm_trusted[i].name, name, LKM_NAME_LEN - 1u);
            for (unsigned j = 0; j < 32u; j++)
                g_lkm_trusted[i].hash[j] = hash[j];
            g_lkm_trusted[i].active = 1;
            kprintf("LKM: trusted '%s' registered\r\n", name);
            return;
        }
    }
    kprintf("LKM: trusted table full - cannot register '%s'\r\n", name);
}

/* --------------------------------------------------------------------------
 *  lkm_verify_signature : verify the detached Ed25519 signature of a module.
 *  buf points at the FULL load buffer [16-byte size header|ELF|sig block].
 *  Returns 1 on success, 0 on failure (fail-closed).
 * ----------------------------------------------------------------------- */
int lkm_verify_signature(const void* buf, uint64_t elf_size, uint64_t sig_size)
{
    const uint8_t* p = (const uint8_t*)buf;
    uint64_t hdr_elf = 0, hdr_sig = 0;
    uint64_t i;
    const uint8_t* elf;
    const uint8_t* sig;

    if (!p) {
        kprintf("LKM: Ed25519 signature INVALID\r\n");
        return 0;
    }

    /* (a,b) Sizes come from the 16-byte little-endian header at buf[0..15]. */
    for (i = 0; i < 8u; i++) {
        hdr_elf |= ((uint64_t)p[i] << (8u * i));
        hdr_sig |= ((uint64_t)p[8u + i] << (8u * i));
    }
    /* The caller parsed the same header; reject any disagreement. */
    if (hdr_elf != elf_size || hdr_sig != sig_size || hdr_elf == 0) {
        kprintf("LKM: bad size header - Ed25519 signature INVALID\r\n");
        return 0;
    }

    /* (c) Only the 88-byte Ed25519 block is accepted (SHA-256's 64 rejected). */
    if (sig_size != (uint64_t)LKM_SIG_BLOCK) {
        kprintf("LKM: bad sig_size %llu (expected %u) - Ed25519 signature INVALID\r\n",
                (unsigned long long)sig_size, (unsigned int)LKM_SIG_BLOCK);
        return 0;
    }

    /* (d) Buffer length: lkm.c:189-192 already rejects elf_size+sig_size >
     * buf_len, and dm.c checks the 16-byte header.  With sig_size == 88 this
     * bounds the whole [header|ELF|block] image; guard overflow defensively. */
    if (hdr_elf > (uint64_t)-1 - 16u - LKM_SIG_BLOCK) {
        kprintf("LKM: bad elf_size - Ed25519 signature INVALID\r\n");
        return 0;
    }

    /* (e) The magic at buf[16+elf_size] must be "ED25". */
    elf = p + 16u;
    if (elf[hdr_elf] != 'E' || elf[hdr_elf + 1u] != 'D' ||
        elf[hdr_elf + 2u] != '2' || elf[hdr_elf + 3u] != '5') {
        kprintf("LKM: bad signature magic - Ed25519 signature INVALID\r\n");
        return 0;
    }

    /* (f,g) Detached signature follows the magic; message is the ELF bytes. */
    sig = elf + hdr_elf + 4u;

    /* (h) Verify with the burned-in public key. */
    if (ed25519_verify(sig, elf, hdr_elf, g_ed25519_pubkey) == 1) {
        kprintf("LKM: Ed25519 signature OK\r\n");
        return 1;
    }
    kprintf("LKM: Ed25519 signature INVALID\r\n");
    return 0;
}

/* --------------------------------------------------------------------------
 *  lkm_print_hash : hex dump a 32-byte digest (debug).
 * ----------------------------------------------------------------------- */
void lkm_print_hash(const char* label, const uint8_t hash[32])
{
    unsigned i;
    kprintf("%s: ", label);
    for (i = 0; i < 32u; i++)
        kprintf("%02x", hash[i]);
    kprintf("\r\n");
}
