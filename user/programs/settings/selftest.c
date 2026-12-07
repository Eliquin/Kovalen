/*
 * selftest.c - `settings --selftest`: checks model.c without a window.
 *
 * The cases are the ones that are easy to get wrong and hard to notice
 * on a screen: a month that starts on a Sunday (six week rows), sizes
 * just under a unit, a disk bigger than 2^64 / 1000 bytes, the colour
 * codes a shell wraps its prompt in, an escape sequence cut in half by
 * a read, a line that merely LOOKS like a prompt, a ping that loses one
 * echo in four, an idle timer read a moment "in the future".
 *
 * It also checks the rules the desktop shares with this app
 * (desktop_prefs.h: toast seconds, Do Not Disturb, when to lock, the
 * mouse) - and that every page draws what its search keywords promise:
 * each page is drawn once into a picture in memory, and each keyword's
 * anchor must be among the anchors the drawing left (a search result
 * that jumps nowhere would be a silent bug).
 *
 * The exit code is the number of failed checks (0 = all passed); the
 * kernel test suite runs it (src/proc/settings_app_test.c).
 */
#include "settingsapp.h"
#include "desktop_prefs.h"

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

    CHECK(text_equal("Volume", "volume"));
    CHECK(text_equal("", ""));
    CHECK(!text_equal("Volume", "Volumes"));
    CHECK(!text_equal("Mute", "Mut"));

    struct search_hit hits[3];
    /* The page's own name: one hit, no hint, no anchor. */
    CHECK_EQ(search_page("Appearance", "Desktop layout|Pantheon|Classic", "appear", hits, 3), 1);
    CHECK_STR(hits[0].hint, "");
    CHECK_STR(hits[0].anchor, "");
    /* A keyword: its words are the hint and the anchor. */
    CHECK_EQ(search_page("Appearance", "Desktop layout|Pantheon|Classic", "classic", hits, 3), 1);
    CHECK_STR(hits[0].hint, "Classic");
    CHECK_STR(hits[0].anchor, "Classic");
    /* "Words=Anchor": found by the words, jumps to the anchor. */
    CHECK_EQ(search_page("Sound", "Volume|Silence=Mute", "silen", hits, 3), 1);
    CHECK_STR(hits[0].hint, "Silence");
    CHECK_STR(hits[0].anchor, "Mute");
    /* The anchor's text is not searched. */
    CHECK_EQ(search_page("Sound", "Silence=Mute", "mute", hits, 3), 0);
    /* Several hits, in order, at most `max`. */
    CHECK_EQ(search_page("Users", "Accounts|Password|Change password", "pass", hits, 3), 2);
    CHECK_STR(hits[0].hint, "Password");
    CHECK_STR(hits[1].hint, "Change password");
    CHECK_EQ(search_page("X", "ab|abc|abcd|abcde", "ab", hits, 3), 3);
    CHECK_EQ(search_page("X", "ab|abc", "ab", hits, 0), 0);
    /* An empty anchor ("Wi-Fi=") is the top of the page. */
    CHECK_EQ(search_page("Network", "Wi-Fi=|Router", "wi-fi", hits, 3), 1);
    CHECK_STR(hits[0].anchor, "");
    /* Nothing, empty lists, empty keywords between bars. */
    CHECK_EQ(search_page("Users", "Accounts|Password", "wallpaper", hits, 3), 0);
    CHECK_EQ(search_page("Users", "", "x", hits, 3), 0);
    CHECK_EQ(search_page("Users", "Accounts||Password|", "pass", hits, 3), 1);
    /* A keyword longer than a hint holds is cut, not overrun. */
    CHECK_EQ(search_page("X", "A very long keyword that goes on and on beyond forty-eight "
                         "characters", "very", hits, 3), 1);
    CHECK_EQ(strlen(hits[0].hint), SEARCH_TEXT_MAX - 1);

    /* Ranking: the start, a word's start, inside a word. */
    CHECK_EQ(search_rank("Speed", "spe"), 0);
    CHECK_EQ(search_rank("Pointer speed", "speed"), 1);
    CHECK_EQ(search_rank("Left-handed", "hand"), 1);
    CHECK_EQ(search_rank("Wallpaper", "paper"), 2);
    CHECK_EQ(search_rank("Mute", ""), 0);
    CHECK_EQ(search_rank("", "x"), 2);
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

