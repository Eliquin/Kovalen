/*
 * aes_xts.c - AES-256 and XTS. See aes_xts.h.
 *
 * AES-256 is AES with a 32-byte key and 14 rounds (lib/aes.c explains the
 * rounds for AES-128; the steps are the same). Its key schedule makes 60
 * 4-byte words from the key: every 8th word goes through RotWord, SubWord
 * and a round constant, and the 4th of each 8 through SubWord alone.
 */
#include "lib/aes_xts.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/string.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/fpu.h"            /* fpu_save_legacy / fpu_restore_legacy */
#include "sched/preempt.h"

/* ------------------------------------------------------------ tables -- */

static uint8_t sbox[256] __attribute__((aligned(64)));
static uint8_t inv_sbox[256] __attribute__((aligned(64)));
static bool tables_ready;               /* release / acquire, as in aes.c */

static inline uint8_t xtime(uint8_t a)
{
    /* No branch: the mask is 0xff when the top bit is set. */
    return (uint8_t)((a << 1) ^ (0x1b & (uint8_t)-(a >> 7)));
}

static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    for (int i = 0; i < 8; i++) {
        r ^= (uint8_t)(a & (uint8_t)-(b & 1));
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
        uint8_t a = (uint8_t)i, inv = 0;
        if (a) {
            uint8_t r = 1, base = a;
            for (unsigned e = 254; e; e >>= 1) {
                if (e & 1)
                    r = gmul(r, base);
                base = gmul(base, base);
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

/* Read the whole table (all 4 cache lines) so that the lookups that follow
 * find every line cached, whichever bytes they ask for. */
static inline void preload(const uint8_t *table)
{
    volatile const uint8_t *t = table;
    uint8_t sink = 0;
    for (int i = 0; i < 256; i += 32)
        sink ^= t[i];
    __asm__ volatile ("" : : "r"(sink));
}

/* ----------------------------------------------------------- AES-NI -- */

static int hardware = -1;               /* -1: not asked yet */

static bool cpu_has_aesni(void)
{
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    return (c >> 25) & 1;
}

bool aes_hardware(void)
{
    int h = __atomic_load_n(&hardware, __ATOMIC_RELAXED);
    if (h < 0) {
        h = cpu_has_aesni() ? 1 : 0;
        __atomic_store_n(&hardware, h, __ATOMIC_RELAXED);
    }
    return h == 1;
}

bool aes_hardware_test_use(bool use)
{
    bool was = aes_hardware();
    __atomic_store_n(&hardware, use && cpu_has_aesni() ? 1 : 0, __ATOMIC_RELAXED);
    return was;
}

/*
 * The kernel doesn't use the SSE registers, so they hold some program's
 * values: saved before, put back after, with no switch in between (no
 * interrupt handler touches them; lib/aes.c's callers, Wi-Fi's CCMP and
 * the tests, run on threads too). Only the legacy part (fxsave, 512
 * bytes): the AES-NI code uses legacy SSE instructions on xmm0-3, which
 * leave the upper halves of the ymm/zmm registers, the AVX-512 masks and
 * everything else XSAVE adds untouched.
 */
_Static_assert(sizeof(struct aes_ni_section) == FPU_LEGACY_SIZE, "aes_ni_section");

void aes_ni_begin(struct aes_ni_section *s)
{
    preempt_disable();
    fpu_save_legacy(s->state);
}

void aes_ni_end(struct aes_ni_section *s)
{
    /* The xmm registers held key material: cleared, then the owner's back. */
    __asm__ volatile ("pxor %%xmm0, %%xmm0\n\tpxor %%xmm1, %%xmm1\n\tpxor %%xmm2, %%xmm2" ::
                          : "memory");
    fpu_restore_legacy(s->state);
    preempt_enable();
}

/* One block in place, with the round keys `k` (15 x 16 bytes). */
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
        "movdqu 160(%[k]), %%xmm1\n\t" "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 176(%[k]), %%xmm1\n\t" "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 192(%[k]), %%xmm1\n\t" "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 208(%[k]), %%xmm1\n\t" "aesenc %%xmm1, %%xmm0\n\t"
        "movdqu 224(%[k]), %%xmm1\n\t" "aesenclast %%xmm1, %%xmm0\n\t"
        "movdqu %%xmm0, (%[b])\n\t"
        : : [b] "r"(block), [k] "r"(k) : "memory");
}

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
        "movdqu 160(%[k]), %%xmm1\n\t" "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 176(%[k]), %%xmm1\n\t" "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 192(%[k]), %%xmm1\n\t" "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 208(%[k]), %%xmm1\n\t" "aesdec %%xmm1, %%xmm0\n\t"
        "movdqu 224(%[k]), %%xmm1\n\t" "aesdeclast %%xmm1, %%xmm0\n\t"
        "movdqu %%xmm0, (%[b])\n\t"
        : : [b] "r"(block), [k] "r"(k) : "memory");
}

