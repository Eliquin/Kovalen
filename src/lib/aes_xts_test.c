/*
 * aes_xts_test.c - AES-256 and AES-256-XTS against published vectors:
 * FIPS 197 appendix C.3 (AES-256), IEEE 1619-2007 vector 10 (XTS-AES-256,
 * a 512-byte sector numbered 0xff, as Linux's crypto/testmgr.h carries
 * it), and two more sectors computed with OpenSSL (a sector number past
 * 2^32 and two sectors in one call, checked by their SHA-256). Each runs
 * in software and, when the processor has AES-NI, with it too.
 *
 * K887: IEEE 1619-2007 Annex B vectors 11-14 too (the same key and text
 * as vector 10; data unit numbers 0xffff, 0xffffff, 0xffffffff and
 * 0xffffffffff: the tweak's higher bytes). Their ciphertexts are checked
 * by their first 16 bytes and their SHA-256, taken from Botan's copy of
 * the standard's vectors (src/tests/data/modes/xts.vec, "IEEE 1619-2007
 * VECTOR 11".."14") and cross-checked with OpenSSL 3.0's AES-256-XTS. Key
 * halves that are equal are refused (IEEE 1619 5.1).
 *
 * G8c: the shared bitsliced S-box checked for all 256 bytes against the
 * S-box computed from its definition, in groups of every size; the
 * software path's four-blocks-at-once against block-by-block AES for
 * units of 1 to 9 blocks; and every size XTS must refuse.
 */
#include "test/ktest.h"
#include "lib/aes_xts.h"
#include "lib/aes.h"
#include "lib/errno.h"
#include "lib/sha256.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "mm/kheap.h"
#include "drivers/timer.h"
#include "sched/thread.h"

