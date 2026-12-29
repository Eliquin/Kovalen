/*
 * aes_xts.c - AES-256 and XTS. See aes_xts.h.
 *
 * AES-256 is AES with a 32-byte key and 14 rounds (lib/aes.c explains the
 * rounds for AES-128; the steps are the same). Its key schedule makes 60
 * 4-byte words from the key: every 8th word goes through RotWord, SubWord
 * and a round constant, and the 4th of each 8 through SubWord alone.
 *
 * The software path (no AES-NI) is constant-time since G8c: SubBytes is
 * lib/aes.c's bitsliced S-box, computed, never looked up - until then a
 * 256-byte table indexed by secret bytes (read whole before each round,
 * which hides most but not all of the cache's evidence), built at first
 * use by whichever thread came first (two at once raced on it). XTS's
 * blocks within a unit are independent once their tweaks are known, so
 * the software path runs four of them together, kept bitsliced through
 * all 14 rounds ("four blocks, bitsliced" below): the S-box's work per
 * block is a quarter, and ShiftRows and MixColumns are a few masks and
 * shifts on whole planes.
 */
#include "lib/aes_xts.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/aes.h"                    /* aes_sbox_bitsliced */
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/fpu.h"            /* fpu_save_legacy / fpu_restore_legacy */
#include "sched/preempt.h"
#include "sched/thread.h"           /* aes_software_only: a thread's choice */
#include "arch/x86_64/idt.h"            /* in_interrupt */
#include "lib/panic.h"

/* The software paths' dead frames wiped before they return (K887): the
 * bitsliced S-box's intermediates and the MixColumns temporaries are
 * locals the compiler keeps in registers and spills where no named
 * buffer's wipe reaches. Larger than the deepest software call chain's
 * frames (checked with objdump when it was set). */
#define STACK_SCRUB_BYTES 1536

static inline uint8_t xtime(uint8_t a)
{
    /* No branch: the mask is 0xff when the top bit is set. */
    return (uint8_t)((a << 1) ^ (0x1b & (uint8_t)-(a >> 7)));
}

/* ----------------------------------------------------------- AES-NI -- */

static int hardware = -1;               /* -1: not asked yet */

static bool cpu_has_aesni(void)
{
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    return (c >> 25) & 1;
}

static bool cpu_aesni(void)
{
    int h = __atomic_load_n(&hardware, __ATOMIC_RELAXED);
    if (h < 0) {
        h = cpu_has_aesni() ? 1 : 0;
        __atomic_store_n(&hardware, h, __ATOMIC_RELAXED);
    }
    return h == 1;
}

/*
 * AES-NI if the processor has it - unless a test or benchmark asked for
 * software on THIS thread (aes_hardware_test_use). The choice is the
 * thread's own (K887: it used to switch AES-NI off for the whole kernel
 * while a benchmark ran, slowing every disk and Wi-Fi user meanwhile).
 * An interrupt handler runs on whatever thread it interrupted: it never
 * takes that thread's choice.
 */
bool aes_hardware(void)
{
    if (!cpu_aesni())
        return false;
    if (sched_started() && !in_interrupt()) {
        const struct thread *t = thread_current();
        if (t != NULL && t->aes_software_only)
            return false;
    }
    return true;
}

