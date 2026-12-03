/*
 * string.h - basic memory and text functions.
 *
 * Normally these come from the C standard library (libc). We have no libc,
 * so we write our own. GCC also EXPECTS memcpy/memset/memmove/memcmp to exist
 * and may call them on its own (e.g. to copy a big struct), so they are
 * required even if we never call them ourselves.
 */
#ifndef LIB_STRING_H
#define LIB_STRING_H

#include <stddef.h>   /* size_t - these few headers come with the compiler */

void  *memcpy(void *dest, const void *src, size_t n);
void  *memset(void *dest, int value, size_t n);
void  *memmove(void *dest, const void *src, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
/* The first byte equal to `value` in s[0..n), or NULL. */
void  *memchr(const void *s, int value, size_t n);

/*
 * Let the compiler expand small, constant-size copies inline. Freestanding
 * builds (-ffreestanding implies -fno-builtin) otherwise CALL memcpy even
 * for `memcpy(&value, p, 8)` - a function call plus a rep movsb start-up
 * of ~30 cycles for what is one mov instruction. Through the builtins GCC
 * inlines what it can (general registers only in the kernel: -mno-sse)
 * and still calls our functions for everything else. string.c itself
 * defines LIB_STRING_IMPL so it can define the real functions.
 */
#ifndef LIB_STRING_IMPL
#define memcpy(d, s, n)  __builtin_memcpy((d), (s), (n))
#define memset(d, v, n)  __builtin_memset((d), (v), (n))
#define memmove(d, s, n) __builtin_memmove((d), (s), (n))
#endif

size_t strlen(const char *s);
size_t strnlen(const char *s, size_t max);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
size_t strlcpy(char *dest, const char *src, size_t size);
/* First / last occurrence of character c in s (NULL if absent). */
char  *strchr(const char *s, int c);
char  *strstr(const char *haystack, const char *needle);
char  *strrchr(const char *s, int c);

#endif
