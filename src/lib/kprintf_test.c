/*
 * kprintf_test.c - tests for the formatting engine (via ksnprintf, which
 * uses exactly the same code as kprintf).
 */
#include <stdint.h>
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"

/*
 * Our test strings deliberately include things GCC's format checker warns
 * about (e.g. "%5" at the very end). Tell GCC that's intentional here.
 */
#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wformat-extra-args"
#pragma GCC diagnostic ignored "-Wformat-zero-length"
#pragma GCC diagnostic ignored "-Wformat-overflow"

KTEST(format_basic_conversions)
{
    char buf[128];
    ksnprintf(buf, sizeof buf, "%s %c %d %u %x %X %%", "hi", 'Z', -42, 42u, 255u, 255u);
    KCHECK_STR_EQ(buf, "hi Z -42 42 ff FF %");

    ksnprintf(buf, sizeof buf, "%s", (const char *)NULL);
    KCHECK_STR_EQ(buf, "(null)");

    ksnprintf(buf, sizeof buf, "%p", (void *)0xdeadbeef);
    KCHECK_STR_EQ(buf, "0xdeadbeef");

    ksnprintf(buf, sizeof buf, "plain text");
    KCHECK_STR_EQ(buf, "plain text");
}

KTEST(format_integer_limits)
{
    char buf[64];
    ksnprintf(buf, sizeof buf, "%d %d", 2147483647, (int)-2147483648);
    KCHECK_STR_EQ(buf, "2147483647 -2147483648");

    ksnprintf(buf, sizeof buf, "%lu", UINT64_MAX);
    KCHECK_STR_EQ(buf, "18446744073709551615");

    ksnprintf(buf, sizeof buf, "%ld", INT64_MIN);
    KCHECK_STR_EQ(buf, "-9223372036854775808");

    ksnprintf(buf, sizeof buf, "%lx", 0xfedcba9876543210ul);
    KCHECK_STR_EQ(buf, "fedcba9876543210");

    ksnprintf(buf, sizeof buf, "%zu %d %u", (size_t)12345, 0, 0u);
    KCHECK_STR_EQ(buf, "12345 0 0");
}

KTEST(format_width_padding_alignment)
{
    char buf[64];
    ksnprintf(buf, sizeof buf, "[%5d][%-5d][%05d]", 42, 42, 42);
    KCHECK_STR_EQ(buf, "[   42][42   ][00042]");

    ksnprintf(buf, sizeof buf, "[%05d][%-6s][%6s]", -42, "ab", "ab");
    KCHECK_STR_EQ(buf, "[-0042][ab    ][    ab]");

    ksnprintf(buf, sizeof buf, "[%016lx]", 0xbeeful);
    KCHECK_STR_EQ(buf, "[000000000000beef]");

    /* Width from an argument; a negative one means left-align. */
    ksnprintf(buf, sizeof buf, "[%*d][%*d]", 4, 7, -4, 7);
    KCHECK_STR_EQ(buf, "[   7][7   ]");

    /* A value wider than the width is never cut. */
    ksnprintf(buf, sizeof buf, "[%2d]", 12345);
    KCHECK_STR_EQ(buf, "[12345]");
}

KTEST(format_string_precision)
{
    char buf[64];
    ksnprintf(buf, sizeof buf, "[%.3s][%.10s][%-6.2s]", "abcdef", "ab", "xyz");
    KCHECK_STR_EQ(buf, "[abc][ab][xy    ]");

    /* Precision means "don't read past N chars": works on unterminated data. */
    const char not_terminated[3] = { 'a', 'b', 'c' };
    ksnprintf(buf, sizeof buf, "%.3s", not_terminated);
    KCHECK_STR_EQ(buf, "abc");
}

KTEST(format_never_overflows_buffer)
{
    char buf[8];
    memset(buf, 'X', sizeof buf);

    /* Returns the FULL length, writes at most size-1 chars plus '\0'. */
    size_t n = ksnprintf(buf, 5, "%s", "hello world");
    KCHECK_EQ(n, 11);
    KCHECK_STR_EQ(buf, "hell");
    KCHECK_EQ(buf[5], 'X');                 /* untouched beyond the limit */

    /* Size 0 writes nothing, but still reports the length. */
    buf[0] = 'Q';
    KCHECK_EQ(ksnprintf(buf, 0, "%d", 12345), 5);
    KCHECK_EQ(buf[0], 'Q');

    /* Exactly fitting text. */
    KCHECK_EQ(ksnprintf(buf, 4, "abc"), 3);
    KCHECK_STR_EQ(buf, "abc");
}

KTEST(format_bad_specifiers_are_printed_not_crashing)
{
    char buf[64];
    /* An unknown letter is printed unchanged, so the bug is visible. */
    ksnprintf(buf, sizeof buf, "a%qb");
    KCHECK_STR_EQ(buf, "a%qb");

    /* A '%' cut off at the end of the format. */
    ksnprintf(buf, sizeof buf, "end%5");
    KCHECK_STR_EQ(buf, "end%5");
}

KTEST(format_c99_flags_sizes_and_precision)
{
    char buf[64];
    /* Flags: every one consumes its argument correctly - the %s after
     * them still finds its string (it used to read the wrong argument). */
    ksnprintf(buf, sizeof buf, "%+d % d %+d|%s", 5, 5, -5, "ok");
    KCHECK_STR_EQ(buf, "+5  5 -5|ok");
    ksnprintf(buf, sizeof buf, "%#x %#X %#o %#x|%s", 255, 255, 8, 0, "ok");
    KCHECK_STR_EQ(buf, "0xff 0XFF 010 0|ok");
    /* Sizes: hh and h narrow, j/t/z are 64-bit. */
    ksnprintf(buf, sizeof buf, "%hhd %hhu %hd %hu|%s", 300, 300, 70000, 70000, "ok");
    KCHECK_STR_EQ(buf, "44 44 4464 4464|ok");
    ksnprintf(buf, sizeof buf, "%jd %td %zu|%s", (int64_t)-1, (int64_t)7, (size_t)9, "ok");
    KCHECK_STR_EQ(buf, "-1 7 9|ok");
    /* Integer precision = minimum digits; it overrides the 0 flag. */
    ksnprintf(buf, sizeof buf, "[%.3d][%5.3d][%-6.2x][%05.3d][%.0d]", 5, -5, 10, 7, 0);
    KCHECK_STR_EQ(buf, "[005][ -005][0a    ][  007][]");
    ksnprintf(buf, sizeof buf, "[%.*d][%.*d]", 4, 3, -1, 3);
    KCHECK_STR_EQ(buf, "[0003][3]");
}

KTEST(format_widths_are_capped)
{
    /* %*d with INT_MIN: -INT_MIN overflows an int. It must not wrap into
     * an endless padding loop: the width is capped at 4096. */
    char buf[32];
    size_t n = ksnprintf(buf, sizeof buf, "%*d", (int)0x80000000, 1);
    KCHECK_EQ(n, 4096);
    KCHECK_EQ(buf[0], '1');                     /* left-aligned (negative) */
    n = ksnprintf(buf, sizeof buf, "%99999999999d", 1);
    KCHECK_EQ(n, 4096);
    n = ksnprintf(buf, sizeof buf, "%.99999999999d", 1);
    KCHECK_EQ(n, 4096);
}
