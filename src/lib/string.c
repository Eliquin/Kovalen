/*
 * string.c - our own versions of the classic C memory/text functions.
 *
 * PERFORMANCE NOTE
 * memcpy, memset and memmove are called constantly (copying buffers,
 * clearing pages, scrolling the screen), so they are worth making fast -
 * on real CPUs AND under emulation, where Kovalen spends most of its life
 * (QEMU without hardware virtualisation, and every test run).
 *
 * The obvious tiny version is `rep movsb` / `rep stosb`: on modern CPUs
 * ("ERMS") the microcode moves whole cache lines at a time. But an
 * emulator executes a `rep movsb` one BYTE per step, about ten times
 * slower than a loop of 8-byte moves, and slower still than 16-byte SSE
 * moves, which it translates into the host's own vector instructions.
 * (Debt K10: a terminal scrolling a full screen spent most of its time
 * here.) So this file copies in big pieces:
 *
 *   user programs   16-byte SSE loads and stores, four per loop turn
 *                   (programs may use SSE: the kernel saves those registers
 *                   for every thread; the compiler defines __SSE2__)
 *   the kernel      `rep movsq` / `rep stosq` for the 8-byte words, then
 *                   the few bytes left (the kernel is built without SSE:
 *                   its interrupt handlers don't save those registers)
 *
 * Short copies (under 16 bytes) use a few overlapping word moves instead
 * of a loop. Every piece is read with an unaligned, "may_alias" type, so
 * any address works and the compiler can't assume anything about what
 * the bytes are; -fno-tree-loop-distribute-patterns (in the GNUmakefile)
 * keeps it from turning these very loops back into calls to memcpy.
 * tests/host/string_test.c checks all three against simple byte loops
 * for every size and alignment up to a few hundred bytes, and overlaps
 * in both directions; since G8c also random sizes up to 1 MiB, offsets
 * and overlaps on exactly-sized blocks, with the address and undefined
 * behaviour sanitizers watching every byte read and written.
 */
#define LIB_STRING_IMPL     /* define the real functions, not the builtin aliases */
#include "lib/string.h"
#include <stdint.h>

typedef uint64_t u64_any __attribute__((may_alias, aligned(1)));
typedef uint32_t u32_any __attribute__((may_alias, aligned(1)));
typedef uint16_t u16_any __attribute__((may_alias, aligned(1)));
#if defined(__SSE2__)
typedef char v16_any __attribute__((vector_size(16), may_alias, aligned(1)));
#endif

/*
 * Copy n <= 16 bytes with at most two (possibly overlapping) loads per
 * size class, all loads before all stores - so it is also correct when
 * the areas overlap, which memmove relies on.
 */
static inline void copy_small(uint8_t *d, const uint8_t *s, size_t n)
{
    if (n >= 8) {
        uint64_t a = *(const u64_any *)s, b = *(const u64_any *)(s + n - 8);
        *(u64_any *)d = a;
        *(u64_any *)(d + n - 8) = b;
    } else if (n >= 4) {
        uint32_t a = *(const u32_any *)s, b = *(const u32_any *)(s + n - 4);
        *(u32_any *)d = a;
        *(u32_any *)(d + n - 4) = b;
    } else if (n >= 2) {
        uint16_t a = *(const u16_any *)s, b = *(const u16_any *)(s + n - 2);
        *(u16_any *)d = a;
        *(u16_any *)(d + n - 2) = b;
    } else if (n == 1) {
        *d = *s;
    }
}

/* Copy n > 16 bytes FORWARDS: safe when dest is below src even if they
 * overlap (each piece is loaded before it is stored, and later pieces
 * lie higher). */
static void copy_forward(uint8_t *d, const uint8_t *s, size_t n)
{
#if defined(__SSE2__)
    const uint8_t *s_end = s + n;
    uint8_t *d_end = d + n;
    v16_any tail = *(const v16_any *)(s_end - 16);  /* the last 16, saved first */
    while (n >= 64) {
        v16_any a = *(const v16_any *)s, b = *(const v16_any *)(s + 16);
        v16_any c = *(const v16_any *)(s + 32), e = *(const v16_any *)(s + 48);
        *(v16_any *)d = a;
        *(v16_any *)(d + 16) = b;
        *(v16_any *)(d + 32) = c;
        *(v16_any *)(d + 48) = e;
        s += 64;
        d += 64;
        n -= 64;
    }
    while (n > 16) {
        *(v16_any *)d = *(const v16_any *)s;
        s += 16;
        d += 16;
        n -= 16;
    }
    *(v16_any *)(d_end - 16) = tail;                /* 1..16 bytes, overlapping */
#else
    size_t words = n / 8;
    __asm__ volatile ("rep movsq"
                      : "+D"(d), "+S"(s), "+c"(words)
                      :
                      : "memory");
    /* rep movsq left d and s just after the last word. */
    for (size_t left = n % 8; left > 0; left--)
        *d++ = *s++;
#endif
}

