/*
 * shim.h - what the host build of the kernel's parsers needs from "the
 * kernel" around them (tools/fuzz/storage/shim.c).
 *
 * The file systems, the partition table reader, the HID parser and the
 * ELF checker are compiled for the host exactly as they are, from src/,
 * with the kernel's own headers. The few kernel services they call -
 * kmalloc, block_read, mutexes, klog, the clock, the current user - are
 * replaced by small versions here: the heap is malloc (so AddressSanitizer
 * sees every allocation), a disk is a buffer in memory, a mutex does
 * nothing (one thread), klog prints only when FUZZ_VERBOSE is set.
 */
#ifndef FUZZ_STORAGE_SHIM_H
#define FUZZ_STORAGE_SHIM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "block/block.h"

/* A disk made of memory. `data` is `size` bytes (a whole number of
 * sectors is used; a partial last sector is ignored). Writes go into the
 * buffer unless read_only. */
struct fuzz_disk {
    struct block_device dev;
    uint8_t *data;
    size_t   size;
    uint64_t reads, writes;
};

void fuzz_disk_init(struct fuzz_disk *d, const char *name, uint8_t *data, size_t size,
                    bool read_only);

/* Inputs can describe a big, mostly empty disk compactly (see shim.c,
 * "SPARSE IMAGES"): expand one into a new malloc'd buffer. Returns false
 * if the input is not in that format; then use it as a plain image. */
bool fuzz_expand_image(const uint8_t *input, size_t size, uint8_t **image, size_t *image_size);

/* How many block-device users are outstanding: a file system that forgets
 * block_put_user (or takes none) shows up here. */
extern int fuzz_block_users;

/* For crash tests (tools/fuzz/storage/ext4_check.c): when set, every
 * block_write (after its checks) and block_sync goes to these instead -
 * which may hold writes back until the "disk" is synced, and drop them
 * when the "power" goes. */
extern int (*fuzz_write_hook)(struct fuzz_disk *d, uint64_t lba, size_t count,
                              const void *buffer);
extern int (*fuzz_sync_hook)(struct block_device *dev);

#endif
