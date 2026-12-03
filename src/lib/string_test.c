/*
 * string_test.c - tests for lib/string.c.
 */
#include <stdint.h>
#include "lib/string.h"
#include "test/ktest.h"

KTEST(memcpy_copies_all_sizes)
{
    /* Try every length from 0 to 100, at odd offsets, to catch off-by-one
     * errors at the start and end of the copy. */
    uint8_t src[128], dst[128];
    for (int i = 0; i < 128; i++)
        src[i] = (uint8_t)(i * 7 + 1);

    for (size_t len = 0; len <= 100; len++) {
        memset(dst, 0xAA, sizeof dst);
        void *result = memcpy(dst + 3, src + 5, len);
        KCHECK(result == dst + 3);
        KCHECK(memcmp(dst + 3, src + 5, len) == 0);
        KCHECK_EQ(dst[2], 0xAA);            /* nothing written before... */
        KCHECK_EQ(dst[3 + len], 0xAA);      /* ...or after the area      */
    }
}

KTEST(memset_fills_exactly)
{
    uint8_t buf[64];
    memset(buf, 0, sizeof buf);
    void *result = memset(buf + 1, 0x5C, 10);
    KCHECK(result == buf + 1);
    KCHECK_EQ(buf[0], 0);
    for (int i = 1; i <= 10; i++)
        KCHECK_EQ(buf[i], 0x5C);
    KCHECK_EQ(buf[11], 0);
}

KTEST(memmove_handles_overlap_both_directions)
{
    char buf[16];

    /* Moving right (dest after src): must copy backwards internally. */
    strlcpy(buf, "abcdefgh", sizeof buf);
    memmove(buf + 2, buf, 6);
    KCHECK(memcmp(buf, "ababcdef", 8) == 0);

    /* Moving left (dest before src). */
    strlcpy(buf, "abcdefgh", sizeof buf);
    memmove(buf, buf + 2, 6);
    KCHECK(memcmp(buf, "cdefghgh", 8) == 0);

    /* Zero length and same pointer are no-ops. */
    strlcpy(buf, "abcdefgh", sizeof buf);
    memmove(buf, buf, 8);
    memmove(buf + 1, buf, 0);
    KCHECK_STR_EQ(buf, "abcdefgh");
}

/* Overlapping moves to higher addresses, with gaps below and above the
 * block-copy threshold and lengths that aren't multiples of the gap. */
KTEST(memmove_large_overlaps_match_a_reference)
{
    static uint8_t buf[4096], ref[4096];
    static const size_t gaps[] = { 1, 7, 63, 64, 65, 200, 1000 };
    static const size_t lengths[] = { 1, 64, 100, 999, 2500 };
    for (size_t g = 0; g < sizeof gaps / sizeof gaps[0]; g++) {
        for (size_t l = 0; l < sizeof lengths / sizeof lengths[0]; l++) {
            size_t gap = gaps[g], n = lengths[l];
            if (gap + n > sizeof buf)
                continue;
            for (size_t i = 0; i < sizeof buf; i++)
                buf[i] = ref[i] = (uint8_t)(i * 131 + 7);
            for (size_t i = n; i-- > 0; )           /* the obvious way */
                ref[gap + i] = ref[i];
            memmove(buf + gap, buf, n);
            if (memcmp(buf, ref, sizeof buf) != 0) {
                ktest_fail(ktest_ctx, __FILE__, __LINE__,
                           "memmove gap %lu length %lu differs", gap, n);
                return;
            }
        }
    }
}

KTEST(memcmp_orders_bytes_as_unsigned)
{
    KCHECK(memcmp("abc", "abc", 3) == 0);
    KCHECK(memcmp("abc", "abd", 3) < 0);
    KCHECK(memcmp("abd", "abc", 3) > 0);
    /* 0xFF must compare as 255 (bigger), not as -1. */
    const uint8_t a[] = { 0xFF }, b[] = { 0x01 };
    KCHECK(memcmp(a, b, 1) > 0);
    KCHECK(memcmp("x", "y", 0) == 0);
}

KTEST(string_length_and_compare)
{
    KCHECK_EQ(strlen(""), 0);
    KCHECK_EQ(strlen("hello"), 5);
    KCHECK_EQ(strnlen("hello", 3), 3);
    KCHECK_EQ(strnlen("hi", 10), 2);

    KCHECK(strcmp("abc", "abc") == 0);
    KCHECK(strcmp("abc", "abd") < 0);
    KCHECK(strcmp("ab", "abc") < 0);
    KCHECK(strcmp("abc", "ab") > 0);
    KCHECK(strncmp("abcX", "abcY", 3) == 0);
    KCHECK(strncmp("abcX", "abcY", 4) < 0);
    KCHECK(strncmp("ab", "ab", 10) == 0);
}

KTEST(strlcpy_always_terminates)
{
    char buf[6];

    KCHECK_EQ(strlcpy(buf, "hi", sizeof buf), 2);
    KCHECK_STR_EQ(buf, "hi");

    /* Too long: cut off, still terminated, and the return value lets the
     * caller notice. */
    KCHECK_EQ(strlcpy(buf, "hello world", sizeof buf), 11);
    KCHECK_STR_EQ(buf, "hello");

    /* Size 0: writes nothing at all. */
    buf[0] = 'Z';
    KCHECK_EQ(strlcpy(buf, "abc", 0), 3);
    KCHECK_EQ(buf[0], 'Z');
}

KTEST(strstr_finds_substrings)
{
    const char *text = "a NULL pointer (+0x14)";
    KCHECK(strstr(text, "NULL") == text + 2);
    KCHECK(strstr(text, "a") == text);
    KCHECK(strstr(text, "(+0x14)") == text + 15);
    KCHECK(strstr(text, "nope") == NULL);
    KCHECK(strstr(text, "") == text);
    KCHECK(strstr("", "") != NULL);
    KCHECK(strstr("", "x") == NULL);
    KCHECK(strstr("aab", "ab") != NULL);
}
