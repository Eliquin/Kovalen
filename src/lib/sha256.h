/*
 * sha256.h - SHA-256, HMAC-SHA-256 and PBKDF2-HMAC-SHA-256.
 *
 * Used for passwords (proc/accounts.c). A password is never stored: what
 * is stored is PBKDF2(password, salt, iterations) - a "key derivation"
 * that runs HMAC-SHA-256 tens of thousands of times. Checking a password
 * at login costs a fraction of a second; trying a billion guesses
 * against a stolen accounts file costs years. The random salt makes the
 * same password give different hashes for different accounts, so one
 * precomputed table can't crack them all.
 */
#ifndef LIB_SHA256_H
#define LIB_SHA256_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SHA256_SIZE  32                 /* bytes of a digest */
#define SHA256_BLOCK 64

struct sha256 {
    uint32_t state[8];
    uint64_t length;                    /* bytes hashed so far */
    uint8_t  buffer[SHA256_BLOCK];
    size_t   used;
};

void sha256_init(struct sha256 *s);
void sha256_update(struct sha256 *s, const void *data, size_t size);
void sha256_final(struct sha256 *s, uint8_t out[SHA256_SIZE]);
void sha256(const void *data, size_t size, uint8_t out[SHA256_SIZE]);

void hmac_sha256(const void *key, size_t key_size, const void *data, size_t size,
                 uint8_t out[SHA256_SIZE]);

/* `out_size` bytes of key from the password and salt (RFC 8018). 0, or
 * -EINVAL (nothing written) for 0 iterations or an `out_size` past 2^32 - 1
 * blocks, which would wrap the block counter (K887). */
int pbkdf2_sha256(const void *password, size_t password_size, const void *salt,
                  size_t salt_size, uint32_t iterations, uint8_t *out, size_t out_size)
    __attribute__((warn_unused_result));

/* Compare without an early exit, so the time taken says nothing about
 * where two secrets differ. */
bool constant_time_equal(const void *a, const void *b, size_t size);

/* Overwrite a secret (the compiler may not skip it). */
void secure_zero(void *p, size_t size);

/* Overwrite the `size` bytes of stack just below the caller's frame
 * (at most SECURE_STACK_SCRUB_MAX): the dead frames of what it called,
 * register spills included (K887). Called by the hashes' final step and
 * the software AES paths before they return. */
#define SECURE_STACK_SCRUB_MAX 2048
void secure_stack_scrub(size_t size);

#endif
