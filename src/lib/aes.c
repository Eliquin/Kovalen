/*
 * aes.c - AES-128 and RFC 3394 key wrap. See aes.h.
 *
 * AES works on a 4x4 grid of bytes (the "state", stored column by column)
 * and repeats ten rounds of four steps:
 *   SubBytes    replace every byte through a fixed map (the S-box),
 *   ShiftRows   rotate row r left by r places,
 *   MixColumns  mix the four bytes of each column (arithmetic in GF(2^8)),
 *   AddRoundKey xor in this round's key.
 * Decryption runs the inverse steps in the opposite order.
 *
 * CONSTANT TIME (K156)
 * The usual S-box is a 256-byte table indexed by key-dependent bytes: the
 * cache lines a block touches tell a spy on the same machine something
 * about the key. Here no secret ever picks a memory address or a branch:
 *   - With AES-NI (every machine Kovalen targets has it) the processor
 *     does the rounds (aesenc/aesdec), constant-time by design. In the
 *     kernel its SSE registers are saved around each use (lib/aes_xts.c,
 *     aes_ni_begin); a program (netk, which unwraps the Wi-Fi group key)
 *     may use them freely.
 *   - Without it, SubBytes is COMPUTED, bitsliced: the 16 bytes of the
 *     state are turned into 8 words, word i holding bit i of every byte,
 *     and the S-box's definition - the inverse in GF(2^8) (x^254: eleven
 *     multiplications of the 8-bit polynomials, AND and XOR on whole
 *     words) and an affine map - is applied to all 16 at once. Slower
 *     than a table (~25k operations a block), and exactly the same work
 *     whatever the data. MixColumns uses xtime without a branch.
 * The key schedule's SubWord goes through the same bitsliced S-box.
 */
#include "lib/aes.h"
#include "lib/sha256.h"                 /* secure_zero, constant_time_equal */
#include "lib/string.h"
#ifndef __SSE2__
/* The kernel (compiled without SSE): AES-NI only between aes_ni_begin and
 * aes_ni_end, and aes_hardware() says whether it is used. */
#include "lib/aes_xts.h"
#define XMM_CLOBBERS
#define XMM23_CLOBBERS
#define XMM3_CLOBBER
#else
/* A program: the registers are its own; tell the compiler they change. */
#define XMM_CLOBBERS , "xmm0", "xmm1"
#define XMM23_CLOBBERS , "xmm2", "xmm3"
#define XMM3_CLOBBER , "xmm3"
#endif

/* ------------------------------------------------ the bitsliced S-box -- */

/* Bytes x[0..n) (n <= 32) as 8 bit planes: bit j of p[i] = bit i of x[j]. */
static void to_planes(const uint8_t *x, unsigned n, uint32_t p[8])
{
    for (unsigned i = 0; i < 8; i++) {
        uint32_t v = 0;
        for (unsigned j = 0; j < n; j++)
            v |= (uint32_t)((x[j] >> i) & 1) << j;
        p[i] = v;
    }
}

static void from_planes(const uint32_t p[8], unsigned n, uint8_t *x)
{
    for (unsigned j = 0; j < n; j++) {
        uint32_t b = 0;
        for (unsigned i = 0; i < 8; i++)
            b |= ((p[i] >> j) & 1) << i;
        x[j] = (uint8_t)b;
    }
}

/* r = a * b in GF(2^8) modulo x^8 + x^4 + x^3 + x + 1, for every lane. */
static void gf_mul(uint32_t r[8], const uint32_t a[8], const uint32_t b[8])
{
    uint32_t t[15] = { 0 };
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            t[i + j] ^= a[i] & b[j];
    /* x^k = x^(k-8) * (x^4 + x^3 + x + 1), from the top down. */
    for (int k = 14; k >= 8; k--) {
        t[k - 4] ^= t[k];
        t[k - 5] ^= t[k];
        t[k - 7] ^= t[k];
        t[k - 8] ^= t[k];
    }
    for (int i = 0; i < 8; i++)
        r[i] = t[i];
}

