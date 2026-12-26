/*
 * sumlist.c - checksum lists in the b2sum format; sumlist.h has the
 * format and why. (GNU coreutils' md5sum.c escapes a file name with "\\",
 * "\n" and, since 9.0, "\r", and marks the line with a leading
 * backslash; we write the same so `b2sum -c` reads our lists. Learned
 * from the coreutils manual, "md5sum invocation"; no code taken.)
 */
#include <errno.h>
#include <string.h>

#include "transfer/sumlist.h"

int tl_line(const uint8_t sum[TJ_SUM_SIZE], const char *path, char *out, size_t size)
{
    static const char hex[] = "0123456789abcdef";
    if (path == NULL || path[0] == '\0')
        return -EINVAL;
    bool escape = false;            /* (Kovalen's libc has no strpbrk) */
    for (const char *p = path; *p != '\0'; p++)
        escape |= *p == '\\' || *p == '\n' || *p == '\r';
    size_t n = 0;
#define PUT(ch) do { if (n + 1 >= size) return -ENAMETOOLONG; out[n++] = (ch); } while (0)
    if (escape)
        PUT('\\');
    for (size_t i = 0; i < TJ_SUM_SIZE; i++) {
        PUT(hex[sum[i] >> 4]);
        PUT(hex[sum[i] & 15]);
    }
    PUT(' ');
    PUT(' ');
    for (const char *p = path; *p != '\0'; p++) {
        if (escape && (*p == '\\' || *p == '\n' || *p == '\r')) {
            PUT('\\');
            PUT(*p == '\\' ? '\\' : *p == '\n' ? 'n' : 'r');
        } else {
            PUT(*p);
        }
    }
    PUT('\n');
#undef PUT
    out[n] = '\0';
    return (int)n;
}
