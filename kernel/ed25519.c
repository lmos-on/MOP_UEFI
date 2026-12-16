/* Thin Ed25519 verification wrapper around TweetNaCl (public domain).
 * No curve/hash code here: crypto_sign_open() in ed25519_tweetnacl.c does it. */
#include "ed25519.h"

/* The official tweetnacl.h maps crypto_sign_open -> crypto_sign_ed25519_open
 * -> crypto_sign_ed25519_tweet_open, so this declaration binds to the symbol
 * actually emitted by ed25519_tweetnacl.c. */
#include "tweetnacl.h"

extern int crypto_sign_open(unsigned char *m, unsigned long long *mlen,
                            const unsigned char *sm, unsigned long long smlen,
                            const unsigned char *pk);

/* Bounded, static buffers: kernel task stacks are only 4 KiB (task.h), so a
 * message-sized stack buffer is not safe.  Callers must serialize calls. */
#define ED25519_MAX_MSG 16384UL

/* TweetNaCl's crypto_sign_*keypair() helpers reference randombytes() even
 * though the kernel only ever calls crypto_sign_open() (verification).  With
 * no -ffunction-sections/--gc-sections those references survive linking, so
 * provide a deliberately inert stub: it zero-fills and is never reached on
 * the verification path. */
void randombytes(unsigned char* x, unsigned long long len)
{
    unsigned long long i;
    for (i = 0; i < len; ++i) x[i] = 0;
}

int ed25519_verify(const uint8_t sig[64],
                   const uint8_t *msg, uint64_t msg_len,
                   const uint8_t pubkey[32])
{
    static unsigned char signed_msg[64 + ED25519_MAX_MSG];
    static unsigned char opened[64 + ED25519_MAX_MSG];
    unsigned long long mlen = 0;
    uint64_t i;

    if (msg_len > ED25519_MAX_MSG) return 0;
    if (msg_len != 0 && msg == 0) return 0;

    /* TweetNaCl takes a *signed message* [R || S || msg], not a detached sig. */
    for (i = 0; i < 64; ++i) signed_msg[i] = sig[i];
    for (i = 0; i < msg_len; ++i) signed_msg[64 + i] = msg[i];

    if (crypto_sign_open(opened, &mlen, signed_msg,
                         (unsigned long long)(64 + msg_len), pubkey) != 0)
        return 0;
    if (mlen != msg_len) return 0;   /* defensive: no trailing bytes allowed */
    return 1;
}