/* Copy n > 16 bytes BACKWARDS, last piece first: safe when dest is above
 * src even if they overlap (the mirror image of copy_forward). */
static void copy_backward(uint8_t *d, const uint8_t *s, size_t n)
{
#if defined(__SSE2__)
    v16_any head = *(const v16_any *)s;             /* the first 16, saved first */
    uint8_t *d_start = d;
    while (n > 16) {
        n -= 16;
        *(v16_any *)(d + n) = *(const v16_any *)(s + n);
    }
    *(v16_any *)d_start = head;
#else
    uint64_t head = *(const u64_any *)s;
    uint8_t *d_start = d;
    while (n > 8) {
        n -= 8;
        *(u64_any *)(d + n) = *(const u64_any *)(s + n);
    }
    *(u64_any *)d_start = head;                     /* covers the first 1..8 */
#endif
}

/* Copy n bytes from src to dest. The two areas must not overlap. */
void *memcpy(void *dest, const void *src, size_t n)
{
    if (n <= 16)
        copy_small(dest, src, n);
    else
        copy_forward(dest, src, n);
    return dest;
}

/* Like memcpy, but safe even if the two areas overlap. */
void *memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;
    /* Which way to copy is decided on the addresses as INTEGERS (G8c): C
     * defines < between pointers only within one object, and the two
     * areas of a memmove are often different ones - a compiler may assume
     * the comparison it can't define never happens. (d - s) as an
     * unsigned number is below n exactly when d lies inside [s, s + n):
     * then the front of the source would be overwritten before it is
     * read, so the copy goes back first; in every other case - d below
     * s, or the two apart - front first is safe. One comparison, no
     * s + n that could wrap. */
    uintptr_t distance = (uintptr_t)d - (uintptr_t)s;
    if (distance == 0 || n == 0)
        return dest;
    if (n <= 16)
        copy_small(d, s, n);            /* loads all before storing */
    else if (distance >= n)
        copy_forward(d, s, n);          /* dest below (or apart): front first */
    else
        copy_backward(d, s, n);         /* dest inside src: back first */
    return dest;
}

/* Fill n bytes with `value`. */
void *memset(void *dest, int value, size_t n)
{
    uint8_t *d = dest;
    uint64_t pattern = 0x0101010101010101ull * (uint8_t)value;
    if (n < 16) {
        if (n >= 8) {
            *(u64_any *)d = pattern;
            *(u64_any *)(d + n - 8) = pattern;
        } else if (n >= 4) {
            *(u32_any *)d = (uint32_t)pattern;
            *(u32_any *)(d + n - 4) = (uint32_t)pattern;
        } else {
            for (size_t i = 0; i < n; i++)
                d[i] = (uint8_t)value;
        }
        return dest;
    }
#if defined(__SSE2__)
    v16_any v;
    for (int i = 0; i < 16; i++)
        v[i] = (char)value;
    uint8_t *end = d + n;
    while (n >= 64) {
        *(v16_any *)d = v;
        *(v16_any *)(d + 16) = v;
        *(v16_any *)(d + 32) = v;
        *(v16_any *)(d + 48) = v;
        d += 64;
        n -= 64;
    }
    while (n > 16) {
        *(v16_any *)d = v;
        d += 16;
        n -= 16;
    }
    *(v16_any *)(end - 16) = v;
#else
    uint8_t *end = d + n;
    size_t words = n / 8;
    __asm__ volatile ("rep stosq"
                      : "+D"(d), "+c"(words)
                      : "a"(pattern)
                      : "memory");
    *(u64_any *)(end - 8) = pattern;    /* the last 0..7 bytes, overlapping */
#endif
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
