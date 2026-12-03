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
