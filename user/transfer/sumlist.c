/*
 * sumlist.c - checksum lists in the b2sum format; sumlist.h has the
 * format and why. (GNU coreutils' md5sum.c escapes a file name with "\\",
 * "\n" and, since 9.0, "\r", and marks the line with a leading
 * backslash; we write the same so `b2sum -c` reads our lists. Learned
 * from the coreutils manual, "md5sum invocation"; no code taken.)
 */
#include <errno.h>
#include <stdbool.h>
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

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static bool read_hex(const char *in, uint8_t sum[TJ_SUM_SIZE])
{
    for (size_t i = 0; i < TJ_SUM_SIZE; i++) {
        int hi = hex_value(in[2 * i]), lo = hex_value(in[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        sum[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

/* The path, unescaped when the line was marked, checked to be a clean
 * relative one (tj_path_ok on "/" and the path: the journal's own rule). */
static int read_path(const char *in, size_t len, bool escaped, char path[TJ_PATH_MAX])
{
    char full[TJ_PATH_MAX];
    size_t n = 0;
    full[n++] = '/';
    for (size_t i = 0; i < len; i++) {
        char c = in[i];
        if (c == '\0')
            return -EINVAL;
        if (escaped && c == '\\') {
            if (++i == len)
                return -EINVAL;
            c = in[i] == '\\' ? '\\' : in[i] == 'n' ? '\n' : in[i] == 'r' ? '\r' : 0;
            if (c == 0)
                return -EINVAL;
        } else if (!escaped && (c == '\n' || c == '\r')) {
            return -EINVAL;
        }
        if (n + 1 >= TJ_PATH_MAX)
            return -ENAMETOOLONG;
        full[n++] = c;
    }
    full[n] = '\0';
    /* "./a/./b" from a `find .`: the leading ones go. */
    size_t from = 1;
    while (full[from] == '.' && full[from + 1] == '/')
        from += 2;
    if (from > 1)                   /* (overlapping, to the left: in order) */
        for (size_t i = 0; i <= n - from; i++)
            full[1 + i] = full[from + i];
    if (full[1] == '\0' || !tj_path_ok(full))
        return -EINVAL;
    memcpy(path, full + 1, strlen(full + 1) + 1);
    return 1;
}

int tl_parse(const char *line, size_t len, uint8_t sum[TJ_SUM_SIZE], char path[TJ_PATH_MAX])
{
    if (len > TL_READ_MAX)
        return -ENAMETOOLONG;
    if (len > 0 && line[len - 1] == '\r')
        len--;
    if (len == 0)
        return 0;
    bool escaped = line[0] == '\\';
    if (escaped) {
        line++;
        len--;
    }
    const size_t hex = 2 * TJ_SUM_SIZE;
    static const char *const tags[] = { "BLAKE2b (", "BLAKE2b-512 (" };
    for (size_t t = 0; t < sizeof tags / sizeof tags[0]; t++) {
        size_t tl = strlen(tags[t]);
        if (len < tl || memcmp(line, tags[t], tl) != 0)
            continue;
        /* The checksum has a fixed length at the end: the path is what
         * lies between, whatever it holds (") = " included). */
        if (len < tl + 4 + hex || memcmp(line + len - hex - 4, ") = ", 4) != 0 ||
            !read_hex(line + len - hex, sum))
            return -EINVAL;
        return read_path(line + tl, len - hex - 4 - tl, escaped, path);
    }
    if (len < hex + 2 || line[hex] != ' ' || (line[hex + 1] != ' ' && line[hex + 1] != '*') ||
        !read_hex(line, sum))
        return -EINVAL;
    return read_path(line + hex + 2, len - hex - 2, escaped, path);
}
