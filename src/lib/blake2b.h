/*
 * blake2b.h - BLAKE2b-512 (RFC 7693), the hash the Limine bootloader uses
 * for the `#<hash>` suffix of the files it loads (limine.conf).
 *
 * Used by boot/verified_boot.c: the kernel checks once more, itself, that
 * every file the bootloader handed it has the hash the boot files' list
 * says. Only the unkeyed 64-byte form is needed (what `b2sum` prints).
 */
#ifndef LIB_BLAKE2B_H
#define LIB_BLAKE2B_H

#include <stdint.h>
#include <stddef.h>

#define BLAKE2B_SIZE  64                /* bytes of a digest */
#define BLAKE2B_BLOCK 128

struct blake2b {
    uint64_t h[8];
    uint64_t t[2];                      /* bytes hashed so far (128-bit)  */
    uint8_t  buffer[BLAKE2B_BLOCK];
    size_t   used;
};

void blake2b_init(struct blake2b *s);
void blake2b_update(struct blake2b *s, const void *data, size_t size);
void blake2b_final(struct blake2b *s, uint8_t out[BLAKE2B_SIZE]);
void blake2b(const void *data, size_t size, uint8_t out[BLAKE2B_SIZE]);

#endif
