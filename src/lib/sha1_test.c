/*
 * sha1_test.c - tests for lib/sha1.c and lib/aes.c against published
 * vectors: FIPS 180-4 (SHA-1), RFC 2202 (HMAC-SHA-1), RFC 6070
 * (PBKDF2-HMAC-SHA-1), FIPS 197 (AES-128) and RFC 3394 (key wrap).
 */
#include <stdint.h>
#include "lib/aes.h"
#include "lib/sha1.h"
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

static size_t unhex(const char *text, uint8_t *out)
{
    size_t n = 0;
    while (text[0] && text[1]) {
        int v = 0;
        for (int i = 0; i < 2; i++) {
            char c = text[i];
            v = v * 16 + (c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0');
        }
        out[n++] = (uint8_t)v;
        text += 2;
    }
    return n;
}

KTEST(sha1_known_answers)
{
    uint8_t d[SHA1_SIZE];
    char h[2 * SHA1_SIZE + 1];

    sha1("abc", 3, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "a9993e364706816aba3e25717850c26c9cd0d89d");

    sha1("", 0, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "da39a3ee5e6b4b0d3255bfef95601890afd80709");

    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha1(two, strlen(two), d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "84983e441c3bd26ebaae4aa1f95129e5e54670f1");

    struct sha1 s;
    sha1_init(&s);
    char a[777];
    memset(a, 'a', sizeof a);
    size_t left = 1000000;
    while (left > 0) {
        size_t n = left < sizeof a ? left : sizeof a;
        sha1_update(&s, a, n);
        left -= n;
    }
    sha1_final(&s, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
}

KTEST(hmac_sha1_rfc2202)
{
    uint8_t d[SHA1_SIZE];
    char h[2 * SHA1_SIZE + 1];

    uint8_t key1[20];
    memset(key1, 0x0b, sizeof key1);
    hmac_sha1(key1, sizeof key1, "Hi There", 8, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "b617318655057264e28bc0b6fb378c8ef146be00");

    hmac_sha1("Jefe", 4, "what do ya want for nothing?", 28, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79");

    uint8_t key6[80];
    memset(key6, 0xaa, sizeof key6);
    const char *m6 = "Test Using Larger Than Block-Size Key - Hash Key First";
    hmac_sha1(key6, sizeof key6, m6, strlen(m6), d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "aa4ae5e15272d00e95705637ce8a3b55ed402112");

    /* The same message given in pieces. */
    const void *pieces[3] = { "what do ", "ya want ", "for nothing?" };
    size_t sizes[3] = { 8, 8, 12 };
    hmac_sha1_vector("Jefe", 4, 3, pieces, sizes, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79");
}

KTEST(pbkdf2_sha1_rfc6070)
{
    uint8_t d[25];
    char h[2 * sizeof d + 1];

    pbkdf2_sha1("password", 8, "salt", 4, 1, d, 20);
    hex(d, 20, h);
    KCHECK_STR_EQ(h, "0c60c80f961f0e71f3a9b524af6012062fe037a6");

    pbkdf2_sha1("password", 8, "salt", 4, 2, d, 20);
    hex(d, 20, h);
    KCHECK_STR_EQ(h, "ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957");

    pbkdf2_sha1("password", 8, "salt", 4, 4096, d, 20);
    hex(d, 20, h);
    KCHECK_STR_EQ(h, "4b007901b765489abead49d926f721d065a429c1");

    /* More than one block of output. */
    const char *p = "passwordPASSWORDpassword";
    const char *s = "saltSALTsaltSALTsaltSALTsaltSALTsalt";
    pbkdf2_sha1(p, strlen(p), s, strlen(s), 4096, d, 25);
    hex(d, 25, h);
    KCHECK_STR_EQ(h, "3d2eec4fe41c849b80c8d83662c0e44a8b291a964cf2f07038");
}

KTEST(aes128_fips197)
{
    uint8_t key[16], in[16], out[16], back[16];
    char h[33];
    struct aes128 aes;

    /* FIPS 197 appendix C.1. */
    unhex("000102030405060708090a0b0c0d0e0f", key);
    unhex("00112233445566778899aabbccddeeff", in);
    aes128_init(&aes, key);
    aes128_encrypt(&aes, in, out);
    hex(out, 16, h);
    KCHECK_STR_EQ(h, "69c4e0d86a7b0430d8cdb78070b4c55a");
    aes128_decrypt(&aes, out, back);
    KCHECK(memcmp(back, in, 16) == 0);

    /* FIPS 197 appendix B. */
    unhex("2b7e151628aed2a6abf7158809cf4f3c", key);
    unhex("3243f6a8885a308d313198a2e0370734", in);
    aes128_init(&aes, key);
    aes128_encrypt(&aes, in, out);
    hex(out, 16, h);
    KCHECK_STR_EQ(h, "3925841d02dc09fbdc118597196a0b32");
    aes128_decrypt(&aes, out, back);
    KCHECK(memcmp(back, in, 16) == 0);
}

KTEST(aes_key_wrap_rfc3394)
{
    uint8_t kek[16], plain[32], wrapped[40], back[32];
    char h[81];

    /* RFC 3394 section 4.1. */
    unhex("000102030405060708090a0b0c0d0e0f", kek);
    unhex("00112233445566778899aabbccddeeff", plain);
    aes_key_wrap(kek, plain, 16, wrapped);
    hex(wrapped, 24, h);
    KCHECK_STR_EQ(h, "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5");
    KCHECK(aes_key_unwrap(kek, wrapped, 24, back));
    KCHECK(memcmp(back, plain, 16) == 0);

    /* 256 bits of key data under a 128-bit KEK (the size of a WPA2 GTK
     * plus padding); answer computed with an independent implementation. */
    unhex("00112233445566778899aabbccddeeff000102030405060708090a0b0c0d0e0f", plain);
    aes_key_wrap(kek, plain, 32, wrapped);
    hex(wrapped, 40, h);
    KCHECK_STR_EQ(h, "11826840774d993ff9c2fa02cca3cea0e93b1e1cf96361f9"
                     "3ea6dc2f345194e7b30f964c79f9e61d");
    KCHECK(aes_key_unwrap(kek, wrapped, 40, back));
    KCHECK(memcmp(back, plain, 32) == 0);

    /* A flipped bit or the wrong key is refused, and nothing leaks out. */
    wrapped[13] ^= 1;
    KCHECK(!aes_key_unwrap(kek, wrapped, 40, back));
    for (int i = 0; i < 32; i++)
        KCHECK_EQ(back[i], 0);
    wrapped[13] ^= 1;
    kek[0] ^= 0x80;
    KCHECK(!aes_key_unwrap(kek, wrapped, 40, back));
    KCHECK(!aes_key_unwrap(kek, wrapped, 20, back));
}
