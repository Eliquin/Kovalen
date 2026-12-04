/*
 * selftest.c - `settings --selftest`: checks model.c without a window.
 *
 * The cases are the ones that are easy to get wrong and hard to notice
 * on a screen: a month that starts on a Sunday (six week rows), sizes
 * just under a unit, a disk bigger than 2^64 / 1000 bytes, the colour
 * codes a shell wraps its prompt in, an escape sequence cut in half by
 * a read, a line that merely LOOKS like a prompt. The exit code is the
 * number of failed checks (0 = all passed); the kernel test suite runs
 * it (src/proc/settings_app_test.c).
 */
#include "settingsapp.h"

static int failures;
static int checks;

#define CHECK(condition)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(condition)) {                                                  \
            failures++;                                                      \
            printf("settings selftest: FAILED line %d: %s\n", __LINE__, #condition); \
        }                                                                    \
    } while (0)

#define CHECK_EQ(actual, expected)                                           \
    do {                                                                     \
        int64_t got_ = (int64_t)(actual), want_ = (int64_t)(expected);       \
        checks++;                                                            \
        if (got_ != want_) {                                                 \
            failures++;                                                      \
            printf("settings selftest: FAILED line %d: %s = %ld, expected %ld\n", \
                   __LINE__, #actual, (long)got_, (long)want_);              \
        }                                                                    \
    } while (0)

#define CHECK_STR(actual, expected)                                          \
    do {                                                                     \
        checks++;                                                            \
        if (strcmp((actual), (expected)) != 0) {                             \
            failures++;                                                      \
            printf("settings selftest: FAILED line %d: \"%s\", expected \"%s\"\n", \
                   __LINE__, (actual), (expected));                          \
        }                                                                    \
    } while (0)

static void test_search(void)
{
    CHECK(text_contains("Keyboard & Mouse", "mouse"));
    CHECK(text_contains("Keyboard & Mouse", "KEY"));
    CHECK(text_contains("anything", ""));
    CHECK(!text_contains("Wallpaper", "paperw"));
    CHECK(!text_contains("", "a"));

    char hint[48];
    CHECK(page_matches("Appearance", "Desktop layout|Pantheon|Classic", "appear", hint,
                       sizeof hint));
    CHECK_STR(hint, "");                            /* the name itself: no hint */
    CHECK(page_matches("Appearance", "Desktop layout|Pantheon|Classic", "classic", hint,
                       sizeof hint));
    CHECK_STR(hint, "Classic");
    CHECK(page_matches("Users", "Accounts|Password|Change password", "pass", hint, sizeof hint));
    CHECK_STR(hint, "Password");                    /* the first keyword that matches */
    CHECK(!page_matches("Users", "Accounts|Password", "wallpaper", hint, sizeof hint));
    CHECK_STR(hint, "");
    CHECK(!page_matches("Users", "", "x", hint, sizeof hint));
    CHECK(page_matches("Users", "Accounts||Password|", "pass", hint, sizeof hint));
}

static void test_calendar(void)
{
    CHECK_EQ(calendar_first_weekday(2026, 12), 2);  /* 1 Dec 2026: a Tuesday */
    CHECK_EQ(calendar_first_weekday(2026, 2), 7);   /* 1 Feb 2026: a Sunday */
    CHECK_EQ(calendar_first_weekday(2021, 2), 1);   /* 1 Feb 2021: a Monday */
    CHECK_EQ(calendar_first_weekday(2000, 1), 6);   /* 1 Jan 2000: a Saturday */
    CHECK_EQ(calendar_rows(2026, 12), 5);
    CHECK_EQ(calendar_rows(2021, 2), 4);            /* 28 days from a Monday: 4 rows */
    CHECK_EQ(calendar_rows(2025, 6), 6);            /* 30 days from a Sunday: 6 rows */
    CHECK_EQ(calendar_rows(2024, 2), 5);            /* 29 days (a leap year) from Thursday */

    int32_t year = 2026;
    int month = 12;
    month_step(&year, &month, 1);
    CHECK_EQ(year, 2027);
    CHECK_EQ(month, 1);
    month_step(&year, &month, -1);
    CHECK_EQ(year, 2026);
    CHECK_EQ(month, 12);
    month_step(&year, &month, -12);
    CHECK_EQ(year, 2025);
    CHECK_EQ(month, 12);
    month = 1;
    month_step(&year, &month, -1);
    CHECK_EQ(year, 2024);
    CHECK_EQ(month, 12);
}

static void test_sizes(void)
{
    char text[48];
    format_size(0, text, sizeof text);
    CHECK_STR(text, "0 bytes");
    format_size(1023, text, sizeof text);
    CHECK_STR(text, "1023 bytes");
    format_size(1024, text, sizeof text);
    CHECK_STR(text, "1 KB");
    format_size(1536, text, sizeof text);
    CHECK_STR(text, "1.5 KB");
    format_size(1048575, text, sizeof text);        /* 1023.999 KB */
    CHECK_STR(text, "1 MB");
    format_size(10u * 1024 * 1024, text, sizeof text);
    CHECK_STR(text, "10 MB");
    format_size(268435456, text, sizeof text);
    CHECK_STR(text, "256 MB");
    format_size(1610612736ull, text, sizeof text);
    CHECK_STR(text, "1.5 GB");
    format_size(2ull << 40, text, sizeof text);
    CHECK_STR(text, "2 TB");
    format_size(UINT64_MAX, text, sizeof text);     /* doesn't overflow */
    CHECK_STR(text, "16777216 TB");

    format_duration(0, text, sizeof text);
    CHECK_STR(text, "0 seconds");
    format_duration(1000, text, sizeof text);
    CHECK_STR(text, "1 second");
    format_duration(61000, text, sizeof text);
    CHECK_STR(text, "1 minute, 1 second");
    format_duration(3600000, text, sizeof text);
    CHECK_STR(text, "1 hour");
    format_duration(2 * 3600000 + 5 * 60000 + 7000, text, sizeof text);
    CHECK_STR(text, "2 hours, 5 minutes");
    format_duration(90061000, text, sizeof text);   /* 1 day 1 hour 1 minute 1 second */
    CHECK_STR(text, "1 day, 1 hour");

    CHECK_EQ(usage_permille(1000, 250), 750);
    CHECK_EQ(usage_permille(0, 0), 0);
    CHECK_EQ(usage_permille(100, 200), 0);          /* nonsense: free > total */
    CHECK_EQ(usage_permille(100, 0), 1000);
    CHECK_EQ(usage_permille(UINT64_MAX, UINT64_MAX / 2), 500);   /* no overflow */
}

static void test_accounts(void)
{
    CHECK(account_name_ok("alice"));
    CHECK(account_name_ok("a-b_1"));
    CHECK(account_name_ok("_svc"));
    CHECK(!account_name_ok(""));
    CHECK(!account_name_ok("Alice"));
    CHECK(!account_name_ok("1abc"));
    CHECK(!account_name_ok("al ice"));
    CHECK(!account_name_ok("root"));
    CHECK(!account_name_ok("settings"));
    CHECK(account_name_ok("abcdefghijklmnopqrstuvwxyz01234"));     /* 31: the most */
    CHECK(!account_name_ok("abcdefghijklmnopqrstuvwxyz012345"));   /* 32 */
}

static void test_wallpaper(void)
{
    struct gfx_rect src, dst;
    /* A 16:9 picture on a 16:10 screen. */
    wallpaper_geometry(960, 540, 1280, 800, "fill", &src, &dst);
    CHECK_EQ(src.x, 48);
    CHECK_EQ(src.w, 864);
    CHECK_EQ(src.h, 540);
    CHECK_EQ(dst.w, 1280);
    wallpaper_geometry(960, 540, 1280, 800, "fit", &src, &dst);
    CHECK_EQ(src.w, 960);
    CHECK_EQ(dst.y, 40);
    CHECK_EQ(dst.h, 720);
    wallpaper_geometry(960, 540, 1280, 800, "stretch", &src, &dst);
    CHECK_EQ(src.w, 960);
    CHECK_EQ(dst.h, 800);
    /* A tall picture: bands left and right. */
    wallpaper_geometry(400, 800, 1280, 800, "fit", &src, &dst);
    CHECK_EQ(dst.x, 440);
    CHECK_EQ(dst.w, 400);
    wallpaper_geometry(400, 800, 1280, 800, "anything else", &src, &dst);   /* = fill */
    CHECK_EQ(src.y, 275);
    CHECK_EQ(src.h, 250);
    wallpaper_geometry(0, 0, 1280, 800, "fill", &src, &dst);   /* no crash on nonsense */
    CHECK_EQ(dst.w, 1280);
}

static void test_shell_text(void)
{
    char text[128];
    size_t pending;
    strlcpy(text, "\x1b[32mroot@learnos# \x1b[37mpasswd\r\n", sizeof text);
    size_t n = transcript_clean(text, strlen(text), &pending);
    text[n] = '\0';
    CHECK_STR(text, "root@learnos# passwd\n");
    CHECK_EQ(pending, 0);

    /* A colour code cut in half by a read: kept for the next one. */
    strlcpy(text, "abc\x1b[3", sizeof text);
    n = transcript_clean(text, strlen(text), &pending);
    CHECK_EQ(n, 6);
    CHECK_EQ(pending, 3);
    CHECK(memcmp(text, "abc\x1b[3", 6) == 0);
    strlcpy(text, "ab\x1b", sizeof text);
    n = transcript_clean(text, strlen(text), &pending);
    CHECK_EQ(n, 3);
    CHECK_EQ(pending, 1);
    /* Backspaces of the line editor take the character back. */
    strlcpy(text, "keymapx\b \b\n", sizeof text);
    n = transcript_clean(text, strlen(text), &pending);
    text[n] = '\0';
    CHECK_STR(text, "keymap\n");

#define PROMPT(s) prompt_at_end((s), strlen(s))
    CHECK_EQ(PROMPT("Welcome\nroot@learnos# "), PROMPT_SHELL);
    CHECK_EQ(PROMPT("alice@learnos> "), PROMPT_SHELL);
    CHECK_EQ(PROMPT("say x y@learnos> "), PROMPT_NONE);     /* not a name before it */
    CHECK_EQ(PROMPT("@learnos> "), PROMPT_NONE);            /* no name at all */
    CHECK_EQ(PROMPT("Current password: "), PROMPT_CURRENT);
    CHECK_EQ(PROMPT("root's password: "), PROMPT_ADMIN);
    CHECK_EQ(PROMPT("alice's password: "), PROMPT_OTHER);
    CHECK_EQ(PROMPT("New password: "), PROMPT_NEW);
    CHECK_EQ(PROMPT("x\nThe same again: "), PROMPT_AGAIN);
    CHECK_EQ(PROMPT("New password:"), PROMPT_NONE);         /* not finished printing */
    CHECK_EQ(PROMPT(""), PROMPT_NONE);
#undef PROMPT

    char answer[80];
    const char *t = "root@learnos# passwd\nNew password: \nThe same again: \n"
                    "The password of root was changed.\nroot@learnos# ";
    transcript_answer(t, strlen(t), answer, sizeof answer);
    CHECK_STR(answer, "The password of root was changed.");
    t = "alice@learnos> passwd\nCurrent password: \nWrong password.\n\nalice@learnos> ";
    transcript_answer(t, strlen(t), answer, sizeof answer);
    CHECK_STR(answer, "Wrong password.");
    t = "root@learnos# true\nroot@learnos# ";       /* no output at all */
    transcript_answer(t, strlen(t), answer, sizeof answer);
    CHECK_STR(answer, "");
    t = "root@learnos# keymap de\nKeyboard layout: de (German (QWERTZ))\nroot@learnos# ";
    transcript_answer(t, strlen(t), answer, 12);    /* cut to the buffer */
    CHECK_STR(answer, "Keyboard la");
}

int selftest_run(void)
{
    test_search();
    test_calendar();
    test_sizes();
    test_accounts();
    test_wallpaper();
    test_shell_text();
    printf("settings selftest: %d of %d checks passed\n", checks - failures, checks);
    return failures;
}