bool aes_hardware_test_use(bool use)
{
    KASSERT(sched_started() && !in_interrupt());
    bool was = aes_hardware();
    thread_current()->aes_software_only = !use;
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

/* Up to this many blocks go through the bitsliced S-box at once. */
#define SW_BLOCKS (AES_SBOX_LANES / 16)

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

/* `blocks` (1..SW_BLOCKS) blocks at s[0..16*blocks) in place, together. */
/* noinline: its frame (and its spills) lies below the caller, which
 * wipes it with secure_stack_scrub before returning (K887). */
__attribute__((noinline)) static void sw_encrypt(const struct aes256 *aes, uint8_t *s, unsigned blocks)
{
    size_t n = (size_t)blocks * 16;
    for (unsigned b = 0; b < blocks; b++)
        add_round_key(s + 16 * b, aes->enc[0]);
    for (int round = 1; round <= AES256_ROUNDS; round++) {
        aes_sbox_bitsliced(s, n, false);
        for (unsigned b = 0; b < blocks; b++) {
            shift_rows(s + 16 * b);
            if (round != AES256_ROUNDS)
                mix_columns(s + 16 * b);
            add_round_key(s + 16 * b, aes->enc[round]);
        }
    }
}

/* noinline: its frame (and its spills) lies below the caller, which
 * wipes it with secure_stack_scrub before returning (K887). */
__attribute__((noinline)) static void sw_decrypt(const struct aes256 *aes, uint8_t *s, unsigned blocks)
{
    size_t n = (size_t)blocks * 16;
    for (unsigned b = 0; b < blocks; b++)
        add_round_key(s + 16 * b, aes->enc[AES256_ROUNDS]);
    for (int round = AES256_ROUNDS - 1; round >= 0; round--) {
        for (unsigned b = 0; b < blocks; b++)
            inv_shift_rows(s + 16 * b);
        aes_sbox_bitsliced(s, n, true);
        for (unsigned b = 0; b < blocks; b++) {
            add_round_key(s + 16 * b, aes->enc[round]);
            if (round != 0)
                inv_mix_columns(s + 16 * b);
        }
    }
}

/* ------------------------------------------------------------ AES-256 -- */

void aes256_init(struct aes256 *aes, const uint8_t key[AES256_KEY])
{
    uint8_t *w = &aes->enc[0][0];
    memcpy(w, key, AES256_KEY);
    uint8_t rcon = 1;
    for (int i = 8; i < 4 * (AES256_ROUNDS + 1); i++) {
        uint8_t t[4];
        memcpy(t, w + 4 * (i - 1), 4);
        if (i % 8 == 0) {
            /* RotWord, SubWord, then the round constant. */
            uint8_t first = t[0];
            t[0] = t[1];
            t[1] = t[2];
            t[2] = t[3];
            t[3] = first;
            aes_sbox_bitsliced(t, 4, false);
            t[0] ^= rcon;
            rcon = xtime(rcon);
        } else if (i % 8 == 4) {
            aes_sbox_bitsliced(t, 4, false);
        }
        for (int j = 0; j < 4; j++)
            w[4 * i + j] = (uint8_t)(w[4 * (i - 8) + j] ^ t[j]);
        secure_zero(t, sizeof t);
    }
    if (aes_hardware())
        ni_decryption_keys(aes);
    else
        memset(aes->dec, 0, sizeof aes->dec);
    secure_stack_scrub(STACK_SCRUB_BYTES);  /* the S-box's spills (K887) */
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
        sw_encrypt(aes, s, 1);
        secure_stack_scrub(STACK_SCRUB_BYTES);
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
        sw_decrypt(aes, s, 1);
        secure_stack_scrub(STACK_SCRUB_BYTES);
    }
    memcpy(out, s, 16);
    secure_zero(s, sizeof s);
}

/* ---------------------------------------------------------------- XTS -- */

