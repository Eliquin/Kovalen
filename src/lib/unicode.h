/*
 * unicode.h - UTF-16 <-> UTF-8, for filesystems that store names in
 * UTF-16 (FAT long names, NTFS, exFAT). Kovalen itself uses UTF-8.
 */
#ifndef LIB_UNICODE_H
#define LIB_UNICODE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* UTF-16 (stops at `units` or a 0) to UTF-8 in out[size], '\0'-terminated.
 * Broken surrogate pairs become U+FFFD. False if it doesn't fit, or the
 * name is empty; with size 0 nothing is written at all. */
bool utf16_to_utf8(const uint16_t *in, size_t units, char *out, size_t size);

/* Make a file name read from a disk usable as ONE path component: a '/'
 * would make it look like a path, "." or ".." would let a tree walk (`rm
 * -r`, a file manager) go up instead of down, control characters garble
 * the console. Those become '_' (and "", ".", ".." become "_"). The name
 * must have room for at least 2 bytes. */
void name_make_safe(char *name);

/* `length` bytes of UTF-8 to UTF-16 in out[max_units]. -EINVAL for
 * malformed UTF-8, -ENAMETOOLONG if it doesn't fit. */
int utf8_to_utf16(const char *s, size_t length, uint16_t *out, size_t max_units,
                  size_t *units);

#endif
