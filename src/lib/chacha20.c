/*
 * chacha20.c - the ChaCha20 block function, written from RFC 8439
 * section 2.3 (D. J. Bernstein's design). See chacha20.h. Checked
 * against the RFC's test vectors in chacha20_test.c.
 */
#include "lib/chacha20.h"
#include "lib/string.h"

static inline uint32_t rotl(uint32_t v, unsigned n)
{
    return (v << n) | (v >> (32 - n));
}

static inline uint32_t load32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void store32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

#define QUARTER(a, b, c, d)                                   \
    do {                                                      \
        a += b; d ^= a; d = rotl(d, 16);                      \
        c += d; b ^= c; b = rotl(b, 12);                      \
        a += b; d ^= a; d = rotl(d, 8);                       \
        c += d; b ^= c; b = rotl(b, 7);                       \
    } while (0)

void chacha20_block(const uint8_t key[CHACHA20_KEY_SIZE], uint32_t counter,
                    const uint8_t nonce[CHACHA20_NONCE_SIZE],
                    uint8_t out[CHACHA20_BLOCK_SIZE])
{
    uint32_t in[16];
    in[0] = 0x61707865;                 /* "expand 32-byte k" */
    in[1] = 0x3320646e;
    in[2] = 0x79622d32;
    in[3] = 0x6b206574;
    for (int i = 0; i < 8; i++)
        in[4 + i] = load32(key + 4 * i);
    in[12] = counter;
    for (int i = 0; i < 3; i++)
        in[13 + i] = load32(nonce + 4 * i);

    uint32_t x[16];
    memcpy(x, in, sizeof x);
    for (int round = 0; round < 10; round++) {     /* 20 rounds: 10 double */
        QUARTER(x[0], x[4], x[8],  x[12]);
        QUARTER(x[1], x[5], x[9],  x[13]);
        QUARTER(x[2], x[6], x[10], x[14]);
        QUARTER(x[3], x[7], x[11], x[15]);
        QUARTER(x[0], x[5], x[10], x[15]);
        QUARTER(x[1], x[6], x[11], x[12]);
        QUARTER(x[2], x[7], x[8],  x[13]);
        QUARTER(x[3], x[4], x[9],  x[14]);
    }
    for (int i = 0; i < 16; i++)
        store32(out + 4 * i, x[i] + in[i]);
    /* The key words were copied: wipe them (the caller wipes `out`). */
    volatile uint32_t *wipe_in = in, *wipe_x = x;
    for (int i = 0; i < 16; i++)
        wipe_in[i] = wipe_x[i] = 0;
}
