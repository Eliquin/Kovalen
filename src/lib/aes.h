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
 * and without AES-NI (sha1_test.c).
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
 * RFC 3394 key wrap with a 128-bit key-encryption key. `plain_size` is a
 * multiple of 8 and at least 16; the wrapped form is 8 bytes longer.
 * unwrap returns false (and zeroes `plain`) when the integrity check
 * fails - a wrong key or a damaged message.
 */
void aes_key_wrap(const uint8_t kek[AES128_KEY], const uint8_t *plain, size_t plain_size,
                  uint8_t *wrapped);
bool aes_key_unwrap(const uint8_t kek[AES128_KEY], const uint8_t *wrapped,
                    size_t wrapped_size, uint8_t *plain);

#endif
