/* ntfs.h - reading Windows NTFS volumes (read-only). See ntfs.c. */
#ifndef FS_NTFS_H
#define FS_NTFS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct block_device;
struct filesystem;

/* Does the device hold an NTFS volume? (boot sector check only) */
bool ntfs_probe(struct block_device *dev);

/* Mount it, read-only: *out is ready for vfs_mount(). */
int ntfs_mount(struct block_device *dev, struct filesystem **out);

/* The LZNT1 decompressor, for the tests. Returns the bytes produced. */
size_t ntfs_lznt1_decompress(const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size);

#endif
