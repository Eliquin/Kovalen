/*
 * crc32.c - CRC-32 (polynomial 0xEDB88320, reflected), one byte at a time
 * with a 256-entry table computed on first use. See crc32.h.
 *
 * A CRC treats the data as one enormous binary number and computes its
 * remainder when divided by a fixed "polynomial". Any change of a few bits
 * changes the remainder, so it is an excellent check for accidental damage
 * (not for deliberate tampering - that needs cryptography).
 */
#include "lib/crc32.h"
#include <stdbool.h>

static uint32_t table[256];
static volatile bool table_ready;

static void build_table(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int bit = 0; bit < 8; bit++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    table_ready = true;     /* building twice at once is harmless: same values */
}

uint32_t crc32(uint32_t crc, const void *data, size_t length)
{
    if (!table_ready)
        build_table();
    const uint8_t *p = data;
    crc = ~crc;
    while (length--)
        crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
