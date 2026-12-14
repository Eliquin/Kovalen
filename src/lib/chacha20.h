/*
 * chacha20.h - the ChaCha20 block function (RFC 8439 section 2.3), the
 * core of the kernel's random generator (lib/random.c).
 *
 * One call turns a 256-bit key, a 32-bit block counter and a 96-bit
 * nonce into 64 bytes that look random to anyone without the key. Not a
 * cipher interface (nothing here encrypts data): the generator uses the
 * blocks as its output and its next key.
 */
#ifndef LIB_CHACHA20_H
#define LIB_CHACHA20_H

#include <stdint.h>

#define CHACHA20_KEY_SIZE   32
#define CHACHA20_NONCE_SIZE 12
#define CHACHA20_BLOCK_SIZE 64

void chacha20_block(const uint8_t key[CHACHA20_KEY_SIZE], uint32_t counter,
                    const uint8_t nonce[CHACHA20_NONCE_SIZE],
                    uint8_t out[CHACHA20_BLOCK_SIZE]);

#endif
