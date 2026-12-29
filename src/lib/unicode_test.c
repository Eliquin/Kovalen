/*
 * unicode_test.c - UTF-16 <-> UTF-8 (lib/unicode.h) in the kernel. The
 * thorough checks run on the build machine with the sanitizers
 * (tests/host/lib_test.c); these keep the G8c fix and the basics honest
 * in the kernel's own build.
 */
#include "test/ktest.h"
#include "lib/unicode.h"
#include "lib/string.h"
#include "lib/errno.h"

/* G8c: with no room at all, not even the terminator is written (before,
 * an empty name stored a '\0' into a buffer of size 0). */
KTEST(utf16_to_utf8_with_size_0_writes_nothing)
{
    char guard[4] = { 'K', 'O', 'V', 'A' };
    static const uint16_t empty[1] = { 0 };
    static const uint16_t abc[3] = { 'a', 'b', 'c' };
    KCHECK(!utf16_to_utf8(empty, 1, guard, 0));
    KCHECK(!utf16_to_utf8(abc, 3, guard, 0));
    KCHECK(!utf16_to_utf8(empty, 0, guard, 0));
    KCHECK(guard[0] == 'K' && guard[1] == 'O' && guard[2] == 'V' && guard[3] == 'A');
    /* Size 1: room for the '\0' only - an empty result, and false. */
    KCHECK(!utf16_to_utf8(abc, 3, guard, 1));
    KCHECK(guard[1] == 'O');
    /* And the ordinary cases still work. */
    char out[8];
    KCHECK(utf16_to_utf8(abc, 3, out, sizeof out));
    KCHECK_STR_EQ(out, "abc");
    uint16_t back[4];
    size_t units = 0;
    KCHECK_EQ(utf8_to_utf16("abc", 3, back, 4, &units), 0);
    KCHECK_EQ(units, 3);
    KCHECK_EQ(utf8_to_utf16("\xC0\xAF", 2, back, 4, &units), -EINVAL);
}

/* The outside audit of src/lib: on false the output was left part-written
 * and without its terminator. Now it is an empty string. */
KTEST(utf16_to_utf8_that_does_not_fit_leaves_an_empty_string)
{
    static const uint16_t long_name[6] = { 'a', 'b', 'c', 'd', 'e', 'f' };
    char out[4];
    memset(out, 'x', sizeof out);
    KCHECK(!utf16_to_utf8(long_name, 6, out, sizeof out));
    KCHECK_EQ(out[0], '\0');
}
