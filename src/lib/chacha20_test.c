/*
 * chacha20_test.c - the block function against RFC 8439's test vectors
 * (section 2.3.2, and appendix A.1 vectors 1 and 2).
 */
#include "test/ktest.h"
#include "lib/chacha20.h"
#include "lib/string.h"

static void from_hex(const char *hex, uint8_t *out, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        uint8_t v = 0;
        for (int k = 0; k < 2; k++) {
            char c = hex[2 * i + k];
            v = (uint8_t)(v << 4 | (c <= '9' ? c - '0' : c - 'a' + 10));
        }
        out[i] = v;
    }
}

KTEST(chacha20_block_matches_rfc8439)
{
    uint8_t key[32], nonce[12], out[64], want[64];

    /* Section 2.3.2: key 00..1f, counter 1, nonce 000000090000004a00000000. */
    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)i;
    from_hex("000000090000004a00000000", nonce, 12);
    chacha20_block(key, 1, nonce, out);
    from_hex("10f1e7e4d13b5915500fdd1fa32071c4c7d1f4c733c068030422aa9ac3d46c4e"
             "d2826446079faa0914c2d705d98b02a2b5129cd1de164eb9cbd083e8a2503c4e", want, 64);
    KCHECK(memcmp(out, want, 64) == 0);

    /* A.1 vector 1: all zero, counter 0. */
    memset(key, 0, 32);
    memset(nonce, 0, 12);
    chacha20_block(key, 0, nonce, out);
    from_hex("76b8e0ada0f13d90405d6ae55386bd28bdd219b8a08ded1aa836efcc8b770dc7"
             "da41597c5157488d7724e03fb8d84a376a43b8f41518a11cc387b669b2ee6586", want, 64);
    KCHECK(memcmp(out, want, 64) == 0);

    /* A.1 vector 2: all zero, counter 1. */
    chacha20_block(key, 1, nonce, out);
    from_hex("9f07e7be5551387a98ba977c732d080dcb0f29a048e3656912c6533e32ee7aed"
             "29b721769ce64e43d57133b074d839d531ed1f28510afb45ace10a1f4b794d6f", want, 64);
    KCHECK(memcmp(out, want, 64) == 0);
}
