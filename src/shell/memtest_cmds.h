/*
 * memtest_cmds.h - `memtest [MB] [PASSES]` (root): a memory test of the
 * RAM that is free right now.
 *
 * It takes free pages from the page allocator (2 MiB at a time where it
 * can), writes patterns into them and reads them back: each page's own
 * address, checkerboards (0x55../0xAA.. and inverted), walking ones and
 * a pseudo-random sequence. A word that reads back wrong is a bad bit in
 * the RAM (or the memory controller): its physical address, what was
 * written and what came back are shown. The memory the kernel and the
 * running programs use is not tested - boot a memory tester from a stick
 * for that. Ctrl+C stops it; every page is given back either way.
 */
#ifndef SHELL_MEMTEST_CMDS_H
#define SHELL_MEMTEST_CMDS_H

#include <stddef.h>
#include <stdint.h>

enum memtest_pattern {
    MEMTEST_OWN_ADDRESS,
    MEMTEST_CHECKER,
    MEMTEST_CHECKER_INVERTED,
    MEMTEST_WALKING_ONES,
    MEMTEST_RANDOM,
    MEMTEST_PATTERNS
};

const char *memtest_pattern_name(enum memtest_pattern pattern);

/* The value pattern `pattern` puts in the word at physical address
 * `phys` (8-byte aligned), with `seed` for MEMTEST_RANDOM. */
uint64_t memtest_value(enum memtest_pattern pattern, uint64_t phys, uint64_t seed);

/* Fill `bytes` (a multiple of 8) at `p`, which is physical memory at
 * `phys`, then check it. memtest_check returns how many words are wrong
 * and, if any, the first one's physical address, expected and actual. */
void     memtest_fill(uint64_t *p, size_t bytes, uint64_t phys,
                      enum memtest_pattern pattern, uint64_t seed);
uint64_t memtest_check(const uint64_t *p, size_t bytes, uint64_t phys,
                       enum memtest_pattern pattern, uint64_t seed,
                       uint64_t *bad_phys, uint64_t *expected, uint64_t *actual);

void cmd_memtest(const char *args);
/* The command's work, for the tests: <0 refused or bad arguments, else
 * how many wrong words were found. */
int64_t memtest_run(const char *args);

#endif
