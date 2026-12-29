/*
 * sha256_test.c - tests for lib/sha256.c, against published test vectors
 * (FIPS 180-4 examples, RFC 4231 for HMAC, RFC 7914 section 11 for PBKDF2).
 */
#include <stdint.h>
#include "lib/sha256.h"
#include "lib/crc32.h"
#include "lib/string.h"
#include "test/ktest.h"
#include "mm/vmm.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"
#include "lib/sha1.h"
#include "lib/errno.h"
#include "arch/x86_64/cpu.h"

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

    KCHECK_EQ(pbkdf2_sha256("password", 8, "salt", 4, 1, d, 32), 0);
    hex(d, 32, h);
    KCHECK_STR_EQ(h, "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");

    KCHECK_EQ(pbkdf2_sha256("password", 8, "salt", 4, 2, d, 32), 0);
    hex(d, 32, h);
    KCHECK_STR_EQ(h, "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");

    KCHECK_EQ(pbkdf2_sha256("password", 8, "salt", 4, 4096, d, 32), 0);
    hex(d, 32, h);
    KCHECK_STR_EQ(h, "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");

    /* RFC 7914: more than one block of output. */
    KCHECK_EQ(pbkdf2_sha256("passwd", 6, "salt", 4, 1, d, 64), 0);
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

/*
 * secure_zero (K588): every byte of the range and none outside it, for
 * odd sizes and alignments - and about as fast as memset. It was a
 * volatile byte loop, one store per byte: some 12 times memset's time
 * (256 KiB: 1,182 us against 101 us under QEMU), and the page cache wipes
 * every page of a file whose cache goes (a program's own image, each
 * time it ends). "Within four times memset" fails the old loop by far and
 * leaves room for an emulator's noise.
 */
KTEST(secure_zero_clears_exactly_its_range_about_as_fast_as_memset)
{
    static uint8_t buffer[64 + 32];
    static const size_t sizes[] = { 0, 1, 7, 8, 15, 16, 33, 63, 64 };
    for (size_t a = 0; a < 16; a++) {
        for (size_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
            memset(buffer, 0xA5, sizeof buffer);
            secure_zero(buffer + 8 + a, sizes[k]);
            bool right = true;
            for (size_t i = 0; i < sizeof buffer; i++) {
                bool inside = i >= 8 + a && i < 8 + a + sizes[k];
                right &= buffer[i] == (inside ? 0 : 0xA5);
            }
            KCHECK(right);
        }
    }

    enum { PAGES = 64 };
    uint8_t *big = vmm_alloc(PAGES, VMM_WRITE);
    KCHECK(big != NULL);
    if (big == NULL)
        return;
    uint64_t best_memset = UINT64_MAX, best_secure = UINT64_MAX;
    for (int round = 0; round < 3; round++) {
        uint64_t t0 = timer_uptime_ns();
        memset(big, 0x5A, PAGES * PAGE_SIZE);
        uint64_t t1 = timer_uptime_ns();
        secure_zero(big, PAGES * PAGE_SIZE);
        uint64_t t2 = timer_uptime_ns();
        best_memset = t1 - t0 < best_memset ? t1 - t0 : best_memset;
        best_secure = t2 - t1 < best_secure ? t2 - t1 : best_secure;
    }
    bool zero = true;
    for (size_t i = 0; i < PAGES * PAGE_SIZE; i++)
        zero &= big[i] == 0;
    vmm_free(big, PAGES);
    kprintf("(256 KiB: memset %lu us, secure_zero %lu us) ", best_memset / 1000,
            best_secure / 1000);
    KCHECK(zero);
    KCHECK(best_secure <= 4 * best_memset + 50000);   /* + 50 us: timer grain */
}

/* The padding's edges: 55 bytes (the length still fits the block), 56
 * (it does not), 63 and 64 (a whole block, padding in a block of its own).
 * Expected values from an independent implementation (Python hashlib). */
KTEST(sha256_padding_edges)
{
    static const char *want[4] = {
        "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318",
        "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a",
        "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34",
        "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb",
    };
    static const size_t sizes[4] = { 55, 56, 63, 64 };
    char a[64];
    memset(a, 'a', sizeof a);
    uint8_t d[SHA256_SIZE];
    char h[2 * SHA256_SIZE + 1];
    for (int i = 0; i < 4; i++) {
        sha256(a, sizes[i], d);
        hex(d, sizeof d, h);
        KCHECK_STR_EQ(h, want[i]);
    }
}

/* CRC-32C's published check value (iSCSI, RFC 3720 B.4's polynomial):
 * "123456789" gives 0xE3069283. */
KTEST(crc32c_check_value)
{
    KCHECK_EQ(~crc32c_raw(~0u, "123456789", 9), 0xE3069283u);
}