static const uint8_t vector10_key[64] = {
    0x27, 0x18, 0x28, 0x18, 0x28, 0x45, 0x90, 0x45, 0x23, 0x53, 0x60, 0x28,
    0x74, 0x71, 0x35, 0x26, 0x62, 0x49, 0x77, 0x57, 0x24, 0x70, 0x93, 0x69,
    0x99, 0x59, 0x57, 0x49, 0x66, 0x96, 0x76, 0x27, 0x31, 0x41, 0x59, 0x26,
    0x53, 0x58, 0x97, 0x93, 0x23, 0x84, 0x62, 0x64, 0x33, 0x83, 0x27, 0x95,
    0x02, 0x88, 0x41, 0x97, 0x16, 0x93, 0x99, 0x37, 0x51, 0x05, 0x82, 0x09,
    0x74, 0x94, 0x45, 0x92,
};
static const uint8_t vector10_cipher[512] = {
    0x1c, 0x3b, 0x3a, 0x10, 0x2f, 0x77, 0x03, 0x86, 0xe4, 0x83, 0x6c, 0x99,
    0xe3, 0x70, 0xcf, 0x9b, 0xea, 0x00, 0x80, 0x3f, 0x5e, 0x48, 0x23, 0x57,
    0xa4, 0xae, 0x12, 0xd4, 0x14, 0xa3, 0xe6, 0x3b, 0x5d, 0x31, 0xe2, 0x76,
    0xf8, 0xfe, 0x4a, 0x8d, 0x66, 0xb3, 0x17, 0xf9, 0xac, 0x68, 0x3f, 0x44,
    0x68, 0x0a, 0x86, 0xac, 0x35, 0xad, 0xfc, 0x33, 0x45, 0xbe, 0xfe, 0xcb,
    0x4b, 0xb1, 0x88, 0xfd, 0x57, 0x76, 0x92, 0x6c, 0x49, 0xa3, 0x09, 0x5e,
    0xb1, 0x08, 0xfd, 0x10, 0x98, 0xba, 0xec, 0x70, 0xaa, 0xa6, 0x69, 0x99,
    0xa7, 0x2a, 0x82, 0xf2, 0x7d, 0x84, 0x8b, 0x21, 0xd4, 0xa7, 0x41, 0xb0,
    0xc5, 0xcd, 0x4d, 0x5f, 0xff, 0x9d, 0xac, 0x89, 0xae, 0xba, 0x12, 0x29,
    0x61, 0xd0, 0x3a, 0x75, 0x71, 0x23, 0xe9, 0x87, 0x0f, 0x8a, 0xcf, 0x10,
    0x00, 0x02, 0x08, 0x87, 0x89, 0x14, 0x29, 0xca, 0x2a, 0x3e, 0x7a, 0x7d,
    0x7d, 0xf7, 0xb1, 0x03, 0x55, 0x16, 0x5c, 0x8b, 0x9a, 0x6d, 0x0a, 0x7d,
    0xe8, 0xb0, 0x62, 0xc4, 0x50, 0x0d, 0xc4, 0xcd, 0x12, 0x0c, 0x0f, 0x74,
    0x18, 0xda, 0xe3, 0xd0, 0xb5, 0x78, 0x1c, 0x34, 0x80, 0x3f, 0xa7, 0x54,
    0x21, 0xc7, 0x90, 0xdf, 0xe1, 0xde, 0x18, 0x34, 0xf2, 0x80, 0xd7, 0x66,
    0x7b, 0x32, 0x7f, 0x6c, 0x8c, 0xd7, 0x55, 0x7e, 0x12, 0xac, 0x3a, 0x0f,
    0x93, 0xec, 0x05, 0xc5, 0x2e, 0x04, 0x93, 0xef, 0x31, 0xa1, 0x2d, 0x3d,
    0x92, 0x60, 0xf7, 0x9a, 0x28, 0x9d, 0x6a, 0x37, 0x9b, 0xc7, 0x0c, 0x50,
    0x84, 0x14, 0x73, 0xd1, 0xa8, 0xcc, 0x81, 0xec, 0x58, 0x3e, 0x96, 0x45,
    0xe0, 0x7b, 0x8d, 0x96, 0x70, 0x65, 0x5b, 0xa5, 0xbb, 0xcf, 0xec, 0xc6,
    0xdc, 0x39, 0x66, 0x38, 0x0a, 0xd8, 0xfe, 0xcb, 0x17, 0xb6, 0xba, 0x02,
    0x46, 0x9a, 0x02, 0x0a, 0x84, 0xe1, 0x8e, 0x8f, 0x84, 0x25, 0x20, 0x70,
    0xc1, 0x3e, 0x9f, 0x1f, 0x28, 0x9b, 0xe5, 0x4f, 0xbc, 0x48, 0x14, 0x57,
    0x77, 0x8f, 0x61, 0x60, 0x15, 0xe1, 0x32, 0x7a, 0x02, 0xb1, 0x40, 0xf1,
    0x50, 0x5e, 0xb3, 0x09, 0x32, 0x6d, 0x68, 0x37, 0x8f, 0x83, 0x74, 0x59,
    0x5c, 0x84, 0x9d, 0x84, 0xf4, 0xc3, 0x33, 0xec, 0x44, 0x23, 0x88, 0x51,
    0x43, 0xcb, 0x47, 0xbd, 0x71, 0xc5, 0xed, 0xae, 0x9b, 0xe6, 0x9a, 0x2f,
    0xfe, 0xce, 0xb1, 0xbe, 0xc9, 0xde, 0x24, 0x4f, 0xbe, 0x15, 0x99, 0x2b,
    0x11, 0xb7, 0x7c, 0x04, 0x0f, 0x12, 0xbd, 0x8f, 0x6a, 0x97, 0x5a, 0x44,
    0xa0, 0xf9, 0x0c, 0x29, 0xa9, 0xab, 0xc3, 0xd4, 0xd8, 0x93, 0x92, 0x72,
    0x84, 0xc5, 0x87, 0x54, 0xcc, 0xe2, 0x94, 0x52, 0x9f, 0x86, 0x14, 0xdc,
    0xd2, 0xab, 0xa9, 0x91, 0x92, 0x5f, 0xed, 0xc4, 0xae, 0x74, 0xff, 0xac,
    0x6e, 0x33, 0x3b, 0x93, 0xeb, 0x4a, 0xff, 0x04, 0x79, 0xda, 0x9a, 0x41,
    0x0e, 0x44, 0x50, 0xe0, 0xdd, 0x7a, 0xe4, 0xc6, 0xe2, 0x91, 0x09, 0x00,
    0x57, 0x5d, 0xa4, 0x01, 0xfc, 0x07, 0x05, 0x9f, 0x64, 0x5e, 0x8b, 0x7e,
    0x9b, 0xfd, 0xef, 0x33, 0x94, 0x30, 0x54, 0xff, 0x84, 0x01, 0x14, 0x93,
    0xc2, 0x7b, 0x34, 0x29, 0xea, 0xed, 0xb4, 0xed, 0x53, 0x76, 0x44, 0x1a,
    0x77, 0xed, 0x43, 0x85, 0x1a, 0xd7, 0x7f, 0x16, 0xf5, 0x41, 0xdf, 0xd2,
    0x69, 0xd5, 0x0d, 0x6a, 0x5f, 0x14, 0xfb, 0x0a, 0xab, 0x1c, 0xbb, 0x4c,
    0x15, 0x50, 0xbe, 0x97, 0xf7, 0xab, 0x40, 0x66, 0x19, 0x3c, 0x4c, 0xaa,
    0x77, 0x3d, 0xad, 0x38, 0x01, 0x4b, 0xd2, 0x09, 0x2f, 0xa7, 0x55, 0xc8,
    0x24, 0xbb, 0x5e, 0x54, 0xc4, 0xf3, 0x6f, 0xfd, 0xa9, 0xfc, 0xea, 0x70,
    0xb9, 0xc6, 0xe6, 0x93, 0xe1, 0x48, 0xc1, 0x51,
};