/* AES-NI's decryption keys: the encryption keys backwards, the middle ones
 * through InvMixColumns (aesimc). */
static void ni_decryption_keys(struct aes256 *aes)
{
    memcpy(aes->dec[0], aes->enc[AES256_ROUNDS], 16);
    memcpy(aes->dec[AES256_ROUNDS], aes->enc[0], 16);
    struct aes_ni_section s;
    aes_ni_begin(&s);
    for (int i = 1; i < AES256_ROUNDS; i++)
        __asm__ volatile("movdqu (%0), %%xmm0\n\t"
                         "aesimc %%xmm0, %%xmm1\n\t"
                         "movdqu %%xmm1, (%1)\n\t"
                         : : "r"(aes->enc[AES256_ROUNDS - i]), "r"(aes->dec[i]) : "memory");
    aes_ni_end(&s);
}

/* ---------------------------------------------------------- software -- */

static void sub_bytes(uint8_t s[16], const uint8_t *table)
{
    preload(table);
    for (int i = 0; i < 16; i++)
        s[i] = table[s[i]];
}

/* Byte i of the state is row i % 4, column i / 4. */
static void shift_rows(uint8_t s[16])
{
    uint8_t t;
    t = s[1];  s[1] = s[5];   s[5] = s[9];   s[9] = s[13];  s[13] = t;
    t = s[2];  s[2] = s[10];  s[10] = t;
    t = s[6];  s[6] = s[14];  s[14] = t;
    t = s[15]; s[15] = s[11]; s[11] = s[7];  s[7] = s[3];   s[3] = t;
}

static void inv_shift_rows(uint8_t s[16])
{
    uint8_t t;
    t = s[13]; s[13] = s[9];  s[9] = s[5];   s[5] = s[1];   s[1] = t;
    t = s[2];  s[2] = s[10];  s[10] = t;
    t = s[6];  s[6] = s[14];  s[14] = t;
    t = s[3];  s[3] = s[7];   s[7] = s[11];  s[11] = s[15]; s[15] = t;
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
    }
    mix_columns(s);
}

static void add_round_key(uint8_t s[16], const uint8_t k[16])
{
    for (int i = 0; i < 16; i++)
        s[i] ^= k[i];
}

static void sw_encrypt(const struct aes256 *aes, uint8_t s[16])
{
    add_round_key(s, aes->enc[0]);
    for (int round = 1; round <= AES256_ROUNDS; round++) {
        sub_bytes(s, sbox);
        shift_rows(s);
        if (round != AES256_ROUNDS)
            mix_columns(s);
        add_round_key(s, aes->enc[round]);
    }
}

static void sw_decrypt(const struct aes256 *aes, uint8_t s[16])
{
    add_round_key(s, aes->enc[AES256_ROUNDS]);
    for (int round = AES256_ROUNDS - 1; round >= 0; round--) {
        inv_shift_rows(s);
        sub_bytes(s, inv_sbox);
        add_round_key(s, aes->enc[round]);
        if (round != 0)
            inv_mix_columns(s);
    }
}

/* ------------------------------------------------------------ AES-256 -- */

void aes256_init(struct aes256 *aes, const uint8_t key[AES256_KEY])
{
    build_tables();
    uint8_t *w = &aes->enc[0][0];
    memcpy(w, key, AES256_KEY);
    uint8_t rcon = 1;
    for (int i = 8; i < 4 * (AES256_ROUNDS + 1); i++) {
        uint8_t t[4];
        memcpy(t, w + 4 * (i - 1), 4);
        if (i % 8 == 0) {
            preload(sbox);
            uint8_t first = t[0];
            t[0] = (uint8_t)(sbox[t[1]] ^ rcon);
            t[1] = sbox[t[2]];
            t[2] = sbox[t[3]];
            t[3] = sbox[first];
            rcon = xtime(rcon);
        } else if (i % 8 == 4) {
            preload(sbox);
            for (int j = 0; j < 4; j++)
                t[j] = sbox[t[j]];
        }
        for (int j = 0; j < 4; j++)
            w[4 * i + j] = (uint8_t)(w[4 * (i - 8) + j] ^ t[j]);
        secure_zero(t, sizeof t);
    }
    if (aes_hardware())
        ni_decryption_keys(aes);
    else
        memset(aes->dec, 0, sizeof aes->dec);
}

