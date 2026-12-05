/*
 * md5.c - MD5 (RFC 1321), for checking a FLAC decode.
 *
 * A FLAC encoder stores the MD5 of the audio it compressed (the samples
 * as little-endian bytes, frame by frame) in STREAMINFO. Decoding the
 * file and getting the same MD5 proves every sample came out exactly
 * right - the self-test uses it on its embedded FLAC files. MD5 is far
 * too weak for security today, but as a checksum it is fine.
 *
 * The message is processed in 64-byte blocks; each block stirs four
 * 32-bit words through 64 steps of additions, rotations and one of four
 * bit-mixing functions. The constants are the integer parts of
 * |sin(i)| * 2^32; we compute them once instead of typing them.
 */
#include "core.h"

static uint32_t rotl(uint32_t x, int n)
{
    return x << n | x >> (32 - n);
}

/* sin(i) for small integers, as a double, by a Taylor series after
 * reducing the angle to [-pi, pi]: plenty of precision for 32 bits. */
static double sine(double x)
{
    const double two_pi = 6.283185307179586476925;
    while (x > 3.14159265358979323846)
        x -= two_pi;
    double term = x, sum = x;
    for (int n = 1; n < 30; n++) {
        term *= -x * x / ((2.0 * n) * (2.0 * n + 1));
        sum += term;
    }
    return sum;
}

static uint32_t K[64];
static bool k_ready;

static void make_k(void)
{
    for (int i = 0; i < 64; i++) {
        double s = sine(i + 1);
        if (s < 0)
            s = -s;
        K[i] = (uint32_t)(s * 4294967296.0);
    }
    k_ready = true;
}

static const uint8_t R[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static void md5_block(struct md5 *m, const uint8_t *p)
{
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
        w[i] = le32(p + 4 * i);
    uint32_t a = m->state[0], b = m->state[1], c = m->state[2], d = m->state[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) % 16;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3 * i + 5) % 16;
        } else {
            f = c ^ (b | ~d);
            g = (7 * i) % 16;
        }
        uint32_t t = d;
        d = c;
        c = b;
        b = b + rotl(a + f + K[i] + w[g], R[i]);
        a = t;
    }
    m->state[0] += a;
    m->state[1] += b;
    m->state[2] += c;
    m->state[3] += d;
}

void md5_init(struct md5 *m)
{
    if (!k_ready)
        make_k();
    m->state[0] = 0x67452301;
    m->state[1] = 0xEFCDAB89;
    m->state[2] = 0x98BADCFE;
    m->state[3] = 0x10325476;
    m->length = 0;
    m->used = 0;
}

void md5_update(struct md5 *m, const void *data, size_t size)
{
    const uint8_t *p = data;
    m->length += size;
    while (size > 0) {
        size_t n = 64 - m->used < size ? 64 - m->used : size;
        memcpy(m->block + m->used, p, n);
        m->used += n;
        p += n;
        size -= n;
        if (m->used == 64) {
            md5_block(m, m->block);
            m->used = 0;
        }
    }
}

void md5_final(struct md5 *m, uint8_t out[16])
{
    uint64_t bits = m->length * 8;
    uint8_t pad = 0x80;
    md5_update(m, &pad, 1);
    pad = 0;
    while (m->used != 56)
        md5_update(m, &pad, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; i++)
        len[i] = (uint8_t)(bits >> (8 * i));
    md5_update(m, len, 8);
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            out[4 * i + j] = (uint8_t)(m->state[i] >> (8 * j));
}
