/*
 * aes.c - AES-128 and RFC 3394 key wrap. See aes.h.
 *
 * AES works on a 4x4 grid of bytes (the "state", stored column by column)
 * and repeats ten rounds of four steps:
 *   SubBytes    replace every byte through a fixed table (the S-box),
 *   ShiftRows   rotate row r left by r places,
 *   MixColumns  mix the four bytes of each column (arithmetic in GF(2^8)),
 *   AddRoundKey xor in this round's key.
 * Decryption runs the inverse steps in the opposite order.
 *
 * The S-box is computed once from its definition (the multiplicative
 * inverse in GF(2^8) followed by an affine map), instead of typing in
 * 512 table bytes.
 */
#include "lib/aes.h"
#include "lib/sha256.h"                 /* secure_zero, constant_time_equal */
#include "lib/string.h"

static uint8_t sbox[256], inv_sbox[256];
/* Set (release) after the tables are complete; read with acquire. Two
 * processors may both build them the first time - they write the same
 * bytes - but none may use a half-built S-box because it saw the flag
 * before the tables (the compiler or processor reordering the stores). */
static bool tables_ready;

/* Multiply by x (i.e. 2) in GF(2^8) modulo x^8 + x^4 + x^3 + x + 1. */
static inline uint8_t xtime(uint8_t a)
{
    return (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1b : 0));
}

static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    while (b) {
        if (b & 1)
            r ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return r;
}

static inline uint8_t rotl8(uint8_t x, unsigned n)
{
    return (uint8_t)((x << n) | (x >> (8 - n)));
}

static void build_tables(void)
{
    if (__atomic_load_n(&tables_ready, __ATOMIC_ACQUIRE))
        return;
    for (int i = 0; i < 256; i++) {
        /* Inverse: a^254 (0 maps to 0). */
        uint8_t a = (uint8_t)i, inv = 0;
        if (a) {
            uint8_t r = 1, base = a;
            unsigned e = 254;
            while (e) {
                if (e & 1)
                    r = gmul(r, base);
                base = gmul(base, base);
                e >>= 1;
            }
            inv = r;
        }
        uint8_t s = (uint8_t)(inv ^ rotl8(inv, 1) ^ rotl8(inv, 2) ^ rotl8(inv, 3) ^
                              rotl8(inv, 4) ^ 0x63);
        sbox[i] = s;
        inv_sbox[s] = (uint8_t)i;
    }
    __atomic_store_n(&tables_ready, true, __ATOMIC_RELEASE);
}

void aes128_init(struct aes128 *aes, const uint8_t key[AES128_KEY])
{
    build_tables();
    uint8_t *w = &aes->round_keys[0][0];
    memcpy(w, key, AES128_KEY);
    uint8_t rcon = 1;
    for (int i = 4; i < 44; i++) {
        uint8_t t[4];
        memcpy(t, w + 4 * (i - 1), 4);
        if (i % 4 == 0) {
            uint8_t first = t[0];
            t[0] = (uint8_t)(sbox[t[1]] ^ rcon);
            t[1] = sbox[t[2]];
            t[2] = sbox[t[3]];
            t[3] = sbox[first];
            rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; j++)
            w[4 * i + j] = (uint8_t)(w[4 * (i - 4) + j] ^ t[j]);
    }
}

static void add_round_key(uint8_t s[16], const uint8_t k[16])
{
    for (int i = 0; i < 16; i++)
        s[i] ^= k[i];
}

/* Byte i of the state is row i % 4, column i / 4. */
static void shift_rows(uint8_t s[16], bool inverse)
{
    uint8_t t[16];
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            int from = inverse ? (c - r + 4) % 4 : (c + r) % 4;
            t[4 * c + r] = s[4 * from + r];
        }
    memcpy(s, t, 16);
    secure_zero(t, sizeof t);
}

static void mix_columns(uint8_t s[16])
{
    for (int c = 0; c < 4; c++) {
        uint8_t *p = s + 4 * c;
        uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        uint8_t all = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
        p[0] ^= (uint8_t)(all ^ xtime((uint8_t)(a0 ^ a1)));
        p[1] ^= (uint8_t)(all ^ xtime((uint8_t)(a1 ^ a2)));
        p[2] ^= (uint8_t)(all ^ xtime((uint8_t)(a2 ^ a3)));
        p[3] ^= (uint8_t)(all ^ xtime((uint8_t)(a3 ^ a0)));
    }
}