static void hex(const uint8_t *bytes, size_t n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[2 * n] = '\0';
}

/* Every aes_xts_ call of a test returned 0 (each test sets it first). */
static bool calls_ok;

/* IEEE 1619-2007 vectors 11-14 (see the top). */
static const struct {
    uint64_t unit;
    uint8_t  first[16];
    const char *sha256;
} ieee1619_11_to_14[] = {
    { 0xffffull, { 0x77, 0xa3, 0x12, 0x51, 0x61, 0x8a, 0x15, 0xe6, 0xb9, 0x2d, 0x1d, 0x66,
                   0xdf, 0xfe, 0x7b, 0x50 },
      "def4fad29e95dfe1a24b1ad4620f86d7be094cced5b19e0b121aa82d9e6baf98" },
    { 0xffffffull, { 0xe3, 0x87, 0xaa, 0xa5, 0x8b, 0xa4, 0x83, 0xaf, 0xa7, 0xe8, 0xeb, 0x46,
                     0x97, 0x78, 0x31, 0x7e },
      "8bf44861a081dd660d91ce615b5cdfb4d5df9d72c3025c12e67cc0ae097fa5d5" },
    { 0xffffffffull, { 0xbf, 0x53, 0xd2, 0xda, 0xde, 0x78, 0xe8, 0x22, 0xa4, 0xd9, 0x49, 0xa9,
                       0xbc, 0x67, 0x66, 0xb0 },
      "c706140a11affda7402234f5e6331eacbfeb687d8e80d83962691823bb3636f0" },
    { 0xffffffffffull, { 0x64, 0x49, 0x7e, 0x5a, 0x83, 0x1e, 0x4a, 0x93, 0x2c, 0x09, 0xbe, 0x3e,
                         0x53, 0x93, 0x37, 0x6d },
      "afba71abc4e95b186d89a63a5437c1bafcfd1a18ca273970c534aba4f8d05282" },
};

static void fips197_c3(struct ktest_context *ktest_ctx)
{
    uint8_t key[32], block[16], back[16];
    char h[33];
    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)i;
    for (int i = 0; i < 16; i++)
        block[i] = (uint8_t)(i * 0x11);
    struct aes256 aes;
    aes256_init(&aes, key);
    aes256_encrypt(&aes, block, block);
    hex(block, 16, h);
    KCHECK_STR_EQ(h, "8ea2b7ca516745bfeafc49904b496089");
    aes256_decrypt(&aes, block, back);
    hex(back, 16, h);
    KCHECK_STR_EQ(h, "00112233445566778899aabbccddeeff");
}

