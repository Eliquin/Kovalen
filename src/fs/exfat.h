/* exfat.h - reading exFAT volumes (read-only). See exfat.c. */
#ifndef FS_EXFAT_H
#define FS_EXFAT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct block_device;
struct filesystem;

/* Does the device hold an exFAT volume? (boot sector check only) */
bool exfat_probe(struct block_device *dev);

/* Mount it, read-only: *out is ready for vfs_mount(). */
int exfat_mount(struct block_device *dev, struct filesystem **out);

/* Expand the compressed upcase table (`units` 16-bit values) into a full
 * 65536-entry table. For the tests. */
int exfat_expand_upcase(const uint16_t *in, size_t units, uint16_t *table);

#endif
