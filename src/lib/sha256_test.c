/*
 * sha256_test.c - tests for lib/sha256.c, against published test vectors
 * (FIPS 180-4 examples, RFC 4231 for HMAC, RFC 7914 section 11 for PBKDF2).
 */
#include <stdint.h>
#include "lib/sha256.h"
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

KTEST(sha256_known_answers)
{
    uint8_t d[SHA256_SIZE];
    char h[2 * SHA256_SIZE + 1];

    sha256("abc", 3, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    sha256("", 0, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(two, strlen(two), d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    /* One million 'a', fed in odd-sized pieces (buffering across blocks). */
    struct sha256 s;
    sha256_init(&s);
    char a[999];
    memset(a, 'a', sizeof a);
    size_t left = 1000000;
    while (left > 0) {
        size_t n = left < sizeof a ? left : sizeof a;
        sha256_update(&s, a, n);
        left -= n;
    }
    sha256_final(&s, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

KTEST(hmac_sha256_rfc4231)
{
    uint8_t d[SHA256_SIZE];
    char h[2 * SHA256_SIZE + 1];

    uint8_t key1[20];
    memset(key1, 0x0b, sizeof key1);
    hmac_sha256(key1, sizeof key1, "Hi There", 8, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");

    hmac_sha256("Jefe", 4, "what do ya want for nothing?", 28, d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");

    /* A key longer than a block is hashed first. */
    uint8_t key6[131];
    memset(key6, 0xaa, sizeof key6);
    const char *m6 = "Test Using Larger Than Block-Size Key - Hash Key First";
    hmac_sha256(key6, sizeof key6, m6, strlen(m6), d);
    hex(d, sizeof d, h);
    KCHECK_STR_EQ(h, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

KTEST(pbkdf2_sha256_known_answers)
{
    uint8_t d[64];
    char h[2 * sizeof d + 1];

    pbkdf2_sha256("password", 8, "salt", 4, 1, d, 32);
    hex(d, 32, h);
    KCHECK_STR_EQ(h, "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");

    pbkdf2_sha256("password", 8, "salt", 4, 2, d, 32);
    hex(d, 32, h);
    KCHECK_STR_EQ(h, "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");

    pbkdf2_sha256("password", 8, "salt", 4, 4096, d, 32);
    hex(d, 32, h);
    KCHECK_STR_EQ(h, "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");

    /* RFC 7914: more than one block of output. */
    pbkdf2_sha256("passwd", 6, "salt", 4, 1, d, 64);
    hex(d, 64, h);
    KCHECK_STR_EQ(h, "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
                     "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");
}

KTEST(constant_time_equal_compares)
{
    KCHECK(constant_time_equal("abcd", "abcd", 4));
    KCHECK(!constant_time_equal("abcd", "abce", 4));
    KCHECK(!constant_time_equal("xbcd", "abcd", 4));
    KCHECK(constant_time_equal("", "", 0));
}