static void test_counts(void)
{
    char text[32];
    format_count(0, text, sizeof text);
    CHECK_STR(text, "0");
    format_count(999, text, sizeof text);
    CHECK_STR(text, "999");
    format_count(1000, text, sizeof text);
    CHECK_STR(text, "1,000");
    format_count(1234567, text, sizeof text);
    CHECK_STR(text, "1,234,567");
    format_count(UINT64_MAX, text, sizeof text);
    CHECK_STR(text, "18,446,744,073,709,551,615");
    format_count(1234567, text, 4);                 /* cut, still a string */
    CHECK_STR(text, "1,2");
}

static void test_network(void)
{
    char text[64];
    format_ipv4(0x0A00020Fu, text, sizeof text);
    CHECK_STR(text, "10.0.2.15");
    format_ipv4(0xFFFFFFFFu, text, sizeof text);
    CHECK_STR(text, "255.255.255.255");
    format_ipv4(0, text, sizeof text);
    CHECK_STR(text, "none");
    const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0xAB, 0x0F };
    format_mac(mac, text, sizeof text);
    CHECK_STR(text, "52:54:00:12:ab:0f");
    format_link(1000, true, text, sizeof text);
    CHECK_STR(text, "1 Gb/s, full duplex");
    format_link(100, false, text, sizeof text);
    CHECK_STR(text, "100 Mb/s, half duplex");
    format_link(2500, true, text, sizeof text);
    CHECK_STR(text, "2500 Mb/s, full duplex");
    format_link(0, true, text, sizeof text);
    CHECK_STR(text, "no link");

    CHECK_EQ(netmask_bits(0xFFFFFF00u), 24);
    CHECK_EQ(netmask_bits(0xFFFFFFFFu), 32);
    CHECK_EQ(netmask_bits(0), 0);
    CHECK_EQ(netmask_bits(0xFFFF8000u), 17);
    CHECK_EQ(netmask_bits(0xFF00FF00u), -1);        /* holes: not a mask */
    CHECK_EQ(netmask_bits(0x000000FFu), -1);

    bool good = false;
    CHECK_STR(net_state_title(NET_STATE_ONLINE, 0, &good), "Connected");
    CHECK(good);
    CHECK_STR(net_state_title(NET_STATE_UNPLUGGED, 0, &good), "Cable unplugged");
    CHECK(!good);
    CHECK_STR(net_state_title(NET_STATE_UNPLUGGED, NET_STATUS_WIFI_PRESENT, &good),
              "Not connected");
    CHECK_STR(net_state_title(NET_STATE_NO_ADAPTER, NET_STATUS_WIFI_PRESENT, &good),
              "Wi-Fi is not supported");
    CHECK_STR(net_state_title(NET_STATE_NO_ADAPTER, 0, &good), "No network adapter");
    CHECK_STR(net_state_title(99, 0, &good), "Unknown");
    CHECK(!good);
    CHECK_STR(net_error_text(-ETIMEDOUT), "no answer came in time");
    CHECK_STR(net_error_text(-12345), "it could not be asked");
}

