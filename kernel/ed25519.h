#ifndef ED25519_H
#define ED25519_H

#include <stdint.h>

/* Ed25519 signature verification (RFC 8032).
 * Returns 1 = valid, 0 = invalid.
 * Calls crypto_sign_open from TweetNaCl. */
int ed25519_verify(const uint8_t sig[64],
                   const uint8_t *msg, uint64_t msg_len,
                   const uint8_t pubkey[32]);

#endif /* ED25519_H */