static void ieee1619_vector10(struct ktest_context *ktest_ctx)
{
    uint8_t *plain = kmalloc(512), *data = kmalloc(512);
    struct aes_xts *x = kmalloc(sizeof *x);
    if (plain == NULL || data == NULL || x == NULL) {
        kfree(plain);
        kfree(data);
        kfree(x);
        KCHECK(false);
    }
    for (int i = 0; i < 512; i++)
        plain[i] = (uint8_t)i;
    calls_ok = aes_xts_init(x, vector10_key) == 0 && calls_ok;
    calls_ok = aes_xts_encrypt(x, 0xff, 512, 1, plain, data) == 0 && calls_ok;
    bool encrypted = memcmp(data, vector10_cipher, 512) == 0;
    calls_ok = aes_xts_decrypt(x, 0xff, 512, 1, data, data) == 0 && calls_ok;
    bool decrypted = memcmp(data, plain, 512) == 0;
    aes_xts_wipe(x);
    kfree(x);
    kfree(plain);
    kfree(data);
    KCHECK(encrypted);
    KCHECK(decrypted);
}

static void ieee1619_vectors_11_to_14(struct ktest_context *ktest_ctx)
{
    uint8_t *plain = kmalloc(512), *data = kmalloc(512);
    struct aes_xts *x = kmalloc(sizeof *x);
    if (plain == NULL || data == NULL || x == NULL) {
        kfree(plain);
        kfree(data);
        kfree(x);
        KCHECK(false);
    }
    for (int i = 0; i < 512; i++)
        plain[i] = (uint8_t)i;
    calls_ok = aes_xts_init(x, vector10_key) == 0 && calls_ok;
    bool all_right = true;
    for (size_t v = 0; v < sizeof ieee1619_11_to_14 / sizeof ieee1619_11_to_14[0]; v++) {
        uint8_t digest[32];
        char text[65];
        calls_ok = aes_xts_encrypt(x, ieee1619_11_to_14[v].unit, 512, 1, plain, data) == 0 &&
                   calls_ok;
        sha256(data, 512, digest);
        hex(digest, 32, text);
        bool right = memcmp(data, ieee1619_11_to_14[v].first, 16) == 0 &&
                     strcmp(text, ieee1619_11_to_14[v].sha256) == 0;
        calls_ok = aes_xts_decrypt(x, ieee1619_11_to_14[v].unit, 512, 1, data, data) == 0 &&
                   calls_ok;
        right = right && memcmp(data, plain, 512) == 0;
        if (!right)
            klog_warn("aes_xts test: IEEE 1619 vector %zu is wrong", v + 11);
        all_right = all_right && right;
    }
    aes_xts_wipe(x);
    kfree(x);
    kfree(plain);
    kfree(data);
    KCHECK(all_right);
}

static void openssl_sectors(struct ktest_context *ktest_ctx)
{
    uint8_t key[64], digest[32];
    char first[65], second[65];
    for (int i = 0; i < 64; i++)
        key[i] = (uint8_t)i;
    uint8_t *plain = kmalloc(1024), *data = kmalloc(1024);
    struct aes_xts *x = kmalloc(sizeof *x);
    if (plain == NULL || data == NULL || x == NULL) {
        kfree(plain);
        kfree(data);
        kfree(x);
        KCHECK(false);
    }
    for (int i = 0; i < 512; i++)
        plain[i] = plain[512 + i] = (uint8_t)(i * 7 + 3);
    calls_ok = aes_xts_init(x, key) == 0 && calls_ok;
    calls_ok = aes_xts_encrypt(x, 0x123456789aull, 512, 1, plain, data) == 0 && calls_ok;
    sha256(data, 512, digest);
    hex(digest, 32, first);
    /* Sectors 6 and 7 in one call: the second is sector 7's alone. */
    calls_ok = aes_xts_encrypt(x, 6, 512, 2, plain, data) == 0 && calls_ok;
    sha256(data + 512, 512, digest);
    hex(digest, 32, second);
    bool differ = memcmp(data, data + 512, 512) != 0;   /* same text, other sector */
    calls_ok = aes_xts_decrypt(x, 6, 512, 2, data, data) == 0 && calls_ok;
    bool back = memcmp(data, plain, 1024) == 0;
    aes_xts_wipe(x);
    kfree(x);
    kfree(plain);
    kfree(data);
    KCHECK_STR_EQ(first, "dcf759787577b93004ec8237d6e08265315392c716f252f444440b2c9c20256a");
    KCHECK_STR_EQ(second, "424408aec9f60aa32b76304c785b6fa7b23d45d7a630267dfaaeeca951a7c0f1");
    KCHECK(differ);
    KCHECK(back);
}

