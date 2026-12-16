/*
 * blake2b.c - BLAKE2b-512 (RFC 7693). See blake2b.h. Checked against the
 * RFC's and b2sum's answers (blake2b_test.c).
 *
 * BLAKE2b keeps eight 64-bit words of state and mixes each 128-byte block
 * into them in 12 rounds of the "G" function (additions, XORs and
 * rotations only - no tables, so nothing depends on the data's timing).
 * The last block is marked by inverting one word (f0); the byte counter
 * t goes into the mix too, so the same block at another place in the file
 * gives a different result.
 */
#include "lib/blake2b.h"
#include "lib/string.h"

static const uint64_t IV[8] = {
    0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull,
    0xa54ff53a5f1d36f1ull, 0x510e527fade682d1ull, 0x9b05688c2b3e6c1full,
    0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull,
};

/* Which message words each round feeds to G (RFC 7693, section 2.7). */
static const uint8_t SIGMA[12][16] = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
    { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
    { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
    { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
    { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
    { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
    { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
    { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
    { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
};

static inline uint64_t rotr64(uint64_t x, unsigned n)
{
    return (x >> n) | (x << (64 - n));
}

static inline uint64_t load64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

#define G(a, b, c, d, x, y)                     \
    do {                                        \
        v[a] = v[a] + v[b] + (x);               \
        v[d] = rotr64(v[d] ^ v[a], 32);         \
        v[c] = v[c] + v[d];                     \
        v[b] = rotr64(v[b] ^ v[c], 24);         \
        v[a] = v[a] + v[b] + (y);               \
        v[d] = rotr64(v[d] ^ v[a], 16);         \
        v[c] = v[c] + v[d];                     \
        v[b] = rotr64(v[b] ^ v[c], 63);         \
    } while (0)

static void compress(struct blake2b *s, const uint8_t block[BLAKE2B_BLOCK], int last)
{
    uint64_t m[16], v[16];
    for (int i = 0; i < 16; i++)
        m[i] = load64(block + 8 * i);
    for (int i = 0; i < 8; i++) {
        v[i] = s->h[i];
        v[i + 8] = IV[i];
    }
    v[12] ^= s->t[0];
    v[13] ^= s->t[1];
    if (last)
        v[14] = ~v[14];
    for (int r = 0; r < 12; r++) {
        const uint8_t *z = SIGMA[r];
        G(0, 4, 8, 12, m[z[0]], m[z[1]]);
        G(1, 5, 9, 13, m[z[2]], m[z[3]]);
        G(2, 6, 10, 14, m[z[4]], m[z[5]]);
        G(3, 7, 11, 15, m[z[6]], m[z[7]]);
        G(0, 5, 10, 15, m[z[8]], m[z[9]]);
        G(1, 6, 11, 12, m[z[10]], m[z[11]]);
        G(2, 7, 8, 13, m[z[12]], m[z[13]]);
        G(3, 4, 9, 14, m[z[14]], m[z[15]]);
    }
    for (int i = 0; i < 8; i++)
        s->h[i] ^= v[i] ^ v[i + 8];
    /* The block and the working state are secrets when the data is (the
     * random generator hashes its key into its pool, lib/random.c): wiped
     * through volatile, so the compiler can't drop it as dead (G8c). This
     * file is in the boot fuzzer too, so no secure_zero from sha256.c. */
    volatile uint64_t *wipe_m = m, *wipe_v = v;
    for (int i = 0; i < 16; i++)
        wipe_m[i] = wipe_v[i] = 0;
}

static void count(struct blake2b *s, size_t n)
{
    s->t[0] += n;
    if (s->t[0] < n)
        s->t[1]++;
}

void blake2b_init(struct blake2b *s)
{
    memset(s, 0, sizeof *s);
    for (int i = 0; i < 8; i++)
        s->h[i] = IV[i];
    /* Parameter block: 64-byte digest, no key, fanout 1, depth 1. */
    s->h[0] ^= 0x01010000ull ^ BLAKE2B_SIZE;
}

void blake2b_update(struct blake2b *s, const void *data, size_t size)
{
    const uint8_t *p = data;
    while (size > 0) {
        /* A full buffer is compressed only when more data follows: the
         * LAST block must be compressed by blake2b_final, marked last. */
        if (s->used == BLAKE2B_BLOCK) {
            count(s, BLAKE2B_BLOCK);
            compress(s, s->buffer, 0);
            s->used = 0;
        }
        if (s->used == 0) {
            while (size > BLAKE2B_BLOCK) {      /* whole blocks, straight from the data */
                count(s, BLAKE2B_BLOCK);
                compress(s, p, 0);
                p += BLAKE2B_BLOCK;
                size -= BLAKE2B_BLOCK;
            }
        }
        size_t n = BLAKE2B_BLOCK - s->used;
        if (n > size)
            n = size;
        memcpy(s->buffer + s->used, p, n);
        s->used += n;
        p += n;
        size -= n;
    }
}

void blake2b_final(struct blake2b *s, uint8_t out[BLAKE2B_SIZE])
{
    count(s, s->used);
    memset(s->buffer + s->used, 0, BLAKE2B_BLOCK - s->used);
    compress(s, s->buffer, 1);
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            out[8 * i + j] = (uint8_t)(s->h[i] >> (8 * j));
    memset(s, 0, sizeof *s);
}

void blake2b(const void *data, size_t size, uint8_t out[BLAKE2B_SIZE])
{
    struct blake2b s;
    blake2b_init(&s);
    blake2b_update(&s, data, size);
    blake2b_final(&s, out);
}