static void test_ping(void)
{
    struct ping_test t;
    char text[200];
    bool good;

    /* All answer: four echoes, then done. */
    ping_test_start(&t, 0x0A000202u);
    CHECK(t.running && !t.done);
    CHECK(ping_test_record(&t, 0, 2));
    CHECK(ping_test_record(&t, 0, 1));
    CHECK(ping_test_record(&t, 0, 3));
    CHECK(!ping_test_record(&t, 0, 2));
    CHECK(t.done && !t.running);
    CHECK_EQ(t.answered, 4);
    CHECK_EQ(t.rtt_min, 1);
    CHECK_EQ(t.rtt_max, 3);
    ping_test_summary(&t, text, sizeof text, &good);
    CHECK(good);
    CHECK_STR(text, "The router (10.0.2.2) answered 4 of 4 times, in 2 ms on average.");
    /* Once done, nothing more is counted. */
    CHECK(!ping_test_record(&t, 0, 50));
    CHECK_EQ(t.sent, 4);

    /* One lost of four; round trips under a millisecond. */
    ping_test_start(&t, 0x0A000202u);
    ping_test_record(&t, 0, 0);
    ping_test_record(&t, -ETIMEDOUT, 0);
    ping_test_record(&t, 0, 0);
    CHECK(!ping_test_record(&t, 0, 0));
    ping_test_summary(&t, text, sizeof text, &good);
    CHECK(good);
    CHECK_STR(text, "The router (10.0.2.2) answered only 3 of 4 times (under 1 ms on average): "
                    "the connection loses some.");

    /* No cable: asking again is pointless - over after one. */
    ping_test_start(&t, 0x0A000202u);
    CHECK(!ping_test_record(&t, -ENETDOWN, 0));
    CHECK(t.done);
    CHECK_EQ(t.sent, 1);
    ping_test_summary(&t, text, sizeof text, &good);
    CHECK(!good);
    CHECK_STR(text, "The router (10.0.2.2) did not answer: no cable is plugged in.");

    /* Nobody answers: four tries, then the time-out is the reason. */
    ping_test_start(&t, 0x0A000202u);
    for (int i = 0; i < PING_ECHOES - 1; i++)
        CHECK(ping_test_record(&t, -ETIMEDOUT, 0));
    CHECK(!ping_test_record(&t, -ETIMEDOUT, 0));
    ping_test_summary(&t, text, sizeof text, &good);
    CHECK(!good);
    CHECK_STR(text, "The router (10.0.2.2) did not answer: no answer came in time.");
}

static void test_scales(void)
{
    /* Pointer speed: the ends, the middle, rounding to 5 %. */
    CHECK_EQ(speed_from_permille(0), INPUT_SPEED_MIN);
    CHECK_EQ(speed_from_permille(500), 100);
    CHECK_EQ(speed_from_permille(1000), INPUT_SPEED_MAX);
    CHECK_EQ(speed_from_permille(5000), INPUT_SPEED_MAX);   /* past the end */
    CHECK_EQ(speed_from_permille(750), 250);
    CHECK_EQ(speed_from_permille(250) % 5, 0);
    CHECK_EQ(permille_from_speed(INPUT_SPEED_MIN), 0);
    CHECK_EQ(permille_from_speed(100), 500);
    CHECK_EQ(permille_from_speed(INPUT_SPEED_MAX), 1000);
    CHECK_EQ(permille_from_speed(0), 0);
    CHECK_EQ(permille_from_speed(10000), 1000);
    /* There and back again lands on the same speed, all the way. */
    bool round_trip = true;
    for (uint32_t speed = INPUT_SPEED_MIN; speed <= INPUT_SPEED_MAX; speed += 5)
        if (speed_from_permille(permille_from_speed(speed)) != speed)
            round_trip = false;
    CHECK(round_trip);
    /* And the slider only ever moves one way as it is dragged right. */
    bool monotonic = true;
    for (uint32_t p = 1; p <= 1000; p++)
        if (speed_from_permille(p) < speed_from_permille(p - 1))
            monotonic = false;
    CHECK(monotonic);

    static const uint32_t choices[] = { 0, 1, 5, 10 };
    CHECK_EQ(choice_index(choices, 4, 5), 2);
    CHECK_EQ(choice_index(choices, 4, 0), 0);
    CHECK_EQ(choice_index(choices, 4, 7), -1);
    CHECK_EQ(choice_index(choices, 0, 0), -1);

    CHECK_STR(home_privacy_text(0700), "Only you (and root)");
    CHECK_STR(home_privacy_text(0750), "You and your group (and root)");
    CHECK_STR(home_privacy_text(0710), "You and your group (and root)");
    CHECK_STR(home_privacy_text(0755), "Everyone can look in it");
    CHECK_STR(home_privacy_text(0701), "Everyone can look in it");
}

