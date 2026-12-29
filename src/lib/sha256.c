/*
 * sha256.c - SHA-256 (FIPS 180-4), HMAC (RFC 2104), PBKDF2 (RFC 8018).
 * See sha256.h. Checked against the standards' test vectors
 * (sha256_test.c).
 */
#include "lib/sha256.h"
#include "lib/errno.h"

/* What sha*_final wipes below its frame: update()'s and compress()'s
 * frames, the message schedule and spills (checked with objdump). */
#define STACK_SCRUB_BYTES 1024
#include "lib/string.h"

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
    0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
    0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
    0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
    0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
    0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2,
};

static inline uint32_t rotr(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void compress(uint32_t state[8], const uint8_t block[SHA256_BLOCK])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)block[4 * i] << 24 | (uint32_t)block[4 * i + 1] << 16 |
               (uint32_t)block[4 * i + 2] << 8 | block[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) +
                      K[i] + w[i];
        uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    secure_zero(w, sizeof w);           /* the message schedule: key bytes */
}

void sha256_init(struct sha256 *s)
{
    static const uint32_t initial[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };
    memcpy(s->state, initial, sizeof initial);
    s->length = 0;
    s->used = 0;
}

void sha256_update(struct sha256 *s, const void *data, size_t size)
{
    const uint8_t *p = data;
    s->length += size;
    while (size > 0) {
        size_t n = SHA256_BLOCK - s->used;
        if (n > size)
            n = size;
        memcpy(s->buffer + s->used, p, n);
        s->used += n;
        p += n;
        size -= n;
        if (s->used == SHA256_BLOCK) {
            compress(s->state, s->buffer);
            s->used = 0;
        }
    }
}

