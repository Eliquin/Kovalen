/*
 * sha1.c - SHA-1 (FIPS 180-4), HMAC (RFC 2104), PBKDF2 (RFC 8018).
 * See sha1.h for why it exists. Checked against the standards' test
 * vectors in sha1_test.c. Same shape as sha256.c.
 */
#include "lib/sha1.h"
#include "lib/errno.h"

/* What sha*_final wipes below its frame: update()'s and compress()'s
 * frames, the message schedule and spills (checked with objdump). */
#define STACK_SCRUB_BYTES 1024
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/string.h"

static inline uint32_t rotl(uint32_t x, unsigned n)
{
    return (x << n) | (x >> (32 - n));
}

static void compress(uint32_t state[5], const uint8_t block[SHA1_BLOCK])
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)block[4 * i] << 24 | (uint32_t)block[4 * i + 1] << 16 |
               (uint32_t)block[4 * i + 2] << 8 | block[4 * i + 3];
    for (int i = 16; i < 80; i++)
        w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdc;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6;
        }
        uint32_t t = rotl(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rotl(b, 30);
        b = a;
        a = t;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e;
    secure_zero(w, sizeof w);           /* the message schedule: key bytes */
}

void sha1_init(struct sha1 *s)
{
    s->state[0] = 0x67452301;
    s->state[1] = 0xefcdab89;
    s->state[2] = 0x98badcfe;
    s->state[3] = 0x10325476;
    s->state[4] = 0xc3d2e1f0;
    s->length = 0;
    s->used = 0;
}

void sha1_update(struct sha1 *s, const void *data, size_t size)
{
    const uint8_t *p = data;
    s->length += size;
    while (size > 0) {
        size_t n = SHA1_BLOCK - s->used;
        if (n > size)
            n = size;
        memcpy(s->buffer + s->used, p, n);
        s->used += n;
        p += n;
        size -= n;
        if (s->used == SHA1_BLOCK) {
            compress(s->state, s->buffer);
            s->used = 0;
        }
    }
}

void sha1_final(struct sha1 *s, uint8_t out[SHA1_SIZE])
{
    uint64_t bits = s->length * 8;
    uint8_t pad = 0x80;
    sha1_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->used != SHA1_BLOCK - 8)
        sha1_update(s, &zero, 1);
    uint8_t length[8];
    for (int i = 0; i < 8; i++)
        length[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha1_update(s, length, 8);
    for (int i = 0; i < 5; i++) {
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

void sha1(const void *data, size_t size, uint8_t out[SHA1_SIZE])
{
    struct sha1 s;
    sha1_init(&s);
    sha1_update(&s, data, size);
    sha1_final(&s, out);
}

/* Inner and outer states prepared once (PBKDF2 reuses them 4096 times). */
struct hmac1 {
    struct sha1 inner, outer;
};

static void hmac_prepare(struct hmac1 *h, const void *key, size_t key_size)
{
    uint8_t k[SHA1_BLOCK] = { 0 };
    if (key_size > SHA1_BLOCK)
        sha1(key, key_size, k);
    else
        memcpy(k, key, key_size);
    uint8_t pad[SHA1_BLOCK];
    for (int i = 0; i < SHA1_BLOCK; i++)
        pad[i] = k[i] ^ 0x36;
    sha1_init(&h->inner);
    sha1_update(&h->inner, pad, SHA1_BLOCK);
    for (int i = 0; i < SHA1_BLOCK; i++)
        pad[i] = k[i] ^ 0x5c;
    sha1_init(&h->outer);
    sha1_update(&h->outer, pad, SHA1_BLOCK);
    secure_zero(k, sizeof k);
    secure_zero(pad, sizeof pad);
}

static void hmac_finish(const struct hmac1 *h, struct sha1 *inner_state,
                        uint8_t out[SHA1_SIZE])
{
    uint8_t inner[SHA1_SIZE];
    sha1_final(inner_state, inner);
    struct sha1 s = h->outer;
    sha1_update(&s, inner, sizeof inner);
    sha1_final(&s, out);
    secure_zero(inner, sizeof inner);
}

void hmac_sha1_vector(const void *key, size_t key_size, size_t count,
                      const void *const pieces[], const size_t sizes[],
                      uint8_t out[SHA1_SIZE])
{
    struct hmac1 h;
    hmac_prepare(&h, key, key_size);
    struct sha1 s = h.inner;
    for (size_t i = 0; i < count; i++)
        sha1_update(&s, pieces[i], sizes[i]);
    hmac_finish(&h, &s, out);
    secure_zero(&h, sizeof h);
}

void hmac_sha1(const void *key, size_t key_size, const void *data, size_t size,
               uint8_t out[SHA1_SIZE])
{
    const void *pieces[1] = { data };
    size_t sizes[1] = { size };
    hmac_sha1_vector(key, key_size, 1, pieces, sizes, out);
}

int pbkdf2_sha1(const void *password, size_t password_size, const void *salt,
                 size_t salt_size, uint32_t iterations, uint8_t *out, size_t out_size)
{
    /* RFC 8018 5.2: at least one iteration (0 would hand out U1 as if
     * it were the slow key), and at most (2^32 - 1) blocks - the block
     * counter is 32 bits; past that it would wrap and repeat key bytes
     * (K887). Every caller bounds both today; this is the last guard. */
    if (iterations == 0 || out_size > 0xFFFFFFFFull * SHA1_SIZE)
        return -EINVAL;
    struct hmac1 h;
    hmac_prepare(&h, password, password_size);
    for (uint32_t block = 1; out_size > 0; block++) {
        /* U1 = HMAC(P, salt || block), Ui = HMAC(P, Ui-1), T = U1 ^ U2 ^ ... */
        uint8_t count[4] = { (uint8_t)(block >> 24), (uint8_t)(block >> 16),
                             (uint8_t)(block >> 8), (uint8_t)block };
        uint8_t u[SHA1_SIZE], t[SHA1_SIZE];
        struct sha1 s = h.inner;
        sha1_update(&s, salt, salt_size);
        sha1_update(&s, count, 4);
        hmac_finish(&h, &s, u);
        memcpy(t, u, sizeof t);
        for (uint32_t i = 1; i < iterations; i++) {
            s = h.inner;
            sha1_update(&s, u, sizeof u);
            hmac_finish(&h, &s, u);
            for (int j = 0; j < SHA1_SIZE; j++)
                t[j] ^= u[j];
        }
        size_t n = out_size < SHA1_SIZE ? out_size : SHA1_SIZE;
        memcpy(out, t, n);
        out += n;
        out_size -= n;
        secure_zero(u, sizeof u);
        secure_zero(t, sizeof t);
    }
    secure_zero(&h, sizeof h);
    return 0;
}