/* desktop_prefs.h: the rules the desktop and this app share. */
static void test_desktop_prefs(void)
{
    CHECK_EQ(prefs_toast_seconds(4), 4);
    CHECK_EQ(prefs_toast_seconds(30), 30);
    CHECK_EQ(prefs_toast_seconds(3), PREFS_TOAST_SECONDS_DEFAULT);
    CHECK_EQ(prefs_toast_seconds(31), PREFS_TOAST_SECONDS_DEFAULT);
    CHECK_EQ(prefs_toast_seconds(-6), PREFS_TOAST_SECONDS_DEFAULT);
    for (int i = 0; i < PREFS_TOAST_CHOICE_COUNT; i++)      /* the offered ones are valid */
        CHECK_EQ(prefs_toast_seconds(prefs_toast_choices[i]), prefs_toast_choices[i]);
    CHECK(prefs_toast_shown(false));
    CHECK(!prefs_toast_shown(true));

    CHECK_EQ(prefs_idle_minutes(5), 5);
    CHECK_EQ(prefs_idle_minutes(0), 0);
    CHECK_EQ(prefs_idle_minutes(-1), 0);
    CHECK_EQ(prefs_idle_minutes(PREFS_IDLE_MINUTES_MAX), PREFS_IDLE_MINUTES_MAX);
    CHECK_EQ(prefs_idle_minutes(PREFS_IDLE_MINUTES_MAX + 1), 0);    /* nonsense: never */
    for (int i = 0; i < PREFS_IDLE_CHOICE_COUNT; i++)
        CHECK_EQ(prefs_idle_minutes(prefs_idle_choices[i]), prefs_idle_choices[i]);

    /* When to lock: never, later, exactly now, overdue, input "after" now. */
    CHECK(prefs_idle_lock_in(100000, 0, 0) == UINT64_MAX);
    CHECK_EQ(prefs_idle_lock_in(10000, 0, 1), 50000);
    CHECK_EQ(prefs_idle_lock_in(60000, 0, 1), 0);
    CHECK_EQ(prefs_idle_lock_in(500000, 1000, 1), 0);
    CHECK_EQ(prefs_idle_lock_in(1000, 2000, 1), 60000);
    CHECK_EQ(prefs_idle_lock_in(UINT64_MAX - 1, UINT64_MAX - 60001, 1), 0);

    CHECK_EQ(prefs_mouse_speed(150), 150);
    CHECK_EQ(prefs_mouse_speed(INPUT_SPEED_MIN), INPUT_SPEED_MIN);
    CHECK_EQ(prefs_mouse_speed(INPUT_SPEED_MAX), INPUT_SPEED_MAX);
    CHECK_EQ(prefs_mouse_speed(INPUT_SPEED_MIN - 1), INPUT_SPEED_DEFAULT);
    CHECK_EQ(prefs_mouse_speed(INPUT_SPEED_MAX + 1), INPUT_SPEED_DEFAULT);
    CHECK_EQ(prefs_mouse_speed(-100), INPUT_SPEED_DEFAULT);
    struct input_config c = prefs_input_config(200, true, false);
    CHECK_EQ(c.pointer_speed, 200);
    CHECK_EQ(c.flags, INPUT_CONFIG_LEFT_HANDED);
    c = prefs_input_config(100, false, true);
    CHECK_EQ(c.flags, INPUT_CONFIG_NATURAL_SCROLL);
    c = prefs_input_config(100, true, true);
    CHECK_EQ(c.flags, INPUT_CONFIG_FLAGS);
    CHECK_EQ(c.reserved, 0);                        /* the kernel insists */
    CHECK_EQ(c.repeat_delay_ms | c.repeat_rate, 0); /* = leave the key repeat */
}

