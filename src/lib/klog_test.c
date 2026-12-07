/*
 * klog_test.c - tests for how klog lays out its messages (klog_render):
 * the tags, the indents, the word wrapping, and the colour codes.
 */
#include "test/ktest.h"
#include "lib/klog.h"
#include "lib/string.h"

KTEST(klog_tags_and_indents)
{
    char out[256];
    klog_render(KLOG_OK, "Timer ready", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] Timer ready");
    klog_render(KLOG_INFO, "x", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[ INFO ] x");
    klog_render(KLOG_WARN, "x", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[ WARN ] x");
    klog_render(KLOG_FAIL, "x", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[FAILED] x");
    /* A detail hangs under the message text, after a middle dot. */
    klog_render(KLOG_DETAIL, "more", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "         \xC2\xB7 more");
    /* Runs of spaces collapse; leading/trailing spaces and newlines go. */
    klog_render(KLOG_OK, "  a   b \n c  ", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] a b c");
    /* An unknown level is shown as INFO rather than read out of bounds. */
    klog_render((enum klog_level)99, "x", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[ INFO ] x");
}

KTEST(klog_word_wrap)
{
    char out[256];
    /* Width 20: 9 columns of tag, 11 for the text. */
    klog_render(KLOG_OK, "one two three four", 20, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] one two\n"
                       "         three four");
    /* A word that exactly fills the line stays on it. */
    klog_render(KLOG_OK, "abcdefghijk next", 20, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] abcdefghijk\n"
                       "         next");
    /* A word longer than a whole line is cut into pieces. */
    klog_render(KLOG_OK, "abcdefghijklmnopqrstuvwxyz", 20, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] abcdefghijk\n"
                       "         lmnopqrstuv\n"
                       "         wxyz");
    /* Details keep their deeper indent on every line. */
    klog_render(KLOG_DETAIL, "aaa bbb ccc", 20, false, out, sizeof out);
    KCHECK_STR_EQ(out, "         \xC2\xB7 aaa bbb\n"
                       "           ccc");
    /* UTF-8 counts characters, not bytes: "ééééé" is 5 wide and fits. */
    klog_render(KLOG_OK, "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9 xy", 17, false,
                out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] \xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9 xy");
    /* Too narrow to wrap sensibly: no wrapping at all. */
    klog_render(KLOG_OK, "a b c d e f g h", 12, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] a b c d e f g h");
}

KTEST(klog_colors_and_limits)
{
    char out[256];
    klog_render(KLOG_OK, "fine", 0, true, out, sizeof out);
    KCHECK_STR_EQ(out, "\x1b[92m[  OK  ]\x1b[0m fine");
    klog_render(KLOG_WARN, "odd", 0, true, out, sizeof out);
    KCHECK_STR_EQ(out, "\x1b[93m[ WARN ]\x1b[0m\x1b[93m odd\x1b[0m");
    /* Colour codes take no room on screen: wrapping is the same. */
    klog_render(KLOG_WARN, "one two three", 20, true, out, sizeof out);
    KCHECK_STR_EQ(out, "\x1b[93m[ WARN ]\x1b[0m\x1b[93m one two\n"
                       "         three\x1b[0m");

    /* A small buffer is never overrun, and always ends with '\0'. */
    char small[12];
    memset(small, 'X', sizeof small);
    size_t n = klog_render(KLOG_OK, "a long message here", 0, false, small, sizeof small);
    KCHECK_EQ(n, sizeof small - 1);
    KCHECK_EQ(small[sizeof small - 1], '\0');
    KCHECK_STR_EQ(small, "[  OK  ] a ");
}

KTEST(klog_counts_and_history)
{
    struct klog_counts before, after;
    klog_get_counts(&before);
    klog_info("klog test: an info message");
    klog_detail("klog test: a detail (not counted)");
    klog_get_counts(&after);
    KCHECK_EQ(after.info, before.info + 1);
    KCHECK_EQ(after.ok, before.ok);
    KCHECK_EQ(after.warn, before.warn);
    KCHECK_EQ(after.fail, before.fail);
}

KTEST(klog_stream_gives_every_line_once_and_counts_what_it_missed)
{
    /* A reader at the end gets exactly the new lines, in order. */
    uint64_t pos = klog_stream_position();
    klog_info("ktest stream line one");
    klog_info("ktest stream line two");
    static char text[1024];
    uint64_t lost = 0;
    size_t n = klog_stream_read(&pos, text, sizeof text - 1, &lost);
    text[n] = '\0';
    KCHECK_EQ(lost, 0);
    const char *one = strstr(text, "ktest stream line one");
    const char *two = strstr(text, "ktest stream line two");
    KCHECK(one != NULL && two != NULL && one < two);
    KCHECK_EQ(pos, klog_stream_position());
    KCHECK_EQ(klog_stream_read(&pos, text, sizeof text, &lost), 0);

    /* A reader left far behind is moved to the oldest byte still there,
     * and told how much it missed. */
    uint64_t behind = 0;
    if (klog_stream_position() < KLOG_STREAM_SIZE + 100) {
        for (int i = 0; klog_stream_position() < KLOG_STREAM_SIZE + 100 && i < 4000; i++)
            klog_detail("ktest stream filler %d ......................................", i);
    }
    lost = 0;
    n = klog_stream_read(&behind, text, 16, &lost);
    KCHECK_EQ(n, 16);
    KCHECK_EQ(lost + 16, behind);
    KCHECK_EQ(behind, klog_stream_position() - KLOG_STREAM_SIZE + 16);
}
