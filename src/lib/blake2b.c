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
#include <stdbool.h>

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

/* Little-endian loads (x86-64 is little-endian: one move each). */
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "blake2b.c assumes little-endian");

static inline uint64_t load64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

#define G(a, b, c, d, x, y)                     \
    do {                                        \
        a = a + b + (x);                        \
        d = rotr64(d ^ a, 32);                  \
        c = c + d;                              \
        b = rotr64(b ^ c, 24);                  \
        a = a + b + (y);                        \
        d = rotr64(d ^ a, 16);                  \
        c = c + d;                              \
        b = rotr64(b ^ c, 63);                  \
    } while (0)

/* One round with SIGMA's row r written out: every index a constant, so
 * the sixteen state words stay in registers and the message words are
 * read straight from m[] - about twice as fast as looking SIGMA up at
 * run time (measured: K621). */
#define ROUND(r)                                                            \
    do {                                                                    \
        G(v0, v4, v8,  v12, m[SIGMA[r][0]],  m[SIGMA[r][1]]);               \
        G(v1, v5, v9,  v13, m[SIGMA[r][2]],  m[SIGMA[r][3]]);               \
        G(v2, v6, v10, v14, m[SIGMA[r][4]],  m[SIGMA[r][5]]);               \
        G(v3, v7, v11, v15, m[SIGMA[r][6]],  m[SIGMA[r][7]]);               \
        G(v0, v5, v10, v15, m[SIGMA[r][8]],  m[SIGMA[r][9]]);               \
        G(v1, v6, v11, v12, m[SIGMA[r][10]], m[SIGMA[r][11]]);              \
        G(v2, v7, v8,  v13, m[SIGMA[r][12]], m[SIGMA[r][13]]);              \
        G(v3, v4, v9,  v14, m[SIGMA[r][14]], m[SIGMA[r][15]]);              \
    } while (0)

/* noinline: its frame must be where burn_stack's will be (below). */
static __attribute__((noinline)) void compress(struct blake2b *s,
                                               const uint8_t block[BLAKE2B_BLOCK], int last)
{
    uint64_t m[16];
    for (int i = 0; i < 16; i++)
        m[i] = load64(block + 8 * i);
    uint64_t v0 = s->h[0], v1 = s->h[1], v2 = s->h[2], v3 = s->h[3];
    uint64_t v4 = s->h[4], v5 = s->h[5], v6 = s->h[6], v7 = s->h[7];
    uint64_t v8 = IV[0], v9 = IV[1], v10 = IV[2], v11 = IV[3];
    uint64_t v12 = IV[4] ^ s->t[0], v13 = IV[5] ^ s->t[1];
    uint64_t v14 = last ? ~IV[6] : IV[6], v15 = IV[7];
    ROUND(0);
    ROUND(1);
    ROUND(2);
    ROUND(3);
    ROUND(4);
    ROUND(5);
    ROUND(6);
    ROUND(7);
    ROUND(8);
    ROUND(9);
    ROUND(10);
    ROUND(11);
    s->h[0] ^= v0 ^ v8;
    s->h[1] ^= v1 ^ v9;
    s->h[2] ^= v2 ^ v10;
    s->h[3] ^= v3 ^ v11;
    s->h[4] ^= v4 ^ v12;
    s->h[5] ^= v5 ^ v13;
    s->h[6] ^= v6 ^ v14;
    s->h[7] ^= v7 ^ v15;
}

/*
 * The block and the working state are secrets when the data is (the
 * random generator hashes its key into its pool, lib/random.c), and
 * compress leaves them on the stack: the message words, and whatever of
 * v0-v15 the compiler spilled. So after compressing, blake2b_update and
 * blake2b_final call this from the same frame that called compress: its
 * frame lies where compress's was and is larger (compress needs about
 * 300 bytes), and it zeroes all of it through volatile, so the compiler
 * can't drop the stores (G8c; this also covers spills the old code's
 * wipe of m[] and v[] missed). This file is in the boot fuzzer too, so
 * no secure_zero from sha256.c.
 */
#define BURN_WORDS 96                   /* 768 bytes */
static __attribute__((noinline)) void burn_stack(void)
{
    uint64_t area[BURN_WORDS];
    volatile uint64_t *wipe = area;
    for (int i = 0; i < BURN_WORDS; i++)
        wipe[i] = 0;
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
    bool compressed = false;
    while (size > 0) {
        /* A full buffer is compressed only when more data follows: the
         * LAST block must be compressed by blake2b_final, marked last. */
        if (s->used == BLAKE2B_BLOCK) {
            count(s, BLAKE2B_BLOCK);
            compress(s, s->buffer, 0);
            compressed = true;
            s->used = 0;
        }
        if (s->used == 0) {
            while (size > BLAKE2B_BLOCK) {      /* whole blocks, straight from the data */
                count(s, BLAKE2B_BLOCK);
                compress(s, p, 0);
                compressed = true;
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
    if (compressed)
        burn_stack();
}

void blake2b_final(struct blake2b *s, uint8_t out[BLAKE2B_SIZE])
{
    count(s, s->used);
    memset(s->buffer + s->used, 0, BLAKE2B_BLOCK - s->used);
    compress(s, s->buffer, 1);
    burn_stack();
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