/* p = p^254, the multiplicative inverse (0 stays 0). */
static void gf_inverse(uint32_t p[8])
{
    uint32_t x2[8], x3[8], x12[8], x14[8], t[8];
    gf_mul(x2, p, p);
    gf_mul(x3, x2, p);
    gf_mul(t, x3, x3);                  /* x^6   */
    gf_mul(x12, t, t);
    gf_mul(x14, x12, x2);
    gf_mul(t, x12, x3);                 /* x^15  */
    for (int i = 0; i < 4; i++)
        gf_mul(t, t, t);                /* x^240 */
    gf_mul(p, t, x14);
    secure_zero(x2, sizeof x2);
    secure_zero(x3, sizeof x3);
    secure_zero(x12, sizeof x12);
    secure_zero(x14, sizeof x14);
    secure_zero(t, sizeof t);
}

/* The S-box's affine map: s = b ^ rotl(b,1) ^ rotl(b,2) ^ rotl(b,3) ^
 * rotl(b,4) ^ 0x63, and its inverse b = rotl(s,1) ^ rotl(s,3) ^ rotl(s,6)
 * ^ 0x05. `lanes` has a bit set for each byte in use. */
static void affine(uint32_t p[8], uint32_t lanes)
{
    uint32_t b[8];
    memcpy(b, p, sizeof b);
    for (int i = 0; i < 8; i++)
        p[i] = b[i] ^ b[(i + 7) & 7] ^ b[(i + 6) & 7] ^ b[(i + 5) & 7] ^ b[(i + 4) & 7] ^
               (lanes & (uint32_t)-(uint32_t)((0x63 >> i) & 1));
    secure_zero(b, sizeof b);
}

static void inverse_affine(uint32_t p[8], uint32_t lanes)
{
    uint32_t s[8];
    memcpy(s, p, sizeof s);
    for (int i = 0; i < 8; i++)
        p[i] = s[(i + 7) & 7] ^ s[(i + 5) & 7] ^ s[(i + 2) & 7] ^
               (lanes & (uint32_t)-(uint32_t)((0x05 >> i) & 1));
    secure_zero(s, sizeof s);
}

/* Bytes x[0..n) through the S-box (or its inverse), all at once. */
static void sub_bytes(uint8_t *x, unsigned n, bool inverse)
{
    uint32_t p[8], lanes = n >= 32 ? 0xffffffffu : (1u << n) - 1;
    to_planes(x, n, p);
    if (inverse) {
        inverse_affine(p, lanes);
        gf_inverse(p);
    } else {
        gf_inverse(p);
        affine(p, lanes);
    }
    from_planes(p, n, x);
    secure_zero(p, sizeof p);
}

/* ------------------------------------------------------ the other steps -- */

