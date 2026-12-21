/*
 * mm/memtest.h - a test of the RAM that is free right now: the patterns,
 * and one step of the test for SYS_STATS's STATS_MEMTEST (abi/stats.h;
 * root's `memtest` program, G8d stage 4).
 *
 * A step takes free pages from the page allocator (2 MiB at a time where it
 * can), writes one pattern into ALL of them before reading any back - far
 * more than the processor's caches hold, so the reads come from the RAM
 * itself - and gives every page back. The patterns: each word's own
 * address, checkerboards (0x55../0xAA.. and inverted), walking ones and a
 * pseudo-random sequence. A word that reads back wrong is a bad bit in the
 * RAM (or the memory controller). The memory the kernel and the running
 * programs use is not tested - boot a memory tester from a stick for that.
 */
#ifndef MM_MEMTEST_H
#define MM_MEMTEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/stats.h"

enum memtest_pattern {
    MEMTEST_OWN_ADDRESS,
    MEMTEST_CHECKER,
    MEMTEST_CHECKER_INVERTED,
    MEMTEST_WALKING_ONES,
    MEMTEST_RANDOM,
    MEMTEST_PATTERNS
};
_Static_assert(MEMTEST_PATTERNS == STATS_MEMTEST_PATTERNS &&
               MEMTEST_RANDOM == STATS_MEMTEST_RANDOM &&
               MEMTEST_WALKING_ONES == STATS_MEMTEST_WALKING_ONES &&
               MEMTEST_CHECKER_INVERTED == STATS_MEMTEST_CHECKER_INVERTED &&
               MEMTEST_CHECKER == STATS_MEMTEST_CHECKER, "the patterns are the ABI's");

const char *memtest_pattern_name(enum memtest_pattern pattern);

/* The value pattern `pattern` puts in the word at physical address
 * `phys` (8-byte aligned), with `seed` for MEMTEST_RANDOM. */
uint64_t memtest_value(enum memtest_pattern pattern, uint64_t phys, uint64_t seed);

/* A 64-bit mix (splitmix64's finaliser), for the next seed. */
uint64_t memtest_mix(uint64_t x);

/* Fill `bytes` (a multiple of 8) at `p`, which is physical memory at
 * `phys`, then check it. memtest_check returns how many words are wrong
 * and, if any, the first one's physical address, expected and actual. */
void     memtest_fill(uint64_t *p, size_t bytes, uint64_t phys,
                      enum memtest_pattern pattern, uint64_t seed);
uint64_t memtest_check(const uint64_t *p, size_t bytes, uint64_t phys,
                       enum memtest_pattern pattern, uint64_t seed,
                       uint64_t *bad_phys, uint64_t *expected, uint64_t *actual);

/* One step (abi/stats.h STATS_MEMTEST): io->mib, pattern and seed in, the
 * rest filled. `stop` (may be NULL) is asked now and then: true ends the
 * step early with -EINTR. Every page is given back either way. 0, or
 * -EINVAL (pattern, reserved), -ENOMEM (too little to spare, or no room
 * for the list of blocks), -EINTR. */
int memtest_step(struct stats_memtest *io, bool (*stop)(void));

#endif
