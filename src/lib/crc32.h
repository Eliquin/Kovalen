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

#endif
