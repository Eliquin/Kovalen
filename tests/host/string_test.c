/*
 * string_test.c - checks LearnOS's memcpy, memmove and memset
 * (src/lib/string.c) on the build machine, against plain byte loops.
 *
 * The GNUmakefile compiles string.c twice for the host - once with SSE2
 * (the user programs' path) and once without (the kernel's `rep movsq`
 * path) - renames every symbol in it with an `lo_` prefix (objcopy
 * --prefix-symbols), so they can't clash with the host's C library, and
 * links each copy with this file. Every size from 0 to 300 bytes is tried
 * at every source and destination alignment from 0 to 15, and memmove
 * also with overlaps in both directions at every distance up to 40 and a
 * few large ones. The bytes around the destination must stay untouched.
 *
 * Exit code 0 = all passed; otherwise the first mismatch is printed.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *lo_memcpy(void *dest, const void *src, size_t n);
void *lo_memmove(void *dest, const void *src, size_t n);
void *lo_memset(void *dest, int value, size_t n);

#define MAX_SIZE 300
#define AREA     (MAX_SIZE + 64 + 64)

static uint8_t source[AREA], actual[AREA], expected[AREA];

static void fill(uint8_t *area, size_t size, unsigned seed)
{
    for (size_t i = 0; i < size; i++) {
        seed = seed * 1103515245u + 12345u;
        area[i] = (uint8_t)(seed >> 16);
    }
}

static int compare(const char *what, size_t n, size_t a, size_t b)
{
    for (size_t i = 0; i < AREA; i++)
        if (actual[i] != expected[i]) {
            printf("string_test: %s n=%zu align %zu/%zu: byte %zu is %02x, expected %02x\n",
                   what, n, a, b, i, actual[i], expected[i]);
            return 1;
        }
    return 0;
}

static int test_copy_and_set(void)
{
    for (size_t n = 0; n <= MAX_SIZE; n++)
        for (size_t sa = 0; sa < 16; sa++)
            for (size_t da = 0; da < 16; da++) {
                fill(source, AREA, (unsigned)(n * 7 + sa));
                fill(actual, AREA, 99);
                memcpy(expected, actual, AREA);
                for (size_t i = 0; i < n; i++)
                    expected[32 + da + i] = source[sa + i];
                if (lo_memcpy(actual + 32 + da, source + sa, n) != actual + 32 + da) {
                    printf("string_test: memcpy returned the wrong pointer\n");
                    return 1;
                }
                if (compare("memcpy", n, sa, da))
                    return 1;

                int value = (int)(n * 31 + da) - 128;       /* negative ones too */
                for (size_t i = 0; i < n; i++)
                    expected[32 + da + i] = (uint8_t)value;
                if (lo_memset(actual + 32 + da, value, n) != actual + 32 + da) {
                    printf("string_test: memset returned the wrong pointer\n");
                    return 1;
                }
                if (compare("memset", n, (size_t)value & 0xff, da))
                    return 1;
            }
    return 0;
}

/* memmove within one area: dest = src + distance (either sign). */
static int test_overlap(long distance)
{
    for (size_t n = 0; n <= MAX_SIZE - 120; n++)   /* d + n stays inside AREA */
        for (size_t sa = 0; sa < 16; sa++) {
            size_t s = 64 + sa;
            size_t d = (size_t)((long)s + distance);
            fill(actual, AREA, (unsigned)(n + sa * 3 + (unsigned)distance));
            memcpy(expected, actual, AREA);
            memmove(expected + d, expected + s, n);         /* the host's: reference */
            if (lo_memmove(actual + d, actual + s, n) != actual + d) {
                printf("string_test: memmove returned the wrong pointer\n");
                return 1;
            }
            if (compare(distance < 0 ? "memmove down" : "memmove up", n, sa, (size_t)distance))
                return 1;
        }
    return 0;
}

int main(void)
{
    if (test_copy_and_set())
        return 1;
    for (long distance = -40; distance <= 40; distance++)
        if (test_overlap(distance))
            return 1;
    static const long far[] = { -64, 63, 64, -17, 100 };
    for (size_t i = 0; i < sizeof far / sizeof far[0]; i++)
        if (test_overlap(far[i]))
            return 1;
    /* Big copies: a megabyte, both ways, through the loops' main path. */
    size_t big = 1u << 20;
    uint8_t *a = malloc(big + 64), *b = malloc(big + 64);
    if (a == NULL || b == NULL)
        return 1;
    fill(a, big + 64, 5);
    lo_memcpy(b + 3, a + 1, big);
    if (memcmp(b + 3, a + 1, big) != 0) {
        printf("string_test: 1 MiB memcpy differs\n");
        return 1;
    }
    memcpy(b, a, big + 64);
    lo_memmove(a + 5, a, big);
    memmove(b + 5, b, big);
    if (memcmp(a, b, big + 64) != 0) {
        printf("string_test: 1 MiB memmove differs\n");
        return 1;
    }
    free(a);
    free(b);
    printf("string_test: memcpy, memmove and memset agree with the reference\n");
    return 0;
}
