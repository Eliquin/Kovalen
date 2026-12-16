/*
 * aes.h - AES-128 (FIPS 197) and the AES key wrap (RFC 3394).
 *
 * WHY
 * WPA2 protects every data frame with CCMP, which is AES-128 in "counter
 * with CBC-MAC" mode (net/wifi/crypto.c builds that on top of this), and
 * the access point hands over the group key wrapped with AES key wrap.
 * Only the forward cipher is needed for CCMP; key unwrap needs the
 * inverse cipher too, so both are here.
 *
 * Constant-time (K156): with AES-NI the processor's own instructions,
 * without it a bitsliced S-box computed from its definition (no table
 * indexed by secret bytes, no branch on them) - aes.c explains both.
 * Every function is tested against FIPS 197 and RFC 3394 vectors, with
 * and without AES-NI (sha1_test.c). The bitsliced S-box is shared with
 * AES-256 (lib/aes_xts.c, G8c): no S-box table is left in the kernel.
 */
#ifndef LIB_AES_H
#define LIB_AES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define AES_BLOCK 16
#define AES128_KEY 16

struct aes128 {
    uint8_t round_keys[11][AES_BLOCK];
    uint8_t dec_keys[11][AES_BLOCK];    /* AES-NI's decryption keys       */
};

void aes128_init(struct aes128 *aes, const uint8_t key[AES128_KEY]);
void aes128_encrypt(const struct aes128 *aes, const uint8_t in[AES_BLOCK],
                    uint8_t out[AES_BLOCK]);
void aes128_decrypt(const struct aes128 *aes, const uint8_t in[AES_BLOCK],
                    uint8_t out[AES_BLOCK]);

/*
 * A run: many blocks under one key, in one go (CCMP does a frame per
 * run). With AES-NI in the kernel the SSE registers are saved once at
 * begin and given back at end - no preemption in between, so a run is
 * short work (a frame: a few microseconds) - and run_init makes the key
 * schedule with AES-NI too. Without AES-NI these are the plain
 * functions. Between begin and end, only the run_ functions.
 */
struct aes128_run {
    uint8_t fpu[512] __attribute__((aligned(16)));  /* the kernel's saved SSE state */
    bool    hardware;
};
void aes128_run_begin(struct aes128_run *run);
void aes128_run_end(struct aes128_run *run);
void aes128_run_init(struct aes128_run *run, struct aes128 *aes, const uint8_t key[AES128_KEY]);
void aes128_run_encrypt(const struct aes128_run *run, const struct aes128 *aes,
                        const uint8_t in[AES_BLOCK], uint8_t out[AES_BLOCK]);

/*
 * The S-box (or, with `inverse`, its inverse) applied to x[0..n), n at
 * most AES_SBOX_LANES, all bytes at once and in constant time (aes.c:
 * "the bitsliced S-box"). For AES-128 here and AES-256 in aes_xts.c,
 * which runs four blocks through it together. More than AES_SBOX_LANES
 * bytes is a bug in the caller: it traps.
 */
#define AES_SBOX_LANES 64
void aes_sbox_bitsliced(uint8_t *x, size_t n, bool inverse);

/* The same pieces for a cipher that keeps its state bitsliced through
 * every round (aes_xts.c: four AES-256 blocks at once, no conversion
 * per round): 64 bytes to 8 planes (bit j of p[i] = bit i of byte j) and
 * back, and the S-box (or its inverse) on planes. Constant-time. */
void aes_planes_load(const uint8_t x[AES_SBOX_LANES], uint64_t p[8]);
void aes_planes_store(const uint64_t p[8], uint8_t x[AES_SBOX_LANES]);
void aes_planes_sbox(uint64_t p[8], bool inverse);

/*
 * RFC 3394 key wrap with a 128-bit key-encryption key. `plain_size` is a
 * multiple of 8, at least 16 and at most AES_KEY_WRAP_MAX; the wrapped
 * form is 8 bytes longer. wrap returns false, writing nothing, for any
 * other size (until G8c a size not a multiple of 8 lost its last bytes
 * without a word); unwrap returns false for a size that can't be a
 * wrapped key (not a multiple of 8, under 24, over AES_KEY_WRAP_MAX + 8),
 * writing nothing, and false (with `plain` zeroed) when the integrity
 * check fails - a wrong key or a damaged message. The limit is far above
 * what WPA2 wraps (a group key and its KDEs: tens of bytes in a frame of
 * at most 512) and keeps the 6n steps' counter and the time bounded.
 */
#define AES_KEY_WRAP_MAX 4096
bool aes_key_wrap(const uint8_t kek[AES128_KEY], const uint8_t *plain, size_t plain_size,
                  uint8_t *wrapped) __attribute__((warn_unused_result));
bool aes_key_unwrap(const uint8_t kek[AES128_KEY], const uint8_t *wrapped,
                    size_t wrapped_size, uint8_t *plain) __attribute__((warn_unused_result));

#endif
