#ifndef MOP_CRYPTO_H
#define MOP_CRYPTO_H

#include <stdint.h>
#include <stddef.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Dual-Layer Encryption Architecture (Step 10.3)
 *
 *  LAYER A (Developer / Master): Protects kernel logic, IP, and system binaries.
 *    - Key derived from developer password at build time (SHA-256 of passphrase)
 *    - Encrypts kernel .text/.rodata sections, critical data structures
 *    - Never exposed to Ring 3; decryption only in early boot (core_gate)
 *
 *  LAYER B (User / Volume): Per-deployment user data encryption.
 *    - Independent key per deployment (user passphrase + salt)
 *    - Encrypts user volumes, home directories, application data
 *    - Managed entirely in Ring 3 via syscalls; kernel only provides primitives
 *
 *  SEPARATION GUARANTEES:
 *    - Layer A key never touches user-accessible memory
 *    - Layer B operations use separate syscall ABI (SYS_CRYPTO_*)
 *    - Compromise of Layer B does not reveal Layer A
 *    - Compromise of Layer A requires developer credentials + hardware access
 * ------------------------------------------------------------------------- */

/* AES-256 context (256-bit key, 128-bit block) */
#define AES_KEY_SIZE    32
#define AES_BLOCK_SIZE  16
#define AES_ROUNDS      14

typedef struct {
    uint32_t rk[4 * (AES_ROUNDS + 1)];
    uint32_t rounds;
} aes256_ctx_t;

/* SHA-256 context (reused from kernel.c) */
typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    unsigned n;
} sha256_ctx_t;

/* Layer A: Developer Master Key Management */
void crypto_layer_a_init(const uint8_t* dev_passphrase, size_t pass_len);
void crypto_layer_a_seal(void);              /* Lock Layer A after boot   */
int  crypto_layer_a_unseal(const uint8_t* passphrase, size_t pass_len);
int  crypto_layer_a_encrypt(const uint8_t* src, uint8_t* dst, size_t len);
int  crypto_layer_a_decrypt(const uint8_t* src, uint8_t* dst, size_t len);

/* Layer B: User Volume Encryption (Ring-3 accessible via syscalls) */
typedef enum {
    CRYPTO_ALGO_AES256_XTS = 0,
    CRYPTO_ALGO_CHACHA20_POLY1305 = 1,
} crypto_algo_t;

typedef struct {
    uint8_t key[64];          /* XTS needs 2x key (tweak + data) */
    uint8_t salt[16];
    crypto_algo_t algo;
    int     initialized;
} crypto_volume_t;

int  crypto_volume_init(crypto_volume_t* vol, const uint8_t* passphrase,
                        size_t pass_len, crypto_algo_t algo);
int  crypto_volume_encrypt(crypto_volume_t* vol, uint64_t sector,
                           const uint8_t* src, uint8_t* dst, size_t sectors);
int  crypto_volume_decrypt(crypto_volume_t* vol, uint64_t sector,
                           const uint8_t* src, uint8_t* dst, size_t sectors);
void crypto_volume_wipe(crypto_volume_t* vol);   /* Securely erase keys */

/* Primitive operations (used by both layers) */
void aes256_key_expand(const uint8_t* key, aes256_ctx_t* ctx);
void aes256_encrypt_block(const aes256_ctx_t* ctx, const uint8_t* in, uint8_t* out);
void aes256_decrypt_block(const aes256_ctx_t* ctx, const uint8_t* in, uint8_t* out);
void xts_encrypt(const aes256_ctx_t* ctx_data, const aes256_ctx_t* ctx_tweak,
                 uint64_t sector, const uint8_t* src, uint8_t* dst, size_t blocks);
void xts_decrypt(const aes256_ctx_t* ctx_data, const aes256_ctx_t* ctx_tweak,
                 uint64_t sector, const uint8_t* src, uint8_t* dst, size_t blocks);

/* Secure memory operations */
void secure_zero(void* ptr, size_t len);
int  secure_memcmp(const void* a, const void* b, size_t len);

#endif /* MOP_CRYPTO_H */