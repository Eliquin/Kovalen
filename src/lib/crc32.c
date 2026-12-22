/*
 * crc32.c - CRC-32 (polynomial 0xEDB88320, reflected) and CRC-32C
 * (0x82F63B78, reflected), one byte at a time with a 256-entry table per
 * polynomial. See crc32.h.
 *
 * A CRC treats the data as one enormous binary number and computes its
 * remainder when divided by a fixed "polynomial". Any change of a few bits
 * changes the remainder, so it is an excellent check for accidental damage
 * (not for deliberate tampering - that needs cryptography).
 *
 * The tables are compile-time constants in crc32_table.h (K442: they used
 * to be built on first use, and two first callers could race).
 */
#include "lib/crc32.h"
#include "lib/crc32_table.h"

uint32_t crc32(uint32_t crc, const void *data, size_t length)
{
    const uint8_t *p = data;
    crc = ~crc;
    while (length--)
        crc = crc32_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint32_t crc32c_raw(uint32_t crc, const void *data, size_t length)
{
    const uint8_t *p = data;
    while (length--)
        crc = crc32c_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return crc;
}