KTEST(aes_xts_known_answers_in_software)
{
    calls_ok = true;
    bool was = aes_hardware_test_use(false);
    fips197_c3(ktest_ctx);
    if (!ktest_ctx->failed)
        ieee1619_vector10(ktest_ctx);
    if (!ktest_ctx->failed)
        ieee1619_vectors_11_to_14(ktest_ctx);
    if (!ktest_ctx->failed)
        openssl_sectors(ktest_ctx);
    aes_hardware_test_use(was);
    KCHECK(calls_ok);
}

KTEST(aes_xts_known_answers_with_aes_ni)
{
    calls_ok = true;
    bool was = aes_hardware_test_use(true);
    if (!aes_hardware()) {
        klog_info("aes_xts test: this processor has no AES-NI; software only");
        aes_hardware_test_use(was);
        return;
    }
    fips197_c3(ktest_ctx);
    if (!ktest_ctx->failed)
        ieee1619_vector10(ktest_ctx);
    if (!ktest_ctx->failed)
        ieee1619_vectors_11_to_14(ktest_ctx);
    if (!ktest_ctx->failed)
        openssl_sectors(ktest_ctx);
    aes_hardware_test_use(was);
    KCHECK(calls_ok);
}

/* Keys made in software, used with AES-NI and back: the same bytes. */
KTEST(aes_xts_software_and_aes_ni_agree)
{
    uint8_t key[64];
    for (int i = 0; i < 64; i++)
        key[i] = (uint8_t)(i * 13 + 5);
    uint8_t *plain = kmalloc(4096), *a = kmalloc(4096), *b = kmalloc(4096);
    struct aes_xts *x = kmalloc(sizeof *x);
    if (plain == NULL || a == NULL || b == NULL || x == NULL) {
        kfree(plain);
        kfree(a);
        kfree(b);
        kfree(x);
        KCHECK(false);
    }
    for (int i = 0; i < 4096; i++)
        plain[i] = (uint8_t)(i ^ (i >> 8));
    calls_ok = true;
    bool was = aes_hardware_test_use(false);
    calls_ok = aes_xts_init(x, key) == 0 && calls_ok;
    uint64_t start = timer_uptime_ms();
    for (int round = 0; round < 64; round++)
        calls_ok = aes_xts_encrypt(x, 1000, 512, 8, plain, a) == 0 && calls_ok;
    uint64_t software_ms = timer_uptime_ms() - start;
    bool same = true, back = true;
    aes_hardware_test_use(true);
    if (aes_hardware()) {
        start = timer_uptime_ms();
        for (int round = 0; round < 64; round++)
            calls_ok = aes_xts_encrypt(x, 1000, 512, 8, plain, b) == 0 && calls_ok;
        klog_info("aes_xts test: 256 KiB in %lu ms in software, %lu ms with AES-NI",
                  software_ms, timer_uptime_ms() - start);
        same = memcmp(a, b, 4096) == 0;
        calls_ok = aes_xts_decrypt(x, 1000, 512, 8, a, b) == 0 && calls_ok;
        back = memcmp(b, plain, 4096) == 0;
    } else {
        klog_info("aes_xts test: 256 KiB in %lu ms in software", software_ms);
    }
    aes_hardware_test_use(was);
    aes_xts_wipe(x);
    kfree(x);
    kfree(plain);
    kfree(a);
    kfree(b);
    KCHECK(calls_ok);
    KCHECK(same);
    KCHECK(back);
}

/* ---------------------------------------------------------------- G8c -- */

/* The S-box from its definition, the slow way: the inverse in GF(2^8) by
 * trying every byte, then the affine map. */
static uint8_t gf_mul_slow(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1)
            r ^= a;
        a = (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1b : 0));
        b >>= 1;
    }
    return r;
}

static uint8_t sbox_slow(uint8_t a)
{
    uint8_t inv = 0;
    for (int c = 1; c < 256 && a != 0; c++)
        if (gf_mul_slow(a, (uint8_t)c) == 1)
            inv = (uint8_t)c;
    uint8_t s = 0x63;
    for (int k = 0; k < 5; k++)
        s ^= (uint8_t)((inv << k) | (inv >> ((8 - k) & 7)));
    return s;
}

/* Every byte through the bitsliced S-box and back, in groups of every
 * size from 1 to the 64 lanes (so every lane, and every partial group of
 * 8, is used), against the definition. */