static void test_shell_text(void)
{
    char text[128];
    size_t pending;
    strlcpy(text, "\x1b[32mroot@kovalen# \x1b[37mpasswd\r\n", sizeof text);
    size_t n = transcript_clean(text, strlen(text), &pending);
    text[n] = '\0';
    CHECK_STR(text, "root@kovalen# passwd\n");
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
    /* The folder and tab title the shell sends before each prompt (OSC 7
     * and OSC 0, ended by BEL or ESC \\) are not text. Before this, they
     * hid the prompt and every hidden-shell job timed out. */
    strlcpy(text, "close.\n\n\x1b]7;file://kovalen/\x07\x1b]0;/\x07root@kovalen# ", sizeof text);
    n = transcript_clean(text, strlen(text), &pending);
    text[n] = '\0';
    CHECK_STR(text, "close.\n\nroot@kovalen# ");
    CHECK_EQ(pending, 0);
    CHECK_EQ(prompt_at_end(text, n), PROMPT_SHELL);
    strlcpy(text, "a\x1b]0;title\x1b\\b", sizeof text);
    n = transcript_clean(text, strlen(text), &pending);
    text[n] = '\0';
    CHECK_STR(text, "ab");
    strlcpy(text, "a\x1b]7;file://lea", sizeof text);   /* cut off by a read */
    n = transcript_clean(text, strlen(text), &pending);
    CHECK_EQ(n, 15);                            /* "a" + 14 bytes kept */
    CHECK_EQ(pending, 14);
    /* Backspaces of the line editor take the character back. */
    strlcpy(text, "keymapx\b \b\n", sizeof text);
    n = transcript_clean(text, strlen(text), &pending);
    text[n] = '\0';
    CHECK_STR(text, "keymap\n");

#define PROMPT(s) prompt_at_end((s), strlen(s))
    CHECK_EQ(PROMPT("Welcome\nroot@kovalen# "), PROMPT_SHELL);
    CHECK_EQ(PROMPT("alice@kovalen> "), PROMPT_SHELL);
    CHECK_EQ(PROMPT("say x y@kovalen> "), PROMPT_NONE);     /* not a name before it */
    CHECK_EQ(PROMPT("@kovalen> "), PROMPT_NONE);            /* no name at all */
    CHECK_EQ(PROMPT("Current password: "), PROMPT_CURRENT);
    CHECK_EQ(PROMPT("root's password: "), PROMPT_ADMIN);
    CHECK_EQ(PROMPT("alice's password: "), PROMPT_OTHER);
    CHECK_EQ(PROMPT("New password: "), PROMPT_NEW);
    CHECK_EQ(PROMPT("x\nThe same again: "), PROMPT_AGAIN);
    CHECK_EQ(PROMPT("New password:"), PROMPT_NONE);         /* not finished printing */
    CHECK_EQ(PROMPT(""), PROMPT_NONE);
#undef PROMPT

    char answer[80];
    const char *t = "root@kovalen# passwd\nNew password: \nThe same again: \n"
                    "The password of root was changed.\nroot@kovalen# ";
    transcript_answer(t, strlen(t), answer, sizeof answer);
    CHECK_STR(answer, "The password of root was changed.");
    t = "alice@kovalen> passwd\nCurrent password: \nWrong password.\n\nalice@kovalen> ";
    transcript_answer(t, strlen(t), answer, sizeof answer);
    CHECK_STR(answer, "Wrong password.");
    t = "root@kovalen# true\nroot@kovalen# ";       /* no output at all */
    transcript_answer(t, strlen(t), answer, sizeof answer);
    CHECK_STR(answer, "");
    t = "root@kovalen# keymap de\nKeyboard layout: de (German (QWERTZ))\nroot@kovalen# ";
    transcript_answer(t, strlen(t), answer, 12);    /* cut to the buffer */
    CHECK_STR(answer, "Keyboard la");
}

/* `info`'s output, as the hidden shell gets it. */
static void test_info(void)
{
    const char *t = "Kovalen shell. Type 'help' to see what you can do, 'exit' to close.\n\n"
                    "root@kovalen# info\n"
                    "Kovalen 0.1-dev (stage 8) - a small x86_64 learning kernel\n"
                    "Built:    Dec  4 2026 10:12:00\n"
                    "CPU:      QEMU Virtual CPU\n"
                    "Machine:  QEMU\n"
                    "Firmware: UEFI, started by Limine 8.0\n"
                    "root@kovalen# ";
    size_t n = strlen(t);
    char out[64];
    CHECK(info_version(t, n, out, sizeof out));
    CHECK_STR(out, "0.1-dev (stage 8)");            /* not the greeting's "shell." */
    CHECK(transcript_field(t, n, "Built:", out, sizeof out));
    CHECK_STR(out, "Dec  4 2026 10:12:00");
    CHECK(transcript_field(t, n, "Machine:", out, sizeof out));
    CHECK_STR(out, "QEMU");
    CHECK(!transcript_field(t, n, "Disk:", out, sizeof out));
    CHECK_STR(out, "");
    CHECK(transcript_field(t, n, "Firmware:", out, 5));     /* cut to the buffer */
    CHECK_STR(out, "UEFI");
    CHECK(!transcript_field(t, n, "Built:", out, 0));       /* no room at all */
    CHECK(info_version(t, n, out, 4));
    CHECK_STR(out, "0.1");
    const char *none = "Kovalen shell. Type 'help'.\nroot@kovalen# ";
    CHECK(!info_version(none, strlen(none), out, sizeof out));
    CHECK(!info_version("Kovalen  - x", 12, out, sizeof out));  /* no version */
    CHECK(!info_version("", 0, out, sizeof out));
}