static void inv_mix_columns(uint8_t s[16])
{
    for (int c = 0; c < 4; c++) {
        uint8_t *p = s + 4 * c;
        uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        p[0] = gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9);
        p[1] = gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13);
        p[2] = gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11);
        p[3] = gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14);
    }
}

void aes128_encrypt(const struct aes128 *aes, const uint8_t in[AES_BLOCK],
                    uint8_t out[AES_BLOCK])
{
    uint8_t s[16];
    memcpy(s, in, 16);
    add_round_key(s, aes->round_keys[0]);
    for (int round = 1; round <= 10; round++) {
        for (int i = 0; i < 16; i++)
            s[i] = sbox[s[i]];
        shift_rows(s, false);
        if (round != 10)
            mix_columns(s);
        add_round_key(s, aes->round_keys[round]);
    }
    memcpy(out, s, 16);
    secure_zero(s, sizeof s);
}

void aes128_decrypt(const struct aes128 *aes, const uint8_t in[AES_BLOCK],
                    uint8_t out[AES_BLOCK])
{
    uint8_t s[16];
    memcpy(s, in, 16);
    add_round_key(s, aes->round_keys[10]);
    for (int round = 9; round >= 0; round--) {
        shift_rows(s, true);
        for (int i = 0; i < 16; i++)
            s[i] = inv_sbox[s[i]];
        add_round_key(s, aes->round_keys[round]);
        if (round != 0)
            inv_mix_columns(s);
    }
    memcpy(out, s, 16);
    secure_zero(s, sizeof s);
}

/*
 * RFC 3394 section 2.2.1: n 64-bit blocks R[1..n] and a register A that
 * starts as the constant A6A6A6A6A6A6A6A6. Six passes over the blocks;
 * each step encrypts A || R[i], keeps the right half as the new R[i] and
 * xors the step counter into the left half to make the new A.
 */
static const uint8_t wrap_iv[8] = { 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6 };

void aes_key_wrap(const uint8_t kek[AES128_KEY], const uint8_t *plain, size_t plain_size,
                  uint8_t *wrapped)
{
    struct aes128 aes;
    aes128_init(&aes, kek);
    size_t n = plain_size / 8;
    uint8_t *a = wrapped, *r = wrapped + 8;
    memcpy(a, wrap_iv, 8);
    memmove(r, plain, plain_size);
    uint8_t b[16];
    for (unsigned j = 0; j < 6; j++)
        for (size_t i = 0; i < n; i++) {
            memcpy(b, a, 8);
            memcpy(b + 8, r + 8 * i, 8);
            aes128_encrypt(&aes, b, b);
            uint64_t t = (uint64_t)n * j + i + 1;
            for (int k = 0; k < 8; k++)
                b[7 - k] ^= (uint8_t)(t >> (8 * k));
            memcpy(a, b, 8);
            memcpy(r + 8 * i, b + 8, 8);
        }
    secure_zero(b, sizeof b);
    secure_zero(&aes, sizeof aes);
}

bool aes_key_unwrap(const uint8_t kek[AES128_KEY], const uint8_t *wrapped,
                    size_t wrapped_size, uint8_t *plain)
{
    if (wrapped_size < 24 || wrapped_size % 8 != 0)
        return false;
    struct aes128 aes;
    aes128_init(&aes, kek);
    size_t n = wrapped_size / 8 - 1;
    uint8_t a[8], b[16];
    memcpy(a, wrapped, 8);
    memmove(plain, wrapped + 8, 8 * n);
    for (int j = 5; j >= 0; j--)
        for (size_t i = n; i >= 1; i--) {
            uint64_t t = (uint64_t)n * (unsigned)j + i;
            memcpy(b, a, 8);
            for (int k = 0; k < 8; k++)
                b[7 - k] ^= (uint8_t)(t >> (8 * k));
            memcpy(b + 8, plain + 8 * (i - 1), 8);
            aes128_decrypt(&aes, b, b);
            memcpy(a, b, 8);
            memcpy(plain + 8 * (i - 1), b + 8, 8);
        }
    bool ok = constant_time_equal(a, wrap_iv, 8);
    if (!ok)
        secure_zero(plain, 8 * n);
    secure_zero(b, sizeof b);
    secure_zero(&aes, sizeof aes);
    return ok;
}
