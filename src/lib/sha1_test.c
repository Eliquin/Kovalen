/*
 * sha1_test.c - tests for lib/sha1.c and lib/aes.c against published
 * vectors: FIPS 180-4 (SHA-1), RFC 2202 (HMAC-SHA-1), RFC 6070
 * (PBKDF2-HMAC-SHA-1), FIPS 197 and SP 800-38A (AES-128) and RFC 3394
 * (key wrap).
 */
#include <stdint.h>
#include "lib/aes.h"
#include "lib/aes_xts.h"                /* aes_hardware_test_use */
#include "lib/klog.h"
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

    KCHECK_EQ(pbkdf2_sha1("password", 8, "salt", 4, 1, d, 20), 0);
    hex(d, 20, h);
    KCHECK_STR_EQ(h, "0c60c80f961f0e71f3a9b524af6012062fe037a6");

    KCHECK_EQ(pbkdf2_sha1("password", 8, "salt", 4, 2, d, 20), 0);
    hex(d, 20, h);
    KCHECK_STR_EQ(h, "ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957");

    KCHECK_EQ(pbkdf2_sha1("password", 8, "salt", 4, 4096, d, 20), 0);
    hex(d, 20, h);
    KCHECK_STR_EQ(h, "4b007901b765489abead49d926f721d065a429c1");

    /* More than one block of output. */
    const char *p = "passwordPASSWORDpassword";
    const char *s = "saltSALTsaltSALTsaltSALTsaltSALTsalt";
    KCHECK_EQ(pbkdf2_sha1(p, strlen(p), s, strlen(s), 4096, d, 25), 0);
    hex(d, 25, h);
    KCHECK_STR_EQ(h, "3d2eec4fe41c849b80c8d83662c0e44a8b291a964cf2f07038");
}

/* FIPS 197 appendices B and C.1, SP 800-38A F.1.1 (ECB): encrypt, and
 * decrypt back. */
static void aes128_known_answers(struct ktest_context *ktest_ctx)
{
    static const char *const vectors[][3] = {       /* key, plain, cipher */
        { "000102030405060708090a0b0c0d0e0f", "00112233445566778899aabbccddeeff",
          "69c4e0d86a7b0430d8cdb78070b4c55a" },
        { "2b7e151628aed2a6abf7158809cf4f3c", "3243f6a8885a308d313198a2e0370734",
          "3925841d02dc09fbdc118597196a0b32" },
        { "2b7e151628aed2a6abf7158809cf4f3c", "6bc1bee22e409f96e93d7e117393172a",
          "3ad77bb40d7a3660a89ecaf32466ef97" },
        { "2b7e151628aed2a6abf7158809cf4f3c", "ae2d8a571e03ac9c9eb76fac45af8e51",
          "f5d3d58503b9699de785895a96fdbaaf" },
        { "2b7e151628aed2a6abf7158809cf4f3c", "30c81c46a35ce411e5fbc1191a0a52ef",
          "43b1cd7f598ece23881b00e3ed030688" },
        { "2b7e151628aed2a6abf7158809cf4f3c", "f69f2445df4f9b17ad2b417be66c3710",
          "7b0c785e27e8ad3f8223207104725dd4" },
    };
    uint8_t key[16], in[16], out[16], back[16];
    char h[33];
    struct aes128 aes;
    for (size_t v = 0; v < sizeof vectors / sizeof vectors[0]; v++) {
        unhex(vectors[v][0], key);
        unhex(vectors[v][1], in);
        aes128_init(&aes, key);
        aes128_encrypt(&aes, in, out);
        hex(out, 16, h);
        KCHECK_STR_EQ(h, vectors[v][2]);
        aes128_decrypt(&aes, out, back);
        KCHECK(memcmp(back, in, 16) == 0);
    }
    /* In place, as CCMP and the key wrap use it. */
    aes128_encrypt(&aes, in, in);
    KCHECK(memcmp(in, out, 16) == 0);
}

