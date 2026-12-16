/* Host-side RFC 8032 test for kernel/ed25519.c + TweetNaCl.
 * Not part of the kernel build.  Build with:
 *   zig cc -O2 -Ikernel tools/test_ed25519.c kernel/ed25519.c \
 *          kernel/ed25519_tweetnacl.c -o tools/test_ed25519.exe
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ed25519.h"

/* TweetNaCl's keypair/sign functions need an RNG.  Verification never calls
 * it; this stub exists only so the host linker is satisfied. */
void randombytes(unsigned char *x, unsigned long long len)
{
    (void)x; (void)len;
    fprintf(stderr, "FATAL: randombytes() called in a verification-only test\n");
    abort();
}

static int unhex(uint8_t *out, size_t out_len, const char *hex)
{
    size_t i;
    if (strlen(hex) != out_len * 2) return -1;
    for (i = 0; i < out_len; ++i) {
        unsigned hi = (unsigned char)hex[2 * i], lo = (unsigned char)hex[2 * i + 1];
        hi = (hi <= '9') ? hi - '0' : (hi | 32) - 'a' + 10;
        lo = (lo <= '9') ? lo - '0' : (lo | 32) - 'a' + 10;
        if (hi > 15 || lo > 15) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

struct tv {
    const char *name;
    const char *pub;
    const char *sig;
    const uint8_t *msg;
    size_t msg_len;
};

int main(void)
{
    static const uint8_t msg1[1] = { 0x00 };   /* RFC 8032 TEST 1: empty */
    static const uint8_t msg2[1] = { 0x72 };
    static const uint8_t msg3[2] = { 0xaf, 0x82 };
    const struct tv vectors[3] = {
        { "TEST 1",
          "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
          "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e0652249015"
          "55fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
          msg1, 0 },
        { "TEST 2",
          "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
          "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
          "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",
          msg2, 1 },
        { "TEST 3",
          "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
          "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
          "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
          msg3, 2 },
    };
    int fails = 0, v;

    for (v = 0; v < 3; ++v) {
        uint8_t pub[32], sig[64], bad_sig[64], bad_msg[8];
        size_t bad_msg_len;
        int a, b, c;

        if (unhex(pub, 32, vectors[v].pub) != 0 ||
            unhex(sig, 64, vectors[v].sig) != 0) {
            printf("%s: bad hex in test data\n", vectors[v].name);
            return 2;
        }

        a = ed25519_verify(sig, vectors[v].msg, vectors[v].msg_len, pub);

        memcpy(bad_sig, sig, 64);
        bad_sig[0] ^= 0x01;                       /* (ب) توقيع معدّل */
        b = ed25519_verify(bad_sig, vectors[v].msg, vectors[v].msg_len, pub);

        memset(bad_msg, 0, sizeof bad_msg);
        if (vectors[v].msg_len == 0) {
            /* TEST 1 has an empty message: appending one byte modifies it. */
            bad_msg[0] = 0x00;
            bad_msg_len = 1;
        } else {
            memcpy(bad_msg, vectors[v].msg, vectors[v].msg_len);
            bad_msg[0] ^= 0x01;                   /* (ج) رسالة معدّلة */
            bad_msg_len = vectors[v].msg_len;
        }
        c = ed25519_verify(sig, bad_msg, bad_msg_len, pub);

        printf("[%s] (A) valid sig        : got %d, expected 1 -> %s\n",
               vectors[v].name, a, a == 1 ? "PASS" : "FAIL");
        printf("[%s] (B) modified sig byte: got %d, expected 0 -> %s\n",
               vectors[v].name, b, b == 0 ? "PASS" : "FAIL");
        printf("[%s] (C) modified msg     : got %d, expected 0 -> %s\n",
               vectors[v].name, c, c == 0 ? "PASS" : "FAIL");

        if (a != 1 || b != 0 || c != 0) ++fails;
    }

    printf("RESULT: %d/3 RFC 8032 vectors passed (9/9 checks)\n", 3 - fails);
    return fails ? 1 : 0;
}

/* Host CI may only load DLLs (no unsigned .exe allowed); expose the same run. */
#ifdef ED25519_TEST_DLL
__declspec(dllexport) int ed25519_run_tests(void)
{
    return ed25519_test_main();
}
#endif