/*
 * Every keyword's anchor is drawn by its page. Each page is shown once
 * (enter) and drawn into a picture in memory, as main.c draws it into
 * the window; then each "Words=Anchor" (or plain "Words") must name an
 * anchor the drawing left. The pages draw a stand-in anchor where a
 * device is missing (no sound card: "Volume" is the card saying so), so
 * this holds on any computer.
 */
static void test_anchors(void)
{
    static const struct page *const all[] = {
        &page_appearance, &page_wallpaper, &page_display, &page_notifications, &page_network,
        &page_sound, &page_keyboard, &page_mouse, &page_users, &page_lock, &page_security,
        &page_datetime,
        &page_storage, &page_about,
    };
    struct gfx_surface surface;
    if (gfx_surface_alloc(&surface, 720, 2400) < 0) {
        CHECK(!"no memory for a picture to draw the pages in");
        return;
    }
    fonts_init();
    app.screen_w = 1280;
    app.screen_h = 800;
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        const struct page *page = all[i];
        CHECK(page->key != NULL && page->key[0] != '\0');
        page->enter();
        controls.count = 0;
        controls.clip = gfx_surface_rect(&surface);
        anchors.count = 0;
        int32_t used = page->draw(&surface, gfx_rect_make(20, 0, 680, 2400));
        CHECK(used > 0);
        /* Each keyword in turn: its anchor, the words after '=' or the words. */
        const char *p = page->keywords;
        while (*p != '\0') {
            const char *end = strchr(p, '|');
            if (end == NULL)
                end = p + strlen(p);
            const char *eq = memchr(p, '=', (size_t)(end - p));
            const char *from = eq != NULL ? eq + 1 : p;
            char anchor[SEARCH_TEXT_MAX];
            size_t n = (size_t)(end - from) < sizeof anchor - 1 ? (size_t)(end - from)
                                                                : sizeof anchor - 1;
            memcpy(anchor, from, n);
            anchor[n] = '\0';
            checks++;
            if (anchor[0] != '\0' && anchor_find(anchor) == NULL) {
                failures++;
                printf("settings selftest: FAILED: page %s draws no anchor \"%s\"\n",
                       page->key, anchor);
            }
            p = *end == '|' ? end + 1 : end;
        }
    }
    gfx_surface_free(&surface);
}

/* The real shell, end to end: what a hidden-shell job sees before it
 * types its command must read as a prompt. (The shell once started
 * sending escape codes before its prompt, and Settings' About,
 * Users, passwords and keyboard layout all timed out while the
 * fixed-string checks above still passed.) Needs a terminal: when
 * there is none to open (no shell in this boot) the check is skipped. */
static void test_real_shell_prompt(void)
{
    int handle = terminal_open("/");
    if (handle < 0) {
        printf("settings selftest: no terminal (%s), real-prompt check skipped\n",
               error_name(handle));
        return;
    }
    static char text[4096];
    size_t length = 0, pending = 0;
    enum prompt p = PROMPT_NONE;
    uint64_t deadline = uptime_ms() + 10000;
    while (p == PROMPT_NONE && uptime_ms() < deadline) {
        long n = terminal_read(handle, text + length, sizeof text - 1 - length);
        if (n < 0)
            break;
        if (n == 0) {
            sleep_ms(10);
            continue;
        }
        size_t before = length - pending;
        size_t cleaned = transcript_clean(text + before, length + (size_t)n - before, &pending);
        length = before + cleaned;
        p = prompt_at_end(text, length - pending);
        if (length + 64 >= sizeof text)
            break;
    }
    handle_close(handle);
    CHECK_EQ(p, PROMPT_SHELL);
}

int selftest_run(void)
{
    test_search();
    test_calendar();
    test_sizes();
    test_accounts();
    test_wallpaper();
    test_counts();
    test_network();
    test_ping();
    test_scales();
    test_desktop_prefs();
    test_shell_text();
    test_real_shell_prompt();
    test_info();
    test_anchors();
    printf("settings selftest: %d of %d checks passed\n", checks - failures, checks);
    return failures;
}
