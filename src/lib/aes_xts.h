/*
 * aes_xts.h - AES-256 and AES-256-XTS, for encrypting disks.
 *
 * WHY XTS
 * A disk is encrypted sector by sector: each 512-byte sector must be
 * readable and writable on its own, and come out the same size. XTS
 * (IEEE 1619, NIST SP 800-38E) is the mode made for that, and what Linux
 * (dm-crypt/LUKS), Windows (BitLocker) and macOS (FileVault) use. It takes
 * a 512-bit key - two AES-256 keys: one encrypts the data, the other
 * turns the sector's number into a "tweak" - so the same bytes in two
 * sectors encrypt differently, and moving a sector elsewhere garbles it.
 *
 *   tweak T = AES(key2, sector number)            (16 bytes, little-endian)
 *   each 16-byte block j:  C = AES(key1, P xor T) xor T,  then T = T * x
 *                          (multiplication in GF(2^128))
 *
 * What XTS does NOT give: proof that a sector wasn't changed (a changed
 * sector decrypts to garbage, unnoticed until the file system reads it),
 * and someone who sees the disk twice learns which sectors changed. That
 * is the usual trade-off for disk encryption.
 *
 * TWO IMPLEMENTATIONS
 *   AES-NI    the processor's own AES instructions (aesenc...), when it
 *             has them: fast, and constant-time by design. The kernel is
 *             compiled without SSE, so the registers are saved and put
 *             back around each use (fxsave/fxrstor, preemption off).
 *   software  constant-time (G8c): the S-box computed by lib/aes.c's
 *             bitsliced code, four blocks at a time, never looked up in
 *             a table; MixColumns without tables or branches. No secret
 *             picks an address or a branch. Slower than AES-NI by far
 *             (QEMU's default processor has no AES-NI: the tests and
 *             benchmarks there run this path).
 * Both are checked against FIPS 197 and IEEE 1619 vectors and against
 * each other (aes_xts_test.c).
 */
#ifndef LIB_AES_XTS_H
#define LIB_AES_XTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AES256_KEY      32
#define AES256_ROUNDS   14
#define AES_XTS_KEY     64              /* two AES-256 keys               */

struct aes256 {
    uint8_t enc[AES256_ROUNDS + 1][16];
    uint8_t dec[AES256_ROUNDS + 1][16]; /* AES-NI's "equivalent inverse"
                                         * keys (aesimc); unused in software */
};

struct aes_xts {
    struct aes256 data;                 /* key1: the sectors' contents    */
    struct aes256 tweak;                /* key2: the sector numbers       */
};

void aes256_init(struct aes256 *aes, const uint8_t key[AES256_KEY]);
void aes256_encrypt(const struct aes256 *aes, const uint8_t in[16], uint8_t out[16]);
void aes256_decrypt(const struct aes256 *aes, const uint8_t in[16], uint8_t out[16]);

/* 0, or -EINVAL (and *x wiped) when the key's two halves are equal,
 * which IEEE 1619 forbids (K887). */
int aes_xts_init(struct aes_xts *x, const uint8_t key[AES_XTS_KEY])
    __attribute__((warn_unused_result));
/* Overwrite the keys. */
void aes_xts_wipe(struct aes_xts *x);

/*
 * Encrypt / decrypt `count` data units of `unit_size` bytes (a multiple of
 * 16, at most AES_XTS_UNIT_MAX: 512 for a disk sector), the first being
 * number `first`. `in` and `out` may be the same buffer, but must not
 * overlap otherwise. 0, or -EINVAL (nothing written, and a line in the
 * kernel log naming the caller) for a unit size that isn't a multiple of
 * 16 or is too big, a count * unit_size that overflows, unit numbers
 * past 2^64, or buffers that overlap in part. count 0 does nothing.
 */
#define AES_XTS_UNIT_MAX (1u << 24)     /* IEEE 1619: at most 2^20 blocks  */
int aes_xts_encrypt(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
                    const uint8_t *in, uint8_t *out) __attribute__((warn_unused_result));
int aes_xts_decrypt(const struct aes_xts *x, uint64_t first, size_t unit_size, size_t count,
                    const uint8_t *in, uint8_t *out) __attribute__((warn_unused_result));

/*
 * The kernel doesn't use the SSE registers, so they hold some program's
 * values: code using AES-NI saves them first and puts them back after
 * (with the xmm registers it used cleared), preemption off in between.
 * lib/aes.c (AES-128 for Wi-Fi) uses these too.
 */
struct aes_ni_section {
    uint8_t state[512] __attribute__((aligned(16)));     /* FPU_LEGACY_SIZE */
};
void aes_ni_begin(struct aes_ni_section *s);
void aes_ni_end(struct aes_ni_section *s);

/* Does this processor have AES-NI (and is it used)? */
bool aes_hardware(void);
/* For tests: use AES-NI (if the processor has it) or not. Returns what
 * was used before. */
bool aes_hardware_test_use(bool use);

#endif
