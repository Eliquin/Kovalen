/*
 * crc32.h - the CRC-32 checksum (the same one as zip files and Ethernet).
 * GPT partition tables protect themselves with it: if a sector of the
 * table is damaged, the checksum no longer matches and we notice.
 */
#ifndef LIB_CRC32_H
#define LIB_CRC32_H

#include <stdint.h>
#include <stddef.h>

/* Checksum of `length` bytes. To continue a checksum over more data, pass
 * the previous result as `crc` (start with 0). */
uint32_t crc32(uint32_t crc, const void *data, size_t length);

/* CRC-32C (Castagnoli, polynomial 0x82F63B78, reflected), the checksum
 * ext4 protects its metadata with. RAW: no inversion before or after, so
 * the caller chooses the start value and keeps the result as it is -
 * the way ext4 chains it (start with ~0 over the volume's UUID, then go
 * on over each object). The usual CRC-32C of a buffer is
 * ~crc32c_raw(~0u, data, length). */
uint32_t crc32c_raw(uint32_t crc, const void *data, size_t length);

#endif