int aes_xts_init(struct aes_xts *x, const uint8_t key[AES_XTS_KEY])
{
    /* IEEE 1619-2018 5.1 / SP 800-38E: the two halves must differ (equal
     * ones make the tweak the data key's own output, which weakens XTS).
     * Compared without an early exit: the key is secret (K887). */
    if (constant_time_equal(key, key + AES256_KEY, AES256_KEY)) {
        secure_zero(x, sizeof *x);
        return -EINVAL;
    }
    aes256_init(&x->data, key);
    aes256_init(&x->tweak, key + AES256_KEY);
    return 0;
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

/*
 * The sizes XTS is asked for, checked (G8c; before, a unit that was not a
 * multiple of 16 bytes made the last block's 16-byte copy run past the
 * unit, and a count * unit_size that wrapped around was believed).
 * Callers are the kernel's own (block/crypt.c), so a bad size is a bug
 * there: refused with -EINVAL and said in the kernel log, with who
 * asked, never half done.
 */
static int check_request(uint64_t first, size_t unit_size, size_t count, const uint8_t *in,
                         const uint8_t *out, void *caller)
{
    const char *why = NULL;
    if (unit_size == 0 || unit_size % 16 != 0 || unit_size > AES_XTS_UNIT_MAX)
        why = "a data unit's size must be a multiple of 16 bytes, up to AES_XTS_UNIT_MAX";
    else if (count > SIZE_MAX / unit_size)
        why = "count * unit size does not fit in memory";
    else if (count > 0 && count - 1 > UINT64_MAX - first)
        why = "the units' numbers run past 2^64";
    else if (count > 0 && in != out) {
        uintptr_t a = (uintptr_t)in, b = (uintptr_t)out, size = count * unit_size;
        if (a < b + size && b < a + size)
            why = "input and output overlap without being the same buffer";
    }
    if (why == NULL)
        return 0;
    klog_fail("AES-XTS: refused a request from %p (unit %lu bytes, %lu unit(s) from %lu): %s",
              caller, (uint64_t)unit_size, (uint64_t)count, first, why);
    return -EINVAL;
}

/* With AES-NI, preemption is off while its registers are in use: given
 * back every this many units, so a long request doesn't hold this CPU. */
#define NI_UNITS_PER_SECTION 64

/* The tweak of unit `number`: its number, little-endian, encrypted with
 * key2. */
static void unit_tweak(const struct aes_xts *x, uint64_t number, bool hw, uint8_t t[16])
{
    memset(t, 0, 16);
    for (int i = 0; i < 8; i++)
        t[i] = (uint8_t)(number >> (8 * i));
    if (hw)
        ni_encrypt(x->tweak.enc, t);
    else
        sw_encrypt(&x->tweak, t, 1);
}

/* ------------------------------------------- four blocks, bitsliced -- */

/*
 * The software path's real work: four blocks kept as 8 planes of 64 bits
 * through all 14 rounds (lib/aes.h, aes_planes_*), converted to bytes and
 * back once per four blocks instead of once per round. Lane L of a plane
 * is byte L of the four states: block L / 16, and in it row L % 4, column
 * (L % 16) / 4. ShiftRows and MixColumns move bits between lanes of the
 * same block, so on planes they are masks and shifts (the masks repeat
 * every 16 bits; no shift crosses a block). The same operations whatever
 * the data: constant-time like the S-box.
 */
#define REP16(x) ((uint64_t)(x) * 0x0001000100010001ull)

/* Row r of every column turns left by r columns: a bit of row r moves
 * down 4r places, or (columns before r) up 16 - 4r. */
static inline uint64_t shift_rows_plane(uint64_t x)
{
    return (x & REP16(0x1111)) |
           ((x & REP16(0x2220)) >> 4) | ((x & REP16(0x0002)) << 12) |
           ((x & REP16(0x4400)) >> 8) | ((x & REP16(0x0044)) << 8) |
           ((x & REP16(0x8000)) >> 12) | ((x & REP16(0x0888)) << 4);
}

static inline uint64_t inv_shift_rows_plane(uint64_t x)
{
    return (x & REP16(0x1111)) |
           ((x & REP16(0x0222)) << 4) | ((x & REP16(0x2000)) >> 12) |
           ((x & REP16(0x0044)) << 8) | ((x & REP16(0x4400)) >> 8) |
           ((x & REP16(0x0008)) << 12) | ((x & REP16(0x8880)) >> 4);
}

/* Each lane takes the value of the row 1 (rot1) or 2 (rot2) below it in
 * its column, wrapping round: a_{r+1}, a_{r+2}. */
static inline uint64_t rot1(uint64_t x)
{
    return ((x >> 1) & REP16(0x7777)) | ((x << 3) & REP16(0x8888));
}

static inline uint64_t rot2(uint64_t x)
{
    return ((x >> 2) & REP16(0x3333)) | ((x << 2) & REP16(0xCCCC));
}

/* Times x in GF(2^8) on planes: a shift up one plane, and the top plane
 * folded back in as 0x1b (bits 0, 1, 3, 4). */
static inline void xtime_planes(uint64_t q[8], const uint64_t u[8])
{
    uint64_t top = u[7];
    q[7] = u[6];
    q[6] = u[5];
    q[5] = u[4];
    q[4] = u[3] ^ top;
    q[3] = u[2] ^ top;
    q[2] = u[1];
    q[1] = u[0] ^ top;
    q[0] = top;
}

/* out_r = a_r ^ (a_0 ^ a_1 ^ a_2 ^ a_3) ^ xtime(a_r ^ a_{r+1}), as
 * mix_columns does it byte by byte. */
static void mix_columns_planes(uint64_t p[8])
{
    uint64_t u[8], all[8], x[8];
    for (int i = 0; i < 8; i++) {
        u[i] = p[i] ^ rot1(p[i]);
        all[i] = u[i] ^ rot2(u[i]);
    }
    xtime_planes(x, u);
    for (int i = 0; i < 8; i++)
        p[i] ^= all[i] ^ x[i];
}

/* InvMixColumns = rows r and r+2 each xored with xtime^2(a_r ^ a_{r+2}),
 * then MixColumns (as inv_mix_columns). */
static void inv_mix_columns_planes(uint64_t p[8])
{
    uint64_t w[8], w2[8];
    for (int i = 0; i < 8; i++)
        w[i] = p[i] ^ rot2(p[i]);
    xtime_planes(w2, w);
    xtime_planes(w, w2);
    for (int i = 0; i < 8; i++)
        p[i] ^= w[i];
    mix_columns_planes(p);
}

/* The round keys as planes, each repeated for the four blocks. */
struct planes_keys {
    uint64_t k[AES256_ROUNDS + 1][8];
};

static void planes_keys_make(const struct aes256 *aes, struct planes_keys *out)
{
    uint8_t four[AES_SBOX_LANES];
    for (int r = 0; r <= AES256_ROUNDS; r++) {
        for (int b = 0; b < SW_BLOCKS; b++)
            memcpy(four + 16 * b, aes->enc[r], 16);
        aes_planes_load(four, out->k[r]);
    }
    secure_zero(four, sizeof four);
}

static inline void add_key_planes(uint64_t p[8], const uint64_t k[8])
{
    for (int i = 0; i < 8; i++)
        p[i] ^= k[i];
}

/* SW_BLOCKS blocks at s[0..64) in place (fewer: the rest is padding). */
static void planes_encrypt(const struct planes_keys *k, uint8_t s[AES_SBOX_LANES])
{
    uint64_t p[8];
    aes_planes_load(s, p);
    add_key_planes(p, k->k[0]);
    for (int round = 1; round <= AES256_ROUNDS; round++) {
        aes_planes_sbox(p, false);
        for (int i = 0; i < 8; i++)
            p[i] = shift_rows_plane(p[i]);
        if (round != AES256_ROUNDS)
            mix_columns_planes(p);
        add_key_planes(p, k->k[round]);
    }
    aes_planes_store(p, s);
    secure_zero(p, sizeof p);
}

static void planes_decrypt(const struct planes_keys *k, uint8_t s[AES_SBOX_LANES])
{
    uint64_t p[8];
    aes_planes_load(s, p);
    add_key_planes(p, k->k[AES256_ROUNDS]);
    for (int round = AES256_ROUNDS - 1; round >= 0; round--) {
        for (int i = 0; i < 8; i++)
            p[i] = inv_shift_rows_plane(p[i]);
        aes_planes_sbox(p, true);
        add_key_planes(p, k->k[round]);
        if (round != 0)
            inv_mix_columns_planes(p);
    }
    aes_planes_store(p, s);
    secure_zero(p, sizeof p);
}

/* One unit in software, SW_BLOCKS blocks at a time: their tweaks first
 * (T, T*a, T*a^2, ...), then the blocks through AES together. */
/* noinline: its frame (and its spills) lies below the caller, which
 * wipes it with secure_stack_scrub before returning (K887). */
__attribute__((noinline)) static void sw_unit(const struct planes_keys *keys, uint8_t t[16], size_t unit_size,
                    const uint8_t *src, uint8_t *dst, bool decrypt)
{
    uint8_t b[SW_BLOCKS * 16], tw[SW_BLOCKS * 16];
    memset(b, 0, sizeof b);
    for (size_t j = 0; j < unit_size; j += SW_BLOCKS * 16) {
        size_t left = (unit_size - j) / 16;
        unsigned blocks = left < SW_BLOCKS ? (unsigned)left : SW_BLOCKS;
        for (unsigned k = 0; k < blocks; k++) {
            memcpy(tw + 16 * k, t, 16);
            memcpy(b + 16 * k, src + j + 16 * k, 16);
            xor16(b + 16 * k, t);
            times_alpha(t);
        }
        if (decrypt)
            planes_decrypt(keys, b);
        else
            planes_encrypt(keys, b);
        for (unsigned k = 0; k < blocks; k++) {
            xor16(b + 16 * k, tw + 16 * k);
            memcpy(dst + j + 16 * k, b + 16 * k, 16);
        }
    }
    secure_zero(b, sizeof b);
    secure_zero(tw, sizeof tw);
}

static int xts(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
               const uint8_t *in, uint8_t *out, bool decrypt, void *caller)
{
    int err = check_request(first, unit_size, count, in, out, caller);
    if (err < 0 || count == 0)
        return err;
    bool hw = aes_hardware();
    struct aes256 dec_copy;
    const struct aes256 *data = &x->data;
    if (hw && decrypt && memcmp(x->data.dec[0], x->data.enc[AES256_ROUNDS], 16) != 0) {
        dec_copy = x->data;             /* (keys made before AES-NI was on: tests) */
        ni_decryption_keys(&dec_copy);
        data = &dec_copy;
    }
    struct aes_ni_section f;
    /* Software: the data key's rounds as planes, once per request (15
     * conversions, against 4 per round per four blocks before). */
    struct planes_keys keys;
    if (!hw)
        planes_keys_make(&x->data, &keys);
    uint8_t t[16], b[16];
    for (size_t u = 0; u < count; u++) {
        if (hw && u % NI_UNITS_PER_SECTION == 0) {
            if (u > 0)
                aes_ni_end(&f);
            aes_ni_begin(&f);
        }
        unit_tweak(x, first + u, hw, t);
        const uint8_t *src = in + u * unit_size;
        uint8_t *dst = out + u * unit_size;
        if (!hw) {
            sw_unit(&keys, t, unit_size, src, dst, decrypt);
            continue;
        }
        for (size_t j = 0; j < unit_size; j += 16) {
            memcpy(b, src + j, 16);
            xor16(b, t);
            if (decrypt)
                ni_decrypt(data->dec, b);
            else
                ni_encrypt(data->enc, b);
            xor16(b, t);
            memcpy(dst + j, b, 16);
            times_alpha(t);
        }
    }
    if (hw) {
        aes_ni_end(&f);
    } else {
        secure_zero(&keys, sizeof keys);
        secure_stack_scrub(STACK_SCRUB_BYTES);  /* sw_unit's and the S-box's (K887) */
    }
    secure_zero(t, sizeof t);
    secure_zero(b, sizeof b);
    if (data == &dec_copy)
        secure_zero(&dec_copy, sizeof dec_copy);
    return 0;
}

int aes_xts_encrypt(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
                    const uint8_t *in, uint8_t *out)
{
    return xts(x, first, unit_size, count, in, out, false, __builtin_return_address(0));
}

int aes_xts_decrypt(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
                    const uint8_t *in, uint8_t *out)
{
    return xts(x, first, unit_size, count, in, out, true, __builtin_return_address(0));
}