/* K887: PBKDF2 (both hashes) refuses 0 iterations, and an output so long
 * its 32-bit block counter would wrap (more than 2^32 - 1 blocks) - with
 * nothing written. The longest allowed output is not refused up front
 * (only checked by its size: it is never actually derived here). */
KTEST(pbkdf2_refuses_zero_iterations_and_a_wrapping_block_counter)
{
    uint8_t d[32];
    memset(d, 0xA5, sizeof d);
    KCHECK_EQ(pbkdf2_sha256("password", 8, "salt", 4, 0, d, sizeof d), -EINVAL);
    KCHECK_EQ(pbkdf2_sha1("password", 8, "salt", 4, 0, d, 20), -EINVAL);
    KCHECK_EQ(pbkdf2_sha256("password", 8, "salt", 4, 1, d, 0xFFFFFFFFull * 32 + 1), -EINVAL);
    KCHECK_EQ(pbkdf2_sha1("password", 8, "salt", 4, 1, d, 0xFFFFFFFFull * 20 + 1), -EINVAL);
    KCHECK_EQ(pbkdf2_sha256("password", 8, "salt", 4, 1, d, SIZE_MAX), -EINVAL);
    for (size_t i = 0; i < sizeof d; i++)
        KCHECK_EQ(d[i], 0xA5);
    /* One iteration is fine. */
    KCHECK_EQ(pbkdf2_sha256("password", 8, "salt", 4, 1, d, sizeof d), 0);
}

/*
 * K887: what a hash leaves on the stack. After sha256() returns, the dead
 * frames below the caller (sha256_final's, sha256_update's, compress's)
 * must not hold compress's working variables a..h - scalars the compiler
 * keeps in registers and spills where no named buffer's wipe reaches;
 * secure_stack_scrub wipes them. For a one-block message (here "abc")
 * they are known: the digest's words less the initial hash values (FIPS
 * 180-4 6.2.2 step 4). Interrupts are off, so nothing else writes there
 * between the call and the look. Words of 0 are not looked for.
 * Compiler-dependent: today's build keeps the working variables in
 * registers, so this passes with the scrub taken out too (checked,
 * December 2026); it guards a build that spills them. The scrub itself
 * is proven by secure_stack_scrub_wipes_the_dead_frames_below.
 */
static const uint32_t sha256_initial[8] = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
};

__attribute__((noinline)) static unsigned sha256_leftovers(const uint32_t secret[8])
{
    uint8_t digest[SHA256_SIZE];
    uint64_t flags = irq_save();
    sha256("abc", 3, digest);
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    unsigned found = 0;
    const volatile uint32_t *dead = (const volatile uint32_t *)(rsp - 2048);
    for (size_t i = 0; i < 2048 / 4; i++)
        for (int k = 0; k < 8; k++)
            found += secret[k] != 0 && dead[i] == secret[k];
    irq_restore(flags);
    secure_zero(digest, sizeof digest);
    return found;
}

KTEST(sha256_leaves_no_working_variables_on_the_stack)
{
    /* SHA-256("abc") from FIPS 180-4's example, not computed here: a hash
     * run with interrupts on can have its registers saved by an interrupt
     * handler deeper than any scrub reaches - a false find, seen once on
     * one CPU (the scrub covers what the hash itself spilled; interrupt
     * frames are the limit recorded in PLAN.md K887). */
    static const uint32_t abc[8] = {
        0xba7816bf, 0x8f01cfea, 0x414140de, 0x5dae2223,
        0xb00361a3, 0x96177a9c, 0xb410ff61, 0xf20015ad,
    };
    uint32_t working[8];
    for (int k = 0; k < 8; k++)
        working[k] = abc[k] - sha256_initial[k];
    KCHECK_EQ(sha256_leftovers(working), 0);
}

/* The scrub itself: a function's secret locals, dead once it returned,
 * are gone after secure_stack_scrub and found without it. */
__attribute__((noinline)) static void leave_a_secret(uint64_t secret)
{
    volatile uint64_t local[64];
    for (size_t i = 0; i < 64; i++)
        local[i] = secret ^ i;
    __asm__ volatile ("" : : "r"(local) : "memory");
}

__attribute__((noinline)) static unsigned secret_left(uint64_t secret, bool scrub)
{
    uint64_t flags = irq_save();
    leave_a_secret(secret);
    if (scrub)
        secure_stack_scrub(1024);
    uint64_t rsp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(rsp));
    unsigned found = 0;
    const volatile uint64_t *dead = (const volatile uint64_t *)(rsp - 2048);
    for (size_t i = 0; i < 2048 / 8; i++)
        found += (dead[i] ^ secret) < 64;
    irq_restore(flags);
    return found;
}

KTEST(secure_stack_scrub_wipes_the_dead_frames_below)
{
    KCHECK(secret_left(0x5ec2e75ec2e70000ull, false) > 0);  /* the test can see it */
    KCHECK_EQ(secret_left(0x5ec2e75ec2e70000ull, true), 0);
}