/* Multiply by x (i.e. 2) in GF(2^8), without a branch. */
static inline uint8_t xtime(uint8_t a)
{
    return (uint8_t)((a << 1) ^ (0x1b & (uint8_t)-(a >> 7)));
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

static void mix_column(uint8_t *p)
{
    uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
    uint8_t all = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
    p[0] ^= (uint8_t)(all ^ xtime((uint8_t)(a0 ^ a1)));
    p[1] ^= (uint8_t)(all ^ xtime((uint8_t)(a1 ^ a2)));
    p[2] ^= (uint8_t)(all ^ xtime((uint8_t)(a2 ^ a3)));
    p[3] ^= (uint8_t)(all ^ xtime((uint8_t)(a3 ^ a0)));
}

static void mix_columns(uint8_t s[16])
{
    for (int c = 0; c < 4; c++)
        mix_column(s + 4 * c);
}

/* InvMixColumns = a fix-up, then MixColumns ("The Design of Rijndael",
 * 4.1.3): no multiplications by 9, 11, 13, 14. */
static void inv_mix_columns(uint8_t s[16])
{
    for (int c = 0; c < 4; c++) {
        uint8_t *p = s + 4 * c;
        uint8_t u = xtime(xtime((uint8_t)(p[0] ^ p[2])));
        uint8_t v = xtime(xtime((uint8_t)(p[1] ^ p[3])));
        p[0] ^= u;
        p[1] ^= v;
        p[2] ^= u;
        p[3] ^= v;
        mix_column(p);
    }
}

static void sw_encrypt(const struct aes128 *aes, uint8_t s[16])
{
    add_round_key(s, aes->round_keys[0]);
    for (int round = 1; round <= 10; round++) {
        sub_bytes(s, 16, false);
        shift_rows(s, false);
        if (round != 10)
            mix_columns(s);
        add_round_key(s, aes->round_keys[round]);
    }
}

static void sw_decrypt(const struct aes128 *aes, uint8_t s[16])
{
    add_round_key(s, aes->round_keys[10]);
    for (int round = 9; round >= 0; round--) {
        shift_rows(s, true);
        sub_bytes(s, 16, true);
        add_round_key(s, aes->round_keys[round]);
        if (round != 0)
            inv_mix_columns(s);
    }
}

/* ------------------------------------------------------------- AES-NI -- */

#ifdef __SSE2__
static int hardware = -1;               /* -1: not asked yet */

static bool use_hardware(void)
{
    int h = __atomic_load_n(&hardware, __ATOMIC_RELAXED);
    if (h < 0) {
        uint32_t a = 1, b, c = 0, d;
        __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        h = (c >> 25) & 1;
        __atomic_store_n(&hardware, h, __ATOMIC_RELAXED);
    }
    return h == 1;
}
#else
static bool use_hardware(void)
{
    return aes_hardware();
}
#endif

/* One block in place with AES-NI, the 11 round keys `k`. */
static void ni_encrypt(const uint8_t (*k)[16], uint8_t *block)
{
    __asm__ volatile(
        "movdqu (%[b]), %%xmm0\n\t"
        "movdqu 0(%[k]), %%xmm1\n\t"   "pxor %%xmm1, %%xmm0\n\t"
        "movdqu 16(%[k]), %%xmm1\n\t"  "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 32(%[k]), %%xmm1\n\t"  "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 48(%[k]), %%xmm1\n\t"  "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 64(%[k]), %%xmm1\n\t"  "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 80(%[k]), %%xmm1\n\t"  "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 96(%[k]), %%xmm1\n\t"  "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 112(%[k]), %%xmm1\n\t" "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 128(%[k]), %%xmm1\n\t" "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 144(%[k]), %%xmm1\n\t" "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 160(%[k]), %%xmm1\n\t" "aesenclast %%xmm1, %%xmm0\n\t"
        "movdqu %%xmm0, (%[b])\n\t"
        "pxor %%xmm0, %%xmm0\n\t"
        "pxor %%xmm1, %%xmm1\n\t"
        : : [b] "r"(block), [k] "r"(k) : "memory" XMM_CLOBBERS);
}

/* The same backwards, with the decryption keys (aes128.dec_keys). */
static void ni_decrypt(const uint8_t (*k)[16], uint8_t *block)
{
    __asm__ volatile(
        "movdqu (%[b]), %%xmm0\n\t"
        "movdqu 0(%[k]), %%xmm1\n\t"   "pxor %%xmm1, %%xmm0\n\t"
        "movdqu 16(%[k]), %%xmm1\n\t"  "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 32(%[k]), %%xmm1\n\t"  "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 48(%[k]), %%xmm1\n\t"  "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 64(%[k]), %%xmm1\n\t"  "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 80(%[k]), %%xmm1\n\t"  "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 96(%[k]), %%xmm1\n\t"  "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 112(%[k]), %%xmm1\n\t" "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 128(%[k]), %%xmm1\n\t" "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 144(%[k]), %%xmm1\n\t" "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 160(%[k]), %%xmm1\n\t" "aesdeclast %%xmm1, %%xmm0\n\t"
        "movdqu %%xmm0, (%[b])\n\t"
        "pxor %%xmm0, %%xmm0\n\t"
        "pxor %%xmm1, %%xmm1\n\t"
        : : [b] "r"(block), [k] "r"(k) : "memory" XMM_CLOBBERS);
}

static void hw_crypt(const struct aes128 *aes, uint8_t s[16], bool decrypt)
{
#ifndef __SSE2__
    struct aes_ni_section f;
    aes_ni_begin(&f);
#endif
    if (decrypt)
        ni_decrypt(aes->dec_keys, s);
    else
        ni_encrypt(aes->round_keys, s);
#ifndef __SSE2__
    aes_ni_end(&f);
#endif
}

/* ---------------------------------------------------------- AES-128 -- */

void aes128_init(struct aes128 *aes, const uint8_t key[AES128_KEY])
{
    uint8_t *w = &aes->round_keys[0][0];
    memcpy(w, key, AES128_KEY);
    uint8_t rcon = 1;
    for (int i = 4; i < 44; i++) {
        uint8_t t[4];
        memcpy(t, w + 4 * (i - 1), 4);
        if (i % 4 == 0) {
            uint8_t first = t[0];
            t[0] = t[1];
            t[1] = t[2];
            t[2] = t[3];
            t[3] = first;
            sub_bytes(t, 4, false);
            t[0] ^= rcon;
            rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; j++)
            w[4 * i + j] = (uint8_t)(w[4 * (i - 4) + j] ^ t[j]);
        secure_zero(t, sizeof t);
    }
    /* AES-NI's "equivalent inverse cipher" keys: backwards, the middle
     * ones through InvMixColumns. Made always (cheap), used with AES-NI. */
    memcpy(aes->dec_keys[0], aes->round_keys[10], AES_BLOCK);
    memcpy(aes->dec_keys[10], aes->round_keys[0], AES_BLOCK);
    for (int i = 1; i < 10; i++) {
        memcpy(aes->dec_keys[i], aes->round_keys[10 - i], AES_BLOCK);
        inv_mix_columns(aes->dec_keys[i]);
    }
}

void aes128_encrypt(const struct aes128 *aes, const uint8_t in[AES_BLOCK],
                    uint8_t out[AES_BLOCK])
{
    uint8_t s[16];
    memcpy(s, in, 16);
    if (use_hardware())
        hw_crypt(aes, s, false);
    else
        sw_encrypt(aes, s);
    memcpy(out, s, 16);
    secure_zero(s, sizeof s);
}

void aes128_decrypt(const struct aes128 *aes, const uint8_t in[AES_BLOCK],
                    uint8_t out[AES_BLOCK])
{
    uint8_t s[16];
    memcpy(s, in, 16);
    if (use_hardware())
        hw_crypt(aes, s, true);
    else
        sw_decrypt(aes, s);
    memcpy(out, s, 16);
    secure_zero(s, sizeof s);
}

/* ------------------------------------------------------------- runs -- */

/*
 * A run: many blocks under one key in one go (CCMP: a frame's key
 * schedule, CBC-MAC and counter blocks). In the kernel AES-NI's SSE
 * registers are saved once for the whole run instead of once per block -
 * 190 saves of 512 bytes for a 1500-byte frame before (K170) - and the
 * key schedule is AES-NI's too (aeskeygenassist, aesimc) instead of the
 * bitsliced SubWord. Software runs are the plain functions.
 */
void aes128_run_begin(struct aes128_run *run)
{
    run->hardware = use_hardware();
#ifndef __SSE2__
    if (run->hardware)
        aes_ni_begin((struct aes_ni_section *)run->fpu);
#endif
}

void aes128_run_end(struct aes128_run *run)
{
    if (!run->hardware)
        return;
    /* aes_ni_end clears xmm0-2; the key schedule used xmm3 too. */
    __asm__ volatile("pxor %%xmm3, %%xmm3" ::: "memory" XMM3_CLOBBER);
#ifndef __SSE2__
    aes_ni_end((struct aes_ni_section *)run->fpu);
#else
    __asm__ volatile("pxor %%xmm0, %%xmm0\n\tpxor %%xmm1, %%xmm1\n\tpxor %%xmm2, %%xmm2" :::
                     "memory" XMM_CLOBBERS, "xmm2");
#endif
}

/* One step of the key schedule: xmm1 holds round key i-1, becomes key i. */
#define KEY_STEP(rcon, i)                                                     \
    "aeskeygenassist $" #rcon ", %%xmm1, %%xmm2\n\t"                          \
    "pshufd $0xff, %%xmm2, %%xmm2\n\t"                                        \
    "movdqa %%xmm1, %%xmm3\n\t"                                               \
    "pslldq $4, %%xmm3\n\t" "pxor %%xmm3, %%xmm1\n\t"                         \
    "pslldq $4, %%xmm3\n\t" "pxor %%xmm3, %%xmm1\n\t"                         \
    "pslldq $4, %%xmm3\n\t" "pxor %%xmm3, %%xmm1\n\t"                         \
    "pxor %%xmm2, %%xmm1\n\t"                                                 \
    "movdqu %%xmm1, " #i "*16(%[k])\n\t"

static void ni_key_schedule(struct aes128 *aes, const uint8_t key[AES128_KEY])
{
    __asm__ volatile(
        "movdqu (%[key]), %%xmm1\n\t"
        "movdqu %%xmm1, (%[k])\n\t"
        KEY_STEP(0x01, 1) KEY_STEP(0x02, 2) KEY_STEP(0x04, 3) KEY_STEP(0x08, 4)
        KEY_STEP(0x10, 5) KEY_STEP(0x20, 6) KEY_STEP(0x40, 7) KEY_STEP(0x80, 8)
        KEY_STEP(0x1b, 9) KEY_STEP(0x36, 10)
        : : [key] "r"(key), [k] "r"(aes->round_keys) : "memory" XMM_CLOBBERS XMM23_CLOBBERS);
    /* The decryption keys: backwards, the middle ones through aesimc. */
    __asm__ volatile("movdqu (%0), %%xmm1\n\tmovdqu %%xmm1, (%1)"
                     : : "r"(aes->round_keys[10]), "r"(aes->dec_keys[0]) : "memory" XMM_CLOBBERS);
    __asm__ volatile("movdqu (%0), %%xmm1\n\tmovdqu %%xmm1, (%1)"
                     : : "r"(aes->round_keys[0]), "r"(aes->dec_keys[10]) : "memory" XMM_CLOBBERS);
    for (int i = 1; i < 10; i++)
        __asm__ volatile("movdqu (%0), %%xmm0\n\taesimc %%xmm0, %%xmm1\n\tmovdqu %%xmm1, (%1)"
                         : : "r"(aes->round_keys[10 - i]), "r"(aes->dec_keys[i])
                         : "memory" XMM_CLOBBERS);
}

void aes128_run_init(struct aes128_run *run, struct aes128 *aes, const uint8_t key[AES128_KEY])
{
    if (run->hardware)
        ni_key_schedule(aes, key);
    else
        aes128_init(aes, key);
}

void aes128_run_encrypt(const struct aes128_run *run, const struct aes128 *aes,
                        const uint8_t in[AES_BLOCK], uint8_t out[AES_BLOCK])
{
    if (!run->hardware) {
        uint8_t s[16];
        memcpy(s, in, 16);
        sw_encrypt(aes, s);
        memcpy(out, s, 16);
        secure_zero(s, sizeof s);
        return;
    }
    if (out != in)
        memcpy(out, in, 16);
    ni_encrypt(aes->round_keys, out);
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
    secure_zero(a, sizeof a);
    secure_zero(b, sizeof b);
    secure_zero(&aes, sizeof aes);
    return ok;
}
