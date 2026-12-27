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
 * `transfer sums` command and the check against a list (TJ_CHECK, step
 * 4), which reads every line `b2sum` writes: the line above, the same
 * with " *" (binary mode, which means nothing here) before the path, and
 * the tag form `b2sum --tag` writes:
 *
 *     BLAKE2b (<path>) = <128 hex digits>
 *
 * ("BLAKE2b-512 (" as well), each escaped as above when it starts with a
 * backslash. A list is hostile input: anything else is refused, never
 * guessed at.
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

/* The longest line a list may have: a tag line with an escaped path,
 * with room to spare. A longer one is refused. */
#define TL_READ_MAX 1024

/* One line of a list, `len` bytes without its "\n" (a "\r" before it -
 * a list from Windows - is dropped): 1, with its checksum in `sum` and
 * its path in `path`; 0 for an empty line (skipped); -EINVAL for a line
 * that is not one of the forms above, a checksum that is not 128 hex
 * digits (other lengths of BLAKE2b are refused), or a path that is not
 * a clean relative one: empty, starting with '/', with an empty part,
 * "." or ".." (a leading "./" is dropped), or with a NUL; -ENAMETOOLONG
 * for a line longer than TL_READ_MAX or a path of TJ_PATH_MAX - 1 bytes
 * or more. */
int tl_parse(const char *line, size_t len, uint8_t sum[TJ_SUM_SIZE], char path[TJ_PATH_MAX]);

#endif