void aes256_encrypt(const struct aes256 *aes, const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    memcpy(s, in, 16);
    if (aes_hardware()) {
        struct aes_ni_section f;
        aes_ni_begin(&f);
        ni_encrypt(aes->enc, s);
        aes_ni_end(&f);
    } else {
        sw_encrypt(aes, s);
    }
    memcpy(out, s, 16);
    secure_zero(s, sizeof s);
}

void aes256_decrypt(const struct aes256 *aes, const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    memcpy(s, in, 16);
    if (aes_hardware()) {
        /* The decryption keys are made at init only if AES-NI was in use
         * then; a test that turns it on afterwards gets them now. */
        struct aes256 copy;
        const struct aes256 *k = aes;
        if (memcmp(aes->dec[0], aes->enc[AES256_ROUNDS], 16) != 0) {
            copy = *aes;
            ni_decryption_keys(&copy);
            k = &copy;
        }
        struct aes_ni_section f;
        aes_ni_begin(&f);
        ni_decrypt(k->dec, s);
        aes_ni_end(&f);
        if (k == &copy)
            secure_zero(&copy, sizeof copy);
    } else {
        sw_decrypt(aes, s);
    }
    memcpy(out, s, 16);
    secure_zero(s, sizeof s);
}

/* ---------------------------------------------------------------- XTS -- */

void aes_xts_init(struct aes_xts *x, const uint8_t key[AES_XTS_KEY])
{
    aes256_init(&x->data, key);
    aes256_init(&x->tweak, key + AES256_KEY);
}

void aes_xts_wipe(struct aes_xts *x)
{
    secure_zero(x, sizeof *x);
}

/* T = T * x in GF(2^128), T little-endian (IEEE 1619 5.2). */
static inline void times_alpha(uint8_t t[16])
{
    uint8_t carry = 0;
    for (int i = 0; i < 16; i++) {
        uint8_t next = t[i] >> 7;
        t[i] = (uint8_t)((t[i] << 1) | carry);
        carry = next;
    }
    t[0] ^= (uint8_t)(0x87 & (uint8_t)-carry);
}

static inline void xor16(uint8_t *a, const uint8_t *b)
{
    uint64_t x[2], y[2];
    memcpy(x, a, 16);
    memcpy(y, b, 16);
    x[0] ^= y[0];
    x[1] ^= y[1];
    memcpy(a, x, 16);
}

static void xts(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
                const uint8_t *in, uint8_t *out, bool decrypt)
{
    bool hw = aes_hardware();
    struct aes256 dec_copy;
    const struct aes256 *data = &x->data;
    if (hw && decrypt && memcmp(x->data.dec[0], x->data.enc[AES256_ROUNDS], 16) != 0) {
        dec_copy = x->data;             /* (keys made before AES-NI was on: tests) */
        ni_decryption_keys(&dec_copy);
        data = &dec_copy;
    }
    struct aes_ni_section f;
    if (hw)
        aes_ni_begin(&f);
    uint8_t t[16], b[16];
    for (size_t u = 0; u < count; u++) {
        uint64_t number = first + u;
        memset(t, 0, sizeof t);
        for (int i = 0; i < 8; i++)
            t[i] = (uint8_t)(number >> (8 * i));
        if (hw)
            ni_encrypt(x->tweak.enc, t);
        else
            sw_encrypt(&x->tweak, t);
        const uint8_t *src = in + u * unit_size;
        uint8_t *dst = out + u * unit_size;
        for (size_t j = 0; j < unit_size; j += 16) {
            memcpy(b, src + j, 16);
            xor16(b, t);
            if (hw)
                decrypt ? ni_decrypt(data->dec, b) : ni_encrypt(data->enc, b);
            else
                decrypt ? sw_decrypt(data, b) : sw_encrypt(data, b);
            xor16(b, t);
            memcpy(dst + j, b, 16);
            times_alpha(t);
        }
    }
    if (hw)
        aes_ni_end(&f);
    secure_zero(t, sizeof t);
    secure_zero(b, sizeof b);
    if (data == &dec_copy)
        secure_zero(&dec_copy, sizeof dec_copy);
}

void aes_xts_encrypt(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
                     const uint8_t *in, uint8_t *out)
{
    xts(x, first, unit_size, count, in, out, false);
}

void aes_xts_decrypt(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
                     const uint8_t *in, uint8_t *out)
{
    xts(x, first, unit_size, count, in, out, true);
}
