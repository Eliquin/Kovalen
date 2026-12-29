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
 *   - Without it, SubBytes is COMPUTED, bitsliced: up to 64 bytes (the
 *     state, or four states) are turned into 8 words, word i holding bit
 *     i of every byte, and Boyar and Peralta's 113-gate circuit for the
 *     S-box (K441; before, its definition: x^254 by four multiplications
 *     and seven squarings, then the affine map) is applied to all of them
 *     at once. Slower than a table, and exactly the same work whatever
 *     the data.
 *     MixColumns uses xtime without a branch.
 * The key schedule's SubWord goes through the same bitsliced S-box, and
 * so does AES-256's software path (aes_xts.c, G8c): the kernel has no
 * S-box table at all, and no table to build at first use (the race of
 * two first users, gone with it).
 */
#include "lib/aes.h"
#include "lib/sha256.h"                 /* secure_zero, constant_time_equal */

/* The software paths' dead frames wiped before they return (K887): the
 * bitsliced S-box's intermediates are scalars the compiler spills where
 * no named buffer's wipe reaches. Larger than the deepest software call
 * chain's frames (checked with objdump when it was set). */
#define STACK_SCRUB_BYTES 1536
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

/*
 * Up to AES_SBOX_LANES (64) bytes go through the S-box together: the bytes
 * become 8 64-bit "planes", plane i holding bit i of every byte (bit j of
 * p[i] = bit i of byte j), and every step below works on whole planes, so
 * one AND or XOR does it for all 64 bytes at once. 64 lanes are four AES
 * blocks: aes_xts.c's software path runs four blocks of a unit together.
 *
 * Into and out of planes by 8x8 bit transposes ("Hacker's Delight" 7-3,
 * transpose8): 8 bytes read as one word are an 8x8 matrix of bits, row r
 * the r-th byte; transposed, row i holds bit i of each of the 8 bytes -
 * that byte of plane i. Three masked swaps per 8 bytes instead of a shift
 * per bit; no data-dependent branch or address in either.
 */
static inline uint64_t transpose8(uint64_t x)
{
    uint64_t t;
    t = (x ^ (x >> 7)) & 0x00AA00AA00AA00AAull;
    x ^= t ^ (t << 7);
    t = (x ^ (x >> 14)) & 0x0000CCCC0000CCCCull;
    x ^= t ^ (t << 14);
    t = (x ^ (x >> 28)) & 0x00000000F0F0F0F0ull;
    x ^= t ^ (t << 28);
    return x;
}

/* 64 bytes (whole groups of 8) to planes. */
static void to_planes(const uint8_t x[AES_SBOX_LANES], unsigned groups, uint64_t p[8])
{
    for (int i = 0; i < 8; i++)
        p[i] = 0;
    for (unsigned g = 0; g < groups; g++) {
        uint64_t w;
        memcpy(&w, x + 8 * g, 8);       /* little-endian: byte r is row r */
        w = transpose8(w);
        for (int i = 0; i < 8; i++)
            p[i] |= ((w >> (8 * i)) & 0xFF) << (8 * g);
    }
}

static void from_planes(const uint64_t p[8], unsigned groups, uint8_t x[AES_SBOX_LANES])
{
    for (unsigned g = 0; g < groups; g++) {
        uint64_t w = 0;
        for (int i = 0; i < 8; i++)
            w |= ((p[i] >> (8 * g)) & 0xFF) << (8 * i);
        w = transpose8(w);
        memcpy(x + 8 * g, &w, 8);
    }
}

