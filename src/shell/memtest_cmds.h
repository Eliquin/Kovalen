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
 * The patterns are mm/memtest.h's; the `memtest` program uses the same
 * through STATS_MEMTEST (G8d stage 4).
 */
#ifndef SHELL_MEMTEST_CMDS_H
#define SHELL_MEMTEST_CMDS_H

#include <stddef.h>
#include <stdint.h>
#include "mm/memtest.h"

void cmd_memtest(const char *args);
/* The command's work, for the tests: <0 refused or bad arguments, else
 * how many wrong words were found. */
int64_t memtest_run(const char *args);

#endif
