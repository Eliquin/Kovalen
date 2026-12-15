/*
 * path_join.h - build a path with printf formatting, checked (G8 item 7,
 * PLAN.md).
 *
 * The kernel builds paths everywhere ("%s/%s", HOME_PATH "/%s/Settings")
 * into FILE_PATH_MAX buffers. ksnprintf cuts what doesn't fit, and a cut
 * path is still a path - of something else: "/home/alice/Settings/a-very-
 * long-name" cut short can name a file that exists and is not the one
 * meant, and the operation then works on it. path_join says so instead:
 * -ENAMETOOLONG, and `out` left EMPTY, so a caller that forgot to look
 * gets -ENOENT from the VFS rather than the wrong file. Every path built
 * in src/session and src/security goes through it; messages for the log
 * or the screen may still be cut (ksnprintf).
 */
#ifndef LIB_PATH_JOIN_H
#define LIB_PATH_JOIN_H

#include <stddef.h>
#include "lib/format.h"

/* Format into `out` (`size` bytes, more than 0). 0, or -ENAMETOOLONG with
 * out[0] == '\0' when the whole text does not fit (its '\0' included),
 * or -EINVAL for a size of 0. */
int path_join(char *out, size_t size, const char *format, ...) KPRINTF_FORMAT(3, 4);

#endif