/*
 * THE S-BOX AS A CIRCUIT (K441). Boyar and Peralta's straight-line
 * program for the AES S-box: 113 gates - 32 AND, 77 XOR, 4 XNOR - depth
 * 16 (J. Boyar, R. Peralta, "A depth-16 circuit for the AES S-box", 2011,
 * and "A small depth-16 circuit for the AES S-box", SEC 2012; the circuit
 * as published on their page, cs-www.cs.yale.edu/homes/peralta/
 * CircuitStuff/CMT.html). A linear top part (23 XORs), a nonlinear middle
 * part (the inverse in GF(2^4)^2 with GF(2^4)'s multiplications as ANDs),
 * and a linear bottom part that also holds the affine map. Every gate is
 * one operation on whole planes, as before - about a sixth of the work of
 * x^254 by four multiplications and seven squarings. BearSSL's aes_ct.c
 * (MIT) uses the same published circuit; this was written from the
 * paper's listing, not copied.
 *
 * Its bits are numbered from the top: U0 is bit 7 of each byte (plane
 * 7), U7 bit 0; the same for the outputs S0..S7. The intermediates are
 * locals - registers, and stack slots the compiler may spill to; they are
 * not wiped (a kernel stack is no one else's to read, and the next call
 * writes over them), where the planes themselves are (aes_sbox_bitsliced).
 */