KTEST(aes_bitsliced_sbox_matches_its_definition)
{
    uint8_t table[256];
    for (int i = 0; i < 256; i++)
        table[i] = sbox_slow((uint8_t)i);
    /* Two published values (FIPS 197 figure 7), so the reference itself
     * is checked too. */
    KCHECK_EQ(table[0x00], 0x63);
    KCHECK_EQ(table[0x53], 0xed);
    bool forward = true, back = true;
    for (size_t n = 1; n <= AES_SBOX_LANES; n++) {
        for (size_t start = 0; start < 256; start += n) {
            uint8_t x[AES_SBOX_LANES], y[AES_SBOX_LANES];
            size_t count = 256 - start < n ? 256 - start : n;
            for (size_t i = 0; i < count; i++)
                x[i] = (uint8_t)(start + i);
            memcpy(y, x, count);
            aes_sbox_bitsliced(y, count, false);
            for (size_t i = 0; i < count; i++)
                forward = forward && y[i] == table[x[i]];
            aes_sbox_bitsliced(y, count, true);
            back = back && memcmp(x, y, count) == 0;
        }
    }
    KCHECK(forward);
    KCHECK(back);
}

/* XTS in software runs four blocks at a time: for units of 1 to 9
 * blocks (the last group full or not) it must give what XTS computed
 * block by block with aes256_encrypt gives (IEEE 1619 5.3.1). */
KTEST(aes_xts_four_blocks_at_once_matches_one_at_a_time)
{
    bool was = aes_hardware_test_use(false);
    uint8_t key[64];
    for (int i = 0; i < 64; i++)
        key[i] = (uint8_t)(i * 29 + 11);
    struct aes_xts *x = kmalloc(sizeof *x);
    uint8_t *plain = kmalloc(144), *fast = kmalloc(144), *slow = kmalloc(144);
    bool same = true, back = true;
    calls_ok = true;
    if (x != NULL && plain != NULL && fast != NULL && slow != NULL) {
        calls_ok = aes_xts_init(x, key) == 0 && calls_ok;
        for (size_t blocks = 1; blocks <= 9; blocks++) {
            size_t unit = blocks * 16;
            for (size_t i = 0; i < unit; i++)
                plain[i] = (uint8_t)(i * 7 + blocks);
            calls_ok = aes_xts_encrypt(x, 77 + blocks, unit, 1, plain, fast) == 0 && calls_ok;
            /* The reference: T = E2(n); C_j = E1(P_j ^ T) ^ T; T *= a. */
            uint8_t t[16] = { 0 };
            t[0] = (uint8_t)(77 + blocks);
            aes256_encrypt(&x->tweak, t, t);
            for (size_t j = 0; j < blocks; j++) {
                uint8_t b[16];
                for (int k = 0; k < 16; k++)
                    b[k] = plain[16 * j + (size_t)k] ^ t[k];
                aes256_encrypt(&x->data, b, b);
                for (int k = 0; k < 16; k++)
                    slow[16 * j + (size_t)k] = b[k] ^ t[k];
                uint8_t carry = 0;
                for (int k = 0; k < 16; k++) {
                    uint8_t next = t[k] >> 7;
                    t[k] = (uint8_t)((t[k] << 1) | carry);
                    carry = next;
                }
                if (carry)
                    t[0] ^= 0x87;
            }
            same = same && memcmp(fast, slow, unit) == 0;
            calls_ok = aes_xts_decrypt(x, 77 + blocks, unit, 1, fast, fast) == 0 && calls_ok;
            back = back && memcmp(fast, plain, unit) == 0;
        }
        aes_xts_wipe(x);
    }
    aes_hardware_test_use(was);
    bool allocated = x != NULL && plain != NULL && fast != NULL && slow != NULL;
    kfree(x);
    kfree(plain);
    kfree(fast);
    kfree(slow);
    KCHECK(allocated);
    KCHECK(calls_ok);
    KCHECK(same);
    KCHECK(back);
}

/* Sizes XTS can't do are refused with -EINVAL before a byte is written:
 * a unit not a multiple of 16 (before G8c its last 16-byte copy ran past
 * the unit), of 0 or over the limit, a count * unit that overflows, unit
 * numbers past 2^64, buffers overlapping in part. count 0 does nothing. */
