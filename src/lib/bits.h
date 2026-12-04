/* bits.h - counting bits, without the POPCNT instruction (we build for
 * the oldest x86-64 CPUs, which lack it). */
#ifndef LIB_BITS_H
#define LIB_BITS_H

#include <stdint.h>
#include <stddef.h>

/* The number of 1 bits in v ("population count"): add neighbouring bits
 * in pairs, then the pairs in fours, ... then all eight bytes at once. */
static inline unsigned popcount64(uint64_t v)
{
    v = v - ((v >> 1) & 0x5555555555555555ull);
    v = (v & 0x3333333333333333ull) + ((v >> 2) & 0x3333333333333333ull);
    v = (v + (v >> 4)) & 0x0F0F0F0F0F0F0F0Full;
    return (unsigned)((v * 0x0101010101010101ull) >> 56);
}

/* The 1 bits in the first `bits` bits of a bitmap (bit 0 = byte 0, bit 0). */
static inline uint64_t count_ones(const uint8_t *map, uint64_t bits)
{
    uint64_t total = 0, i = 0, bytes = bits / 8;
    for (; i + 8 <= bytes; i += 8) {
        uint64_t word;
        __builtin_memcpy(&word, map + i, 8);
        total += popcount64(word);
    }
    for (; i < bytes; i++)
        total += popcount64(map[i]);
    if (bits % 8)
        total += popcount64(map[bytes] & ((1u << (bits % 8)) - 1));
    return total;
}

#endif