static void sbox_circuit(uint64_t p[8])
{
    const uint64_t U0 = p[7], U1 = p[6], U2 = p[5], U3 = p[4];
    const uint64_t U4 = p[3], U5 = p[2], U6 = p[1], U7 = p[0];

    /* Top linear transform. */
    uint64_t T1 = U0 ^ U3;
    uint64_t T2 = U0 ^ U5;
    uint64_t T3 = U0 ^ U6;
    uint64_t T4 = U3 ^ U5;
    uint64_t T5 = U4 ^ U6;
    uint64_t T6 = T1 ^ T5;
    uint64_t T7 = U1 ^ U2;
    uint64_t T8 = U7 ^ T6;
    uint64_t T9 = U7 ^ T7;
    uint64_t T10 = T6 ^ T7;
    uint64_t T11 = U1 ^ U5;
    uint64_t T12 = U2 ^ U5;
    uint64_t T13 = T3 ^ T4;
    uint64_t T14 = T6 ^ T11;
    uint64_t T15 = T5 ^ T11;
    uint64_t T16 = T5 ^ T12;
    uint64_t T17 = T9 ^ T16;
    uint64_t T18 = U3 ^ U7;
    uint64_t T19 = T7 ^ T18;
    uint64_t T20 = T1 ^ T19;
    uint64_t T21 = U6 ^ U7;
    uint64_t T22 = T7 ^ T21;
    uint64_t T23 = T2 ^ T22;
    uint64_t T24 = T2 ^ T10;
    uint64_t T25 = T20 ^ T17;
    uint64_t T26 = T3 ^ T16;
    uint64_t T27 = T1 ^ T12;

    /* Middle nonlinear part. */
    uint64_t M1 = T13 & T6;
    uint64_t M2 = T23 & T8;
    uint64_t M3 = T14 ^ M1;
    uint64_t M4 = T19 & U7;
    uint64_t M5 = M4 ^ M1;
    uint64_t M6 = T3 & T16;
    uint64_t M7 = T22 & T9;
    uint64_t M8 = T26 ^ M6;
    uint64_t M9 = T20 & T17;
    uint64_t M10 = M9 ^ M6;
    uint64_t M11 = T1 & T15;
    uint64_t M12 = T4 & T27;
    uint64_t M13 = M12 ^ M11;
    uint64_t M14 = T2 & T10;
    uint64_t M15 = M14 ^ M11;
    uint64_t M16 = M3 ^ M2;
    uint64_t M17 = M5 ^ T24;
    uint64_t M18 = M8 ^ M7;
    uint64_t M19 = M10 ^ M15;
    uint64_t M20 = M16 ^ M13;
    uint64_t M21 = M17 ^ M15;
    uint64_t M22 = M18 ^ M13;
    uint64_t M23 = M19 ^ T25;
    uint64_t M24 = M22 ^ M23;
    uint64_t M25 = M22 & M20;
    uint64_t M26 = M21 ^ M25;
    uint64_t M27 = M20 ^ M21;
    uint64_t M28 = M23 ^ M25;
    uint64_t M29 = M28 & M27;
    uint64_t M30 = M26 & M24;
    uint64_t M31 = M20 & M23;
    uint64_t M32 = M27 & M31;
    uint64_t M33 = M27 ^ M25;
    uint64_t M34 = M21 & M22;
    uint64_t M35 = M24 & M34;
    uint64_t M36 = M24 ^ M25;
    uint64_t M37 = M21 ^ M29;
    uint64_t M38 = M32 ^ M33;
    uint64_t M39 = M23 ^ M30;
    uint64_t M40 = M35 ^ M36;
    uint64_t M41 = M38 ^ M40;
    uint64_t M42 = M37 ^ M39;
    uint64_t M43 = M37 ^ M38;
    uint64_t M44 = M39 ^ M40;
    uint64_t M45 = M42 ^ M41;
    uint64_t M46 = M44 & T6;
    uint64_t M47 = M40 & T8;
    uint64_t M48 = M39 & U7;
    uint64_t M49 = M43 & T16;
    uint64_t M50 = M38 & T9;
    uint64_t M51 = M37 & T17;
    uint64_t M52 = M42 & T15;
    uint64_t M53 = M45 & T27;
    uint64_t M54 = M41 & T10;
    uint64_t M55 = M44 & T13;
    uint64_t M56 = M40 & T23;
    uint64_t M57 = M39 & T19;
    uint64_t M58 = M43 & T3;
    uint64_t M59 = M38 & T22;
    uint64_t M60 = M37 & T20;
    uint64_t M61 = M42 & T1;
    uint64_t M62 = M45 & T4;
    uint64_t M63 = M41 & T2;

    /* Bottom linear transform (with the affine map). */
    uint64_t L0 = M61 ^ M62;
    uint64_t L1 = M50 ^ M56;
    uint64_t L2 = M46 ^ M48;
    uint64_t L3 = M47 ^ M55;
    uint64_t L4 = M54 ^ M58;
    uint64_t L5 = M49 ^ M61;
    uint64_t L6 = M62 ^ L5;
    uint64_t L7 = M46 ^ L3;
    uint64_t L8 = M51 ^ M59;
    uint64_t L9 = M52 ^ M53;
    uint64_t L10 = M53 ^ L4;
    uint64_t L11 = M60 ^ L2;
    uint64_t L12 = M48 ^ M51;
    uint64_t L13 = M50 ^ L0;
    uint64_t L14 = M52 ^ M61;
    uint64_t L15 = M55 ^ L1;
    uint64_t L16 = M56 ^ L0;
    uint64_t L17 = M57 ^ L1;
    uint64_t L18 = M58 ^ L8;
    uint64_t L19 = M63 ^ L4;
    uint64_t L20 = L0 ^ L1;
    uint64_t L21 = L1 ^ L7;
    uint64_t L22 = L3 ^ L12;
    uint64_t L23 = L18 ^ L2;
    uint64_t L24 = L15 ^ L9;
    uint64_t L25 = L6 ^ L10;
    uint64_t L26 = L7 ^ L9;
    uint64_t L27 = L8 ^ L10;
    uint64_t L28 = L11 ^ L14;
    uint64_t L29 = L11 ^ L17;

    p[7] = L6 ^ L24;                    /* S0 */
    p[6] = ~(L16 ^ L26);                /* S1 (XNOR) */
    p[5] = ~(L19 ^ L28);                /* S2 (XNOR) */
    p[4] = L6 ^ L21;                    /* S3 */
    p[3] = L20 ^ L22;                   /* S4 */
    p[2] = L25 ^ L29;                   /* S5 */
    p[1] = ~(L13 ^ L27);                /* S6 (XNOR) */
    p[0] = ~(L6 ^ L23);                 /* S7 (XNOR) */
}

