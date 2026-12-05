/*
 * blake2b_test.c - tests for lib/blake2b.c: RFC 7693's example ("abc"),
 * the empty input, and data fed in odd pieces across block borders (the
 * answers are what `b2sum` prints for the same bytes).
 */
#include <stdint.h>
#include "lib/blake2b.h"
#include "lib/string.h"
#include "test/ktest.h"

static void hex(const uint8_t *bytes, size_t n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[2 * n] = '\0';
}

KTEST(blake2b_known_answers)
{
    uint8_t d[BLAKE2B_SIZE];
    char h[2 * BLAKE2B_SIZE + 1];

    blake2b("abc", 3, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d1"
                     "7d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923");

    blake2b("", 0, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "786a02f742015903c6c6fd852552d272912f4740e15847618a86e217f71f5419"
                     "d25e1031afee585313896444934eb04b903a685b1448b755d56f701afe9be2ce");

    /* Exactly one block of zeros: the last block must not be compressed
     * early as an ordinary one. */
    static uint8_t zeros[BLAKE2B_BLOCK];
    blake2b(zeros, sizeof zeros, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "865939e120e6805438478841afb739ae4250cf372653078a065cdcfffca4caf7"
                     "98e6d462b65d658fc165782640eded70963449ae1500fb0f24981d7727e22c41");

    /* 1000 bytes in pieces of 1..13 bytes. */
    static uint8_t data[1000];
    for (int i = 0; i < 1000; i++)
        data[i] = (uint8_t)((i * 7 + i / 251) & 255);
    struct blake2b s;
    blake2b_init(&s);
    for (int i = 0; i < 1000;) {
        int n = i % 13 + 1;
        if (i + n > 1000)
            n = 1000 - i;
        blake2b_update(&s, data + i, (size_t)n);
        i += n;
    }
    blake2b_final(&s, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "c054722b157dd6675c0e02672bf04183d61f9d7a258dc0368bcc619b39a2bd7e"
                     "067de1b7d6636127d2e302c608e0d904c7a44e35bfee1683a83c5ab7627ca1e3");
    /* In one piece: the same. */
    uint8_t whole[BLAKE2B_SIZE];
    blake2b(data, sizeof data, whole);
    KCHECK(memcmp(whole, d, sizeof d) == 0);
}
