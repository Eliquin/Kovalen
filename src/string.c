/*
 * string.c - our own versions of the classic C memory/text functions.
 * These are written as simply as possible, not as fast as possible.
 */
#include "string.h"
#include <stdint.h>

/* Copy n bytes from src to dest. The two areas must not overlap. */
void *memcpy(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
    return dest;
}

/* Fill n bytes at dest with the same byte value. */
void *memset(void *dest, int value, size_t n)
{
    uint8_t *d = dest;
    for (size_t i = 0; i < n; i++)
        d[i] = (uint8_t)value;
    return dest;
}

/* Like memcpy, but safe even if the two areas overlap. */
void *memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;
    if (d < s) {
        /* Destination is before source: copy front to back. */
        for (size_t i = 0; i < n; i++)
            d[i] = s[i];
    } else if (d > s) {
        /* Destination is after source: copy back to front, so we never
         * overwrite bytes we still need to read. */
        for (size_t i = n; i > 0; i--)
            d[i - 1] = s[i - 1];
    }
    return dest;
}

/* Compare n bytes. Returns 0 if equal, <0 or >0 otherwise. */
int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *p = a, *q = b;
    for (size_t i = 0; i < n; i++) {
        if (p[i] != q[i])
            return p[i] < q[i] ? -1 : 1;
    }
    return 0;
}

/* Length of a text string. C strings end with a zero byte ('\0'). */
size_t strlen(const char *s)
{
    size_t len = 0;
    while (s[len] != '\0')
        len++;
    return len;
}

/* Compare two strings. Returns 0 if they are identical. */
int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

/* Like strcmp, but only looks at the first n characters. */
int strncmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i] || a[i] == '\0')
            return (unsigned char)a[i] - (unsigned char)b[i];
    }
    return 0;
}