/* The inverse of the S-box's affine map (s = b ^ rotl(b,1) ^ rotl(b,2) ^
 * rotl(b,3) ^ rotl(b,4) ^ 0x63): b = rotl(s,1) ^ rotl(s,3) ^ rotl(s,6) ^
 * 0x05. The constant goes into every lane; lanes not in use are thrown
 * away by from_planes.
 *
 * THE INVERSE S-BOX from the circuit: S = A o I (I the inverse in
 * GF(2^8), A the affine map), and I is its own inverse, so I = A^-1 o S
 * and S^-1 = I o A^-1 = A^-1 o S o A^-1 - the circuit between two of
 * these linear maps (as BearSSL does too). */
static void inverse_affine(uint64_t p[8])
{
    uint64_t s[8];
    memcpy(s, p, sizeof s);
    for (int i = 0; i < 8; i++)
        p[i] = s[(i + 7) & 7] ^ s[(i + 5) & 7] ^ s[(i + 2) & 7] ^
               (uint64_t)-(uint64_t)((0x05 >> i) & 1);
    secure_zero(s, sizeof s);
}

void aes_planes_load(const uint8_t x[AES_SBOX_LANES], uint64_t p[8])
{
    to_planes(x, AES_SBOX_LANES / 8, p);
}

void aes_planes_store(const uint64_t p[8], uint8_t x[AES_SBOX_LANES])
{
    from_planes(p, AES_SBOX_LANES / 8, x);
}

void aes_planes_sbox(uint64_t p[8], bool inverse)
{
    if (inverse)
        inverse_affine(p);
    sbox_circuit(p);
    if (inverse)
        inverse_affine(p);
}

void aes_sbox_bitsliced(uint8_t *x, size_t n, bool inverse)
{
    /* Internal callers only (whole blocks, or a key word): more than the
     * lanes would overrun the local copy - stop at once. */
    if (n > AES_SBOX_LANES)
        __builtin_trap();
    uint8_t lanes[AES_SBOX_LANES];
    uint64_t p[8];
    unsigned groups = (unsigned)((n + 7) / 8);
    memcpy(lanes, x, n);
    memset(lanes + n, 0, groups * 8 - n);
    to_planes(lanes, groups, p);
    aes_planes_sbox(p, inverse);
    from_planes(p, groups, lanes);
    memcpy(x, lanes, n);
    secure_zero(p, sizeof p);
    secure_zero(lanes, sizeof lanes);
}

static void sub_bytes(uint8_t *x, unsigned n, bool inverse)
{
    aes_sbox_bitsliced(x, n, inverse);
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

/* noinline: its frame (and its spills) lies below the caller, which
 * wipes it with secure_stack_scrub before returning (K887). */
__attribute__((noinline)) static void sw_encrypt(const struct aes128 *aes, uint8_t s[16])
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

/* noinline: its frame (and its spills) lies below the caller, which
 * wipes it with secure_stack_scrub before returning (K887). */
__attribute__((noinline)) static void sw_decrypt(const struct aes128 *aes, uint8_t s[16])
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
    secure_stack_scrub(STACK_SCRUB_BYTES);  /* the S-box's spills (K887) */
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
    if (!use_hardware())
        secure_stack_scrub(STACK_SCRUB_BYTES);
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
    if (!use_hardware())
        secure_stack_scrub(STACK_SCRUB_BYTES);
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
        secure_stack_scrub(STACK_SCRUB_BYTES);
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

bool aes_key_wrap(const uint8_t kek[AES128_KEY], const uint8_t *plain, size_t plain_size,
                  uint8_t *wrapped)
{
    if (plain_size < 16 || plain_size > AES_KEY_WRAP_MAX || plain_size % 8 != 0)
        return false;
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
    return true;
}

bool aes_key_unwrap(const uint8_t kek[AES128_KEY], const uint8_t *wrapped,
                    size_t wrapped_size, uint8_t *plain)
{
    if (wrapped_size < 24 || wrapped_size > AES_KEY_WRAP_MAX + 8 || wrapped_size % 8 != 0)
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
