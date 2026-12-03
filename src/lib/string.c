/*
 * string.c - our own versions of the classic C memory/text functions.
 *
 * PERFORMANCE NOTE
 * memcpy and memset are called constantly (copying buffers, clearing pages,
 * scrolling the screen), so they are worth making fast. Modern x86 CPUs have
 * a feature called "ERMS" (Enhanced REP MOVSB/STOSB): the single instructions
 * "rep movsb" (copy RCX bytes from [RSI] to [RDI]) and "rep stosb" (fill RCX
 * bytes at [RDI] with AL) are implemented in the CPU's microcode and copy
 * whole cache lines at a time. For most sizes they are as fast as a
 * hand-written SIMD loop, and they are tiny and easy to read.
 */
#define LIB_STRING_IMPL     /* define the real functions, not the builtin aliases */
#include "lib/string.h"
#include <stdint.h>

/* Copy n bytes from src to dest. The two areas must not overlap. */
void *memcpy(void *dest, const void *src, size_t n)
{
    void *original_dest = dest;
    /*
     * "+D", "+S", "+c": the instruction reads AND changes RDI, RSI and RCX,
     * so we tell the compiler those variables are both input and output.
     * "memory": the instruction writes memory the compiler can't see.
     */
    __asm__ volatile ("rep movsb"
                      : "+D"(dest), "+S"(src), "+c"(n)
                      :
                      : "memory");
    return original_dest;
}

/* Fill n bytes at dest with the same byte value. */
void *memset(void *dest, int value, size_t n)
{
    void *original_dest = dest;
    __asm__ volatile ("rep stosb"
                      : "+D"(dest), "+c"(n)
                      : "a"(value)
                      : "memory");
    return original_dest;
}

/* Like memcpy, but safe even if the two areas overlap. */
void *memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;

    if (d == s || n == 0)
        return dest;

    if (d < s || d >= s + n) {
        /* No harmful overlap: copying front to back is safe. */
        return memcpy(dest, src, n);
    }

    /*
     * dest is inside [src, src+n): copying forwards would overwrite bytes
     * we haven't read yet. The work must go from the END backwards.
     *
     * Fast way: copy the area in blocks of `gap` = dest - src bytes, last
     * block first. A block of at most `gap` bytes never overlaps its own
     * destination, so each one is an ordinary (fast, forward) memcpy; and
     * going from the end, no block overwrites source bytes still to be
     * read. Worth it once blocks are big enough for rep movsb to stream
     * (the CPU's fast-string microcode works FORWARDS only).
     */
    size_t gap = (size_t)(d - s);
    if (gap >= 64) {
        size_t left = n;
        while (left > 0) {
            size_t block = left < gap ? left : gap;
            left -= block;
            memcpy(d + left, s + left, block);
        }
        return dest;
    }

    /*
     * Small gap (e.g. inserting one character in a line): set the
     * "direction flag" (std) so rep movsb walks DOWN through memory,
     * starting at the last byte. Always clear it again (cld): the C
     * compiler assumes it is 0.
     */
    const uint8_t *s_last = s + n - 1;
    uint8_t *d_last = d + n - 1;
    __asm__ volatile ("std\n"
                      "rep movsb\n"
                      "cld"
                      : "+D"(d_last), "+S"(s_last), "+c"(n)
                      :
                      : "memory");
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

/* The first byte equal to `value` among the first n bytes, or NULL. */
void *memchr(const void *s, int value, size_t n)
{
    const uint8_t *p = s;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == (uint8_t)value)
            return (void *)(p + i);
    }
    return NULL;
}

/* Length of a text string. C strings end with a zero byte ('\0'). */
size_t strlen(const char *s)
{
    size_t len = 0;
    while (s[len] != '\0')
        len++;
    return len;
}

/* Like strlen, but never looks at more than max bytes. Safe for buffers
 * that might be missing their terminating zero. */
size_t strnlen(const char *s, size_t max)
{
    size_t len = 0;
    while (len < max && s[len] != '\0')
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

/*
 * Copy a string into a buffer of `size` bytes, ALWAYS ending it with '\0'
 * (unlike the dangerous classic strncpy). If the text doesn't fit, it is cut
 * off. Returns the length of src, so the caller can detect cutting:
 *     if (strlcpy(buf, text, sizeof buf) >= sizeof buf) -> it was cut
 */
size_t strlcpy(char *dest, const char *src, size_t size)
{
    size_t src_len = strlen(src);
    if (size > 0) {
        size_t copy = src_len < size - 1 ? src_len : size - 1;
        memcpy(dest, src, copy);
        dest[copy] = '\0';
    }
    return src_len;
}

char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c)
            return (char *)s;
        if (*s == '\0')
            return NULL;
    }
}

/* The first place `needle` occurs in `haystack`, or NULL. An empty needle
 * is found at the start. Simple O(n*m): our strings are short. */
char *strstr(const char *haystack, const char *needle)
{
    size_t n = strlen(needle);
    for (; *haystack != '\0'; haystack++)
        if (strncmp(haystack, needle, n) == 0)
            return (char *)haystack;
    return n == 0 ? (char *)haystack : NULL;
}

char *strrchr(const char *s, int c)
{
    const char *found = NULL;
    for (;; s++) {
        if (*s == (char)c)
            found = s;
        if (*s == '\0')
            return (char *)found;
    }
}
