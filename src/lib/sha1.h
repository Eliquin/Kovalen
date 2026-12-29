/*
 * sha1.h - SHA-1, HMAC-SHA-1 and PBKDF2-HMAC-SHA-1.
 *
 * WHY AN OLD HASH?
 * SHA-1 is broken for signatures (two documents with the same hash can be
 * made), but WPA2 was designed in 2004 around it and every Wi-Fi access
 * point still speaks it:
 *   - the PSK is PBKDF2-HMAC-SHA-1(passphrase, SSID, 4096 rounds),
 *   - the session keys come from a PRF built on HMAC-SHA-1,
 *   - the 4-way handshake messages are signed with HMAC-SHA-1 (a "MIC").
 * HMAC does not rely on the property that is broken, so this use is still
 * considered safe. Nothing else in Kovalen should use SHA-1; passwords use
 * SHA-256 (lib/sha256.h).
 */
#ifndef LIB_SHA1_H
#define LIB_SHA1_H

#include <stdint.h>
#include <stddef.h>

#define SHA1_SIZE  20                   /* bytes of a digest */
#define SHA1_BLOCK 64

struct sha1 {
    uint32_t state[5];
    uint64_t length;                    /* bytes hashed so far */
    uint8_t  buffer[SHA1_BLOCK];
    size_t   used;
};

void sha1_init(struct sha1 *s);
void sha1_update(struct sha1 *s, const void *data, size_t size);
void sha1_final(struct sha1 *s, uint8_t out[SHA1_SIZE]);
void sha1(const void *data, size_t size, uint8_t out[SHA1_SIZE]);

void hmac_sha1(const void *key, size_t key_size, const void *data, size_t size,
               uint8_t out[SHA1_SIZE]);

/* HMAC over several pieces, as if they were one buffer (avoids a copy
 * when a message is a label, a zero byte, data and a counter). */
void hmac_sha1_vector(const void *key, size_t key_size, size_t count,
                      const void *const pieces[], const size_t sizes[],
                      uint8_t out[SHA1_SIZE]);

/* `out_size` bytes of key from the password and salt (RFC 8018). 0, or
 * -EINVAL (nothing written) for 0 iterations or an `out_size` past 2^32 - 1
 * blocks, which would wrap the block counter (K887). */
int pbkdf2_sha1(const void *password, size_t password_size, const void *salt,
                size_t salt_size, uint32_t iterations, uint8_t *out, size_t out_size)
    __attribute__((warn_unused_result));

#endif
