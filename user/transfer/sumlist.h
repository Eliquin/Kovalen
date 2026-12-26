/*
 * sumlist.h - checksum lists in the b2sum format (TR5; docs/TRANSFERS.md
 * section 15; the owner's answer: "b2sum format").
 *
 * A job's checksums (TX_SUMS) become a list anyone can check: GNU
 * coreutils' `b2sum -c LIST` (run in the job's destination folder), and
 * the common Windows tools that read the same lines. One line a file:
 *
 *     <128 hex digits of BLAKE2b-512><two spaces><path>\n
 *
 * the path relative to the folder the list is checked in. A path with a
 * backslash, a newline or a carriage return can't be written plainly: as
 * GNU b2sum does, such a line starts with a backslash and the path has
 * "\\", "\n" and "\r" in their place.
 *
 * One implementation for the Transfers window (Save checksums), the
 * `transfer sums` command and, in step 4, the check against a list.
 */
#ifndef TRANSFER_SUMLIST_H
#define TRANSFER_SUMLIST_H

#include <stddef.h>
#include <stdint.h>
#include "transfer/journal.h"      /* TJ_SUM_SIZE, TJ_PATH_MAX (host-safe) */

/* The longest line: an escaped path doubles at worst. */
#define TL_LINE_MAX (1 + 2 * TJ_SUM_SIZE + 2 + 2 * TJ_PATH_MAX + 2)

/* The line for `path` with `sum` (ending in "\n", NUL-terminated) into
 * `out`: its length; -EINVAL for an empty path, -ENAMETOOLONG when it
 * doesn't fit in `size`. */
int tl_line(const uint8_t sum[TJ_SUM_SIZE], const char *path, char *out, size_t size);

#endif