void sha256_final(struct sha256 *s, uint8_t out[SHA256_SIZE])
{
    uint64_t bits = s->length * 8;
    uint8_t pad = 0x80;
    sha256_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->used != SHA256_BLOCK - 8)
        sha256_update(s, &zero, 1);
    uint8_t length[8];
    for (int i = 0; i < 8; i++)
        length[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(s, length, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s->state[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->state[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->state[i] >> 8);
        out[4 * i + 3] = (uint8_t)s->state[i];
    }
    secure_zero(s, sizeof *s);
    /* compress()'s working variables (a, b, ...) are scalars: what the
     * compiler spilled of them is in the dead frames below (K887). */
    secure_stack_scrub(STACK_SCRUB_BYTES);
}

void sha256(const void *data, size_t size, uint8_t out[SHA256_SIZE])
{
    struct sha256 s;
    sha256_init(&s);
    sha256_update(&s, data, size);
    sha256_final(&s, out);
}

/* HMAC with the inner and outer states prepared once: PBKDF2 reuses
 * them for every one of its iterations. */
struct hmac {
    struct sha256 inner, outer;
};

static void hmac_prepare(struct hmac *h, const void *key, size_t key_size)
{
    uint8_t k[SHA256_BLOCK] = { 0 };
    if (key_size > SHA256_BLOCK)
        sha256(key, key_size, k);
    else
        memcpy(k, key, key_size);
    uint8_t pad[SHA256_BLOCK];
    for (int i = 0; i < SHA256_BLOCK; i++)
        pad[i] = k[i] ^ 0x36;
    sha256_init(&h->inner);
    sha256_update(&h->inner, pad, SHA256_BLOCK);
    for (int i = 0; i < SHA256_BLOCK; i++)
        pad[i] = k[i] ^ 0x5c;
    sha256_init(&h->outer);
    sha256_update(&h->outer, pad, SHA256_BLOCK);
    secure_zero(k, sizeof k);
    secure_zero(pad, sizeof pad);
}

static void hmac_run(const struct hmac *h, const void *data, size_t size,
                     uint8_t out[SHA256_SIZE])
{
    struct sha256 s = h->inner;
    uint8_t inner[SHA256_SIZE];
    sha256_update(&s, data, size);
    sha256_final(&s, inner);
    s = h->outer;
    sha256_update(&s, inner, sizeof inner);
    sha256_final(&s, out);
    secure_zero(inner, sizeof inner);
}

void hmac_sha256(const void *key, size_t key_size, const void *data, size_t size,
                 uint8_t out[SHA256_SIZE])
{
    struct hmac h;
    hmac_prepare(&h, key, key_size);
    hmac_run(&h, data, size, out);
    secure_zero(&h, sizeof h);
}

int pbkdf2_sha256(const void *password, size_t password_size, const void *salt,
                   size_t salt_size, uint32_t iterations, uint8_t *out, size_t out_size)
{
    /* RFC 8018 5.2: at least one iteration (0 would hand out U1 as if
     * it were the slow key), and at most (2^32 - 1) blocks - the block
     * counter is 32 bits; past that it would wrap and repeat key bytes
     * (K887). Every caller bounds both today; this is the last guard. */
    if (iterations == 0 || out_size > 0xFFFFFFFFull * SHA256_SIZE)
        return -EINVAL;
    struct hmac h;
    hmac_prepare(&h, password, password_size);
    for (uint32_t block = 1; out_size > 0; block++) {
        /* U1 = HMAC(P, salt || block), Ui = HMAC(P, Ui-1), T = U1 ^ ... */
        struct sha256 s = h.inner;
        uint8_t count[4] = { (uint8_t)(block >> 24), (uint8_t)(block >> 16),
                             (uint8_t)(block >> 8), (uint8_t)block };
        uint8_t u[SHA256_SIZE], t[SHA256_SIZE], inner[SHA256_SIZE];
        sha256_update(&s, salt, salt_size);
        sha256_update(&s, count, 4);
        sha256_final(&s, inner);
        s = h.outer;
        sha256_update(&s, inner, sizeof inner);
        sha256_final(&s, u);
        memcpy(t, u, sizeof t);
        for (uint32_t i = 1; i < iterations; i++) {
            hmac_run(&h, u, sizeof u, u);
            for (int j = 0; j < SHA256_SIZE; j++)
                t[j] ^= u[j];
        }
        size_t n = out_size < SHA256_SIZE ? out_size : SHA256_SIZE;
        memcpy(out, t, n);
        out += n;
        out_size -= n;
        secure_zero(u, sizeof u);
        secure_zero(t, sizeof t);
        secure_zero(inner, sizeof inner);
    }
    secure_zero(&h, sizeof h);
    return 0;
}

bool constant_time_equal(const void *a, const void *b, size_t size)
{
    const volatile uint8_t *x = a, *y = b;
    uint8_t difference = 0;
    for (size_t i = 0; i < size; i++)
        difference |= x[i] ^ y[i];
    return difference == 0;
}

/*
 * memset, then an empty asm that the compiler must assume reads the
 * memory at p (the "memory" clobber): so the stores can't be dropped as
 * dead, as they could be before a free or the end of a buffer's life.
 * This is how explicit_bzero is built in the C libraries (glibc, the BSDs).
 * It used to be a volatile byte loop: correct, but one store per byte,
 * some 12 times memset's time (K588: 256 KiB took 1,182 us against 101 us
 * under QEMU) - and the page cache wipes every page of a file whose cache
 * goes, a program's own image each time it ends.
 */
void secure_zero(void *p, size_t size)
{
    if (size == 0)
        return;
    memset(p, 0, size);
    __asm__ __volatile__("" : : "r"(p) : "memory");
}

/*
 * Wipe the stack just below the caller's frame: where the functions it
 * called kept their locals. A compression function's working variables
 * (SHA's a..h) and the bitsliced S-box's intermediates are scalars: the
 * compiler keeps them in registers and spills some to the stack, where no
 * secure_zero of a named buffer reaches them (K887). This frame lies where
 * those frames were, so wiping its own top `size` bytes wipes theirs -
 * whatever the compiler chose to spill. (libsodium's sodium_stackzero
 * does the same.) noinline: it must have a frame of its own, at the
 * caller's depth (plus secure_stack_scrub's few words of return address
 * and saved registers, which are themselves overwritten by the call);
 * only `size` bytes are touched, so a deep stack is never walked past
 * its guard page.
 */
/* One frame of exactly N bytes of area, its top `size` wiped. A fixed
 * 2 KiB area for every request added that much stack depth to every
 * SHA final, on 16 KiB kernel stacks (review of K887): each request takes
 * the smallest of these that holds it, so the frame is the size it
 * wipes, rounded up to the next 512 bytes. */
#define SCRUB_FRAME(N)                                                       \
    __attribute__((noinline)) static void scrub_##N(size_t size)             \
    {                                                                        \
        uint8_t area[N];                                                     \
        secure_zero(area + sizeof area - size, size);                        \
    }
SCRUB_FRAME(512)
SCRUB_FRAME(1024)
SCRUB_FRAME(1536)
SCRUB_FRAME(2048)
_Static_assert(SECURE_STACK_SCRUB_MAX == 2048, "scrub_2048 is the largest frame");

__attribute__((noinline)) void secure_stack_scrub(size_t size)
{
    /* (This frame holds no area; the compiler tail-calls the chosen
     * scrub_N - checked with objdump, December 2026: frames of N + 16
     * bytes - so it lies where a one-frame scrub's would. A frame's size
     * shows only in rsp inside it, which a test can't see from outside,
     * hence no test of the depth itself.) */
    if (size > SECURE_STACK_SCRUB_MAX)
        size = SECURE_STACK_SCRUB_MAX;
    if (size <= 512)
        scrub_512(size);
    else if (size <= 1024)
        scrub_1024(size);
    else if (size <= 1536)
        scrub_1536(size);
    else
        scrub_2048(size);
}