static void key_wrap_known_answers(struct ktest_context *ktest_ctx)
{
    uint8_t kek[16], plain[32], wrapped[40], back[32];
    char h[81];

    /* RFC 3394 section 4.1 (its one vector with a 128-bit KEK). */
    unhex("000102030405060708090a0b0c0d0e0f", kek);
    unhex("00112233445566778899aabbccddeeff", plain);
    KCHECK(aes_key_wrap(kek, plain, 16, wrapped));
    hex(wrapped, 24, h);
    KCHECK_STR_EQ(h, "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5");
    KCHECK(aes_key_unwrap(kek, wrapped, 24, back));
    KCHECK(memcmp(back, plain, 16) == 0);

    /* The key data of RFC 3394 4.4 (192 bits) and 4.6 (256 bits, the size
     * of a WPA2 GTK plus padding) under the 128-bit KEK of 4.1; answers
     * computed with an independent implementation. */
    unhex("00112233445566778899aabbccddeeff0001020304050607", plain);
    KCHECK(aes_key_wrap(kek, plain, 24, wrapped));
    hex(wrapped, 32, h);
    KCHECK_STR_EQ(h, "889671106535a9f86d9f9a262f674569efa38d7535aac77527cab92855bddd6e");
    KCHECK(aes_key_unwrap(kek, wrapped, 32, back));
    KCHECK(memcmp(back, plain, 24) == 0);

    unhex("00112233445566778899aabbccddeeff000102030405060708090a0b0c0d0e0f", plain);
    KCHECK(aes_key_wrap(kek, plain, 32, wrapped));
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

/* G8c: sizes the key wrap can't do are refused, nothing written: before,
 * a size not a multiple of 8 lost its last bytes without a word. */
KTEST(aes_key_wrap_refuses_bad_sizes)
{
    uint8_t kek[16] = { 7 }, plain[48] = { 1 }, wrapped[64], out[64];
    memset(wrapped, 0xEE, sizeof wrapped);
    KCHECK(!aes_key_wrap(kek, plain, 0, wrapped));
    KCHECK(!aes_key_wrap(kek, plain, 8, wrapped));      /* under 16 */
    KCHECK(!aes_key_wrap(kek, plain, 20, wrapped));     /* not a multiple of 8 */
    KCHECK(!aes_key_wrap(kek, plain, AES_KEY_WRAP_MAX + 8, wrapped));
    for (size_t i = 0; i < sizeof wrapped; i++)
        KCHECK_EQ(wrapped[i], 0xEE);
    KCHECK(aes_key_wrap(kek, plain, 40, wrapped));
    memset(out, 0xEE, sizeof out);
    KCHECK(!aes_key_unwrap(kek, wrapped, 47, out));
    KCHECK(!aes_key_unwrap(kek, wrapped, 16, out));
    KCHECK(!aes_key_unwrap(kek, wrapped, AES_KEY_WRAP_MAX + 16, out));
    for (size_t i = 0; i < sizeof out; i++)
        KCHECK_EQ(out[i], 0xEE);
    KCHECK(aes_key_unwrap(kek, wrapped, 48, out));
    KCHECK(memcmp(out, plain, 40) == 0);
}

/* Each in software (the bitsliced S-box), then with AES-NI if the
 * processor has it (K156). */
KTEST(aes128_fips197)
{
    bool was = aes_hardware_test_use(false);
    aes128_known_answers(ktest_ctx);
    aes_hardware_test_use(true);
    if (aes_hardware())
        aes128_known_answers(ktest_ctx);
    else
        klog_info("aes128 test: this processor has no AES-NI; software only");
    aes_hardware_test_use(was);
}

KTEST(aes_key_wrap_rfc3394)
{
    bool was = aes_hardware_test_use(false);
    key_wrap_known_answers(ktest_ctx);
    aes_hardware_test_use(true);
    if (aes_hardware())
        key_wrap_known_answers(ktest_ctx);
    aes_hardware_test_use(was);
}

/* Keys and blocks of many kinds give the same bytes in software and with
 * AES-NI, both ways, from one key schedule (aes128_init makes AES-NI's
 * decryption keys whichever is in use). */
KTEST(aes128_software_and_aes_ni_agree)
{
    bool was = aes_hardware_test_use(false);
    uint8_t key[16], block[16], sw[16], hw[16], back[16];
    struct aes128 aes;
    bool same = true, returns = true;
    uint32_t x = 0x12345678;
    for (int round = 0; round < 64; round++) {
        for (int i = 0; i < 16; i++) {
            x = x * 1103515245u + 12345u;
            key[i] = (uint8_t)(x >> 16);
            x = x * 1103515245u + 12345u;
            block[i] = (uint8_t)(x >> 16);
        }
        if (round == 0)
            memset(key, 0, sizeof key);
        if (round == 1)
            memset(block, 0xff, sizeof block);
        aes_hardware_test_use(false);
        aes128_init(&aes, key);
        aes128_encrypt(&aes, block, sw);
        aes128_decrypt(&aes, sw, back);
        returns = returns && memcmp(back, block, 16) == 0;
        aes_hardware_test_use(true);
        if (!aes_hardware())
            continue;
        aes128_encrypt(&aes, block, hw);
        aes128_decrypt(&aes, hw, back);
        same = same && memcmp(sw, hw, 16) == 0;
        returns = returns && memcmp(back, block, 16) == 0;
    }
    aes_hardware_test_use(was);
    KCHECK(same);
    KCHECK(returns);
}

/* A run (CCMP's frame at a time) makes the same key schedule and blocks
 * as the plain functions: AES-NI's aeskeygenassist/aesimc schedule
 * against the bitsliced one, for many keys. */
KTEST(aes128_run_matches_the_plain_functions)
{
    bool was = aes_hardware_test_use(true);
    uint8_t key[16], block[16], plain_out[16], run_out[16];
    struct aes128 plain, ran;
    bool keys_same = true, blocks_same = true;
    uint32_t x = 0x9e3779b9;
    for (int round = 0; round < 64; round++) {
        for (int i = 0; i < 16; i++) {
            x = x * 1103515245u + 12345u;
            key[i] = (uint8_t)(x >> 16);
            x = x * 1103515245u + 12345u;
            block[i] = (uint8_t)(x >> 16);
        }
        if (round == 0)
            memset(key, 0xff, sizeof key);
        aes128_init(&plain, key);
        aes128_encrypt(&plain, block, plain_out);
        struct aes128_run run;
        aes128_run_begin(&run);
        aes128_run_init(&run, &ran, key);
        aes128_run_encrypt(&run, &ran, block, run_out);
        aes128_run_end(&run);
        keys_same = keys_same && memcmp(&plain, &ran, sizeof plain) == 0;
        blocks_same = blocks_same && memcmp(plain_out, run_out, 16) == 0;
    }
    aes_hardware_test_use(was);
    KCHECK(keys_same);
    KCHECK(blocks_same);
}