KTEST(aes_xts_refuses_bad_sizes)
{
    uint8_t key[64] = { 1 };
    struct aes_xts *x = kmalloc(sizeof *x);
    uint8_t *buffer = kmalloc(2048);
    if (x == NULL || buffer == NULL) {
        kfree(x);
        kfree(buffer);
        KCHECK(false);
    }
    int init = aes_xts_init(x, key);
    memset(buffer, 0x5a, 2048);
    int bad_unit = aes_xts_encrypt(x, 0, 500, 1, buffer, buffer);
    int zero_unit = aes_xts_encrypt(x, 0, 0, 1, buffer, buffer);
    int huge_unit = aes_xts_decrypt(x, 0, AES_XTS_UNIT_MAX + 16, 1, buffer, buffer);
    int wraps = aes_xts_encrypt(x, 0, 512, SIZE_MAX / 512 + 1, buffer, buffer);
    int past_end = aes_xts_encrypt(x, UINT64_MAX, 512, 2, buffer, buffer);
    int overlap = aes_xts_encrypt(x, 0, 512, 2, buffer, buffer + 16);
    bool untouched = true;
    for (size_t i = 0; i < 2048; i++)
        untouched = untouched && buffer[i] == 0x5a;
    int nothing = aes_xts_encrypt(x, 0, 512, 0, buffer, buffer);
    int last = aes_xts_encrypt(x, UINT64_MAX, 512, 1, buffer, buffer + 1024);
    aes_xts_wipe(x);
    kfree(x);
    kfree(buffer);
    KCHECK_EQ(bad_unit, -EINVAL);
    KCHECK_EQ(zero_unit, -EINVAL);
    KCHECK_EQ(huge_unit, -EINVAL);
    KCHECK_EQ(wraps, -EINVAL);
    KCHECK_EQ(past_end, -EINVAL);
    KCHECK_EQ(overlap, -EINVAL);
    KCHECK(untouched);
    KCHECK_EQ(nothing, 0);
    KCHECK_EQ(last, 0);                 /* the very last unit number is fine */
    KCHECK_EQ(init, 0);
}

/* K887: software AES asked for by a test or benchmark is that thread's
 * choice alone: another thread meanwhile still gets AES-NI when the
 * processor has it. (Only telling on a processor with AES-NI: KVM, the
 * Legion, TEST_CPU=max; on QEMU's default one both are software.) */
static bool other_thread_hardware;
static int aes_choice_other(void *arg)
{
    (void)arg;
    other_thread_hardware = aes_hardware();
    return 0;
}

KTEST(aes_software_choice_is_the_calling_threads_own)
{
    bool was = aes_hardware_test_use(true);
    bool processor_has = aes_hardware();
    aes_hardware_test_use(false);
    KCHECK(!aes_hardware());
    other_thread_hardware = !processor_has;
    struct thread *t = thread_create("aes choice", aes_choice_other, NULL);
    KCHECK(t != NULL);
    if (t != NULL)
        thread_join(t);
    KCHECK_EQ(other_thread_hardware, processor_has);
    aes_hardware_test_use(was);
    KCHECK_EQ(aes_hardware(), was);
}

/* K887: IEEE 1619 5.1 - a key whose two halves are equal is refused, and
 * the context is wiped rather than left half made. */
KTEST(aes_xts_refuses_equal_key_halves)
{
    uint8_t key[AES_XTS_KEY];
    for (int i = 0; i < AES256_KEY; i++)
        key[i] = key[AES256_KEY + i] = (uint8_t)(i * 7 + 1);
    struct aes_xts *x = kmalloc(sizeof *x);
    KCHECK(x != NULL);
    memset(x, 0x5a, sizeof *x);
    int equal = aes_xts_init(x, key);
    bool wiped = true;
    for (size_t i = 0; i < sizeof *x; i++)
        wiped = wiped && ((const uint8_t *)x)[i] == 0;
    key[AES_XTS_KEY - 1] ^= 1;          /* one bit apart: fine */
    int differ = aes_xts_init(x, key);
    aes_xts_wipe(x);
    kfree(x);
    secure_zero(key, sizeof key);
    KCHECK_EQ(equal, -EINVAL);
    KCHECK(wiped);
    KCHECK_EQ(differ, 0);
}
