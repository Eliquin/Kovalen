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
#include "app_catalog.h"
#include "desktop_prefs.h"
#include "golden.h"
#include "fileops/fileops.h"
#include "transfer/client.h"
#include "clipboard.h"
#include "notify_rules.h"
#include "desk_icons.h"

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
    size_words(0, text, sizeof text);
    CHECK_STR(text, "0 bytes");
    size_words(1023, text, sizeof text);
    CHECK_STR(text, "1023 bytes");
    size_words(1024, text, sizeof text);
    CHECK_STR(text, "1 KB");
    size_words(1536, text, sizeof text);
    CHECK_STR(text, "1.5 KB");
    size_words(1048575, text, sizeof text);        /* 1023.999 KB */
    CHECK_STR(text, "1 MB");
    size_words(10u * 1024 * 1024, text, sizeof text);
    CHECK_STR(text, "10 MB");
    size_words(268435456, text, sizeof text);
    CHECK_STR(text, "256 MB");
    size_words(1610612736ull, text, sizeof text);
    CHECK_STR(text, "1.5 GB");
    size_words(2ull << 40, text, sizeof text);
    CHECK_STR(text, "2 TB");
    size_words(UINT64_MAX, text, sizeof text);     /* doesn't overflow */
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
    CHECK(prefs_popup_shown(true, false));
    CHECK(!prefs_popup_shown(true, true));
    CHECK(!prefs_popup_shown(false, false));
    CHECK_EQ(prefs_popup_distance(49), PREFS_POPUP_DISTANCE_DEFAULT);
    CHECK(prefs_popup_position("top-left") == PREFS_POPUP_TOP_LEFT);
    CHECK(prefs_popup_position("nowhere") == PREFS_POPUP_FOLLOW);
    CHECK_EQ(prefs_popup_ms(6, true), 0);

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

/* The system-wide choices (K481): the shipped defaults read as the
 * documented ones, what Settings writes reads back the same, and a field
 * out of range is refused without writing anything. In memory only: the
 * folder doesn't exist and nothing is saved. */
static void test_system_prefs(void)
{
    struct settings *st = settings_open_in("/selftest-no-such-folder", SYSTEM_PREFS_DOMAIN);
    CHECK(st != NULL);
    if (st == NULL)
        return;
    struct system_prefs d, p, back;
    system_prefs_defaults(&d);
    system_prefs_read(st, &p);          /* /res/defaults/system.conf */
    CHECK(memcmp(&p, &d, sizeof p) == 0);

    p.theme = SYSTEM_THEME_AUTO;
    p.light_from = 6;
    p.dark_from = 21;
    p.accent = 7;
    p.scale = 175;
    p.text_size = 150;
    p.reduce_motion = true;
    p.focus_always = true;
    p.high_contrast = true;
    p.week_start = 7;
    p.date_format = SYSTEM_DATE_YMD;
    p.temperature = SYSTEM_TEMP_FAHRENHEIT;
    p.agent_requests = SYSTEM_AGENTS_NEVER;
    p.name_clash = SYSTEM_CLASH_RENAME;
    CHECK(!p.verify_copies);                        /* (copies opt-in) */
    p.verify_copies = true;
    CHECK(!p.notify_done);                          /* (nothing pops up unless asked, K821) */
    p.notify_done = true;
    CHECK(p.trash_auto_delete == SYSTEM_TRASH_NEVER);   /* off unless chosen */
    p.trash_auto_delete = SYSTEM_TRASH_7D;
    /* K895: off unless chosen, like the age */
    CHECK(p.trash_when_low == SYSTEM_TRASH_LOW_NEVER && p.trash_max_size == SYSTEM_TRASH_MAX_NONE);
    p.trash_when_low = SYSTEM_TRASH_LOW_10;
    p.trash_max_size = SYSTEM_TRASH_MAX_5G;
    CHECK(!p.clip_history && p.clip_history_size == 25 && p.clip_clear_at_logout);
    p.clip_history = true;
    p.clip_history_size = 100;
    p.clip_clear_at_logout = false;
    CHECK_EQ(system_prefs_write(st, &p), 0);
    system_prefs_read(st, &back);
    CHECK(memcmp(&p, &back, sizeof p) == 0);
    CHECK(strcmp(settings_get_string(st, "appearance", "accent", ""), "graphite") == 0);
    CHECK(strcmp(settings_get_string(st, "regional", "week_start", ""), "sunday") == 0);
    CHECK(strcmp(settings_get_string(st, "files", "name_clash", ""), "rename") == 0);
    CHECK(settings_get_bool(st, "files", "verify_copies", false));
    CHECK(settings_get_bool(st, "files", "notify_done", false));
    CHECK(strcmp(settings_get_string(st, "files", "trash_auto_delete", ""), "7d") == 0);
    CHECK(strcmp(settings_get_string(st, "files", "trash_when_low", ""), "10") == 0);
    CHECK(strcmp(settings_get_string(st, "files", "trash_max_size", ""), "5gb") == 0);
    CHECK(system_trash_low_percent[SYSTEM_TRASH_LOW_10] == 10 &&
          system_trash_max_bytes[SYSTEM_TRASH_MAX_5G] == 5ull << 30);
    CHECK(settings_get_bool(st, "clipboard", "history", false));
    CHECK_EQ(settings_get_int(st, "clipboard", "history_size", 0), 100);
    CHECK(!settings_get_bool(st, "clipboard", "clear_at_logout", true));
    CHECK_EQ(system_trash_age_seconds[SYSTEM_TRASH_1H], 3600);
    CHECK_EQ(system_trash_age_seconds[SYSTEM_TRASH_30D], 30 * 86400);
    /* hand-edited values out of range read as the defaults */
    struct settings *odd = settings_open_in("/selftest-no-such-folder", SYSTEM_PREFS_DOMAIN);
    CHECK(odd != NULL);
    if (odd != NULL) {
        settings_set_string(odd, "files", "trash_auto_delete", "2h");
        settings_set_string(odd, "files", "trash_when_low", "50");
        settings_set_string(odd, "files", "trash_max_size", "1tb");
        settings_set_int(odd, "clipboard", "history_size", 1000000);
        struct system_prefs o;
        system_prefs_read(odd, &o);
        CHECK(o.trash_auto_delete == SYSTEM_TRASH_NEVER && o.clip_history_size == 25);
        CHECK(o.trash_when_low == SYSTEM_TRASH_LOW_NEVER &&
              o.trash_max_size == SYSTEM_TRASH_MAX_NONE);
        settings_close(odd);
    }

    /* each bad field refused, and nothing of it written */
    struct system_prefs bad[13];
    for (int i = 0; i < 13; i++)
        bad[i] = d;
    bad[0].theme = 3;
    bad[1].light_from = 24;
    bad[2].accent = SYSTEM_ACCENT_COUNT;
    bad[3].scale = 110;
    bad[4].text_size = 200;
    bad[5].week_start = 2;
    bad[6].date_format = 3;
    bad[7].agent_requests = 2;
    bad[8].name_clash = 2;
    bad[9].trash_auto_delete = SYSTEM_TRASH_AGE_COUNT;
    bad[10].clip_history_size = 26;
    bad[11].trash_when_low = SYSTEM_TRASH_LOW_COUNT;
    bad[12].trash_max_size = SYSTEM_TRASH_MAX_COUNT;
    for (int i = 0; i < 13; i++) {
        CHECK_EQ(system_prefs_write(st, &bad[i]), -EINVAL);
        system_prefs_read(st, &back);
        CHECK(memcmp(&p, &back, sizeof p) == 0);
    }
    CHECK_EQ(system_prefs_write(NULL, &p), -EINVAL);
    CHECK_EQ(system_prefs_write(st, NULL), -EINVAL);

    /* what the desktop makes of it at 22:00 and 12:00 */
    struct system_choices c = { .serial = 9 };
    system_prefs_resolve(&back, 22, &c);
    CHECK(c.dark && c.serial == 9 && c.accent == 7 && c.scale == 175 && c.week_start == 7 &&
          c.high_contrast == 1);
    CHECK(settings_get_bool(st, "accessibility", "high_contrast", false));
    struct system_choices hc = c;
    hc.high_contrast = 2;               /* a bool, 0 or 1 */
    CHECK(!system_choices_valid(&hc));
    hc.high_contrast = 0;
    CHECK(!system_choices_same(&hc, &c));
    system_prefs_resolve(&back, 12, &c);
    CHECK(!c.dark && system_choices_valid(&c));

    /* the Kovalen name: tidied, checked, written and read back */
    char name[SYSTEM_NAME_MAX + 1];
    CHECK(system_name_check("  Ana's   Kovalen  ", name) == NULL);
    CHECK_STR(name, "Ana's Kovalen");
    CHECK(system_name_check("", name) == NULL && name[0] == '\0');
    CHECK(system_name_check("   ", name) == NULL && name[0] == '\0');
    CHECK(system_name_check("\xC3\xA9t\xC3\xA9 \xE2\x98\x85", name) == NULL);   /* "été ★" */
    CHECK(system_name_check("12345678901234567890123456789012", name) == NULL);
    CHECK(system_name_check("e\xCC\x81\xCC\x81 ok", name) == NULL);   /* two marks: kept */
    static const char *const bad_names[] = {
        "123456789012345678901234567890123",        /* 33 bytes */
        "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9"
        "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9",                   /* 34 bytes */
        "a\x01b", "tab\there", "line\nbreak", "\x7f", "\xC2\x85",
        "evil\xE2\x80\xAE" "txt", "zero\xE2\x80\x8Bwidth", "\xEF\xBB\xBF" "bom", "\xE2\x81\xA6iso",
        "a/b", "a\\b", "<b>", "say \"hi\"", "a|b",
        "\xC3", "\xC0\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\xFF",
        /* the fresh review's: a lead past 0xF4 (once read as 3 bytes),
         * overlong 3 and 4 bytes, then the hidden and look-alike ones */
        "a\xF5\x80\x80", "\xF8\x88\x80\x80", "\xE0\x80\xAF", "\xF0\x80\x80\xAF",
        "x\xD8\x9C" "y", "line\xE2\x80\xA8" "sep", "par\xE2\x80\xA9" "sep", "soft\xC2\xAD" "hy",
        "mongol\xE1\xA0\x8E", "vs\xEF\xB8\x8F", "hangul\xE3\x85\xA4", "half\xEF\xBE\xA0",
        "tag\xF3\xA0\x80\x81", "e\xCC\x81\xCC\x81\xCC\x81",
    };
    for (size_t i = 0; i < sizeof bad_names / sizeof bad_names[0]; i++) {
        checks++;
        if (system_name_check(bad_names[i], name) == NULL || name[0] != '\0') {
            failures++;
            printf("settings selftest: FAILED: name %zu was taken\n", i);
        }
    }
    struct system_prefs named = back;
    strlcpy(named.name, "Studio PC", sizeof named.name);
    CHECK_EQ(system_prefs_write(st, &named), 0);
    struct system_prefs read_name;
    system_prefs_read(st, &read_name);
    CHECK_STR(read_name.name, "Studio PC");
    strlcpy(named.name, " untidy", sizeof named.name);  /* not as the check gives it */
    CHECK_EQ(system_prefs_write(st, &named), -EINVAL);
    strlcpy(named.name, "a/b", sizeof named.name);
    CHECK_EQ(system_prefs_write(st, &named), -EINVAL);
    CHECK_EQ(settings_set_string(st, "about", "name", "hand\x01" "edited"), 0);
    system_prefs_read(st, &read_name);
    CHECK_STR(read_name.name, "");                      /* a bad one reads as none */
    named.name[0] = '\0';
    CHECK_EQ(system_prefs_write(st, &named), 0);        /* "" removes it: the default's "" */
    CHECK_STR(settings_get_string(st, "about", "name", "gone"), "");
    system_prefs_read(st, &read_name);
    CHECK_STR(read_name.name, "");
    settings_close(st);
}

/* About: the name box (no settings file in a self-test: refused, saying
 * so; a bad name refused with the rule's words), and the install date
 * honest on a machine without kept files. */
static void test_about_name(void)
{
    char words[96];
    about_installed_words(words, sizeof words);
    /* the test machine's homes are in memory: no kept-files volume */
    CHECK(strncmp(words, "Not recorded", 12) == 0);
    struct kui_msg m = { .size = sizeof m, .value = KUI_EDIT_SUBMIT };
    m.text = "bad/name";
    m.text_len = 8;
    page_about.update(4, 0, &m);                        /* ID_NAME_TEXT */
    CHECK(text_contains(app_toast_text(), "can't be used"));
    m.text = "Studio PC";
    m.text_len = 9;
    page_about.update(4, 0, &m);
    CHECK(text_contains(app_toast_text(), "could not be saved"));
    struct system_prefs p;
    app_system_prefs(&p);
    CHECK_STR(p.name, "");
    /* The kernel's name, build and machine come from SYS_HWINFO, as
     * `info` prints them - no hidden shell scraped (audit 13: a Settings
     * run as administrator may start no shell, and the kernel shell's
     * `info` this once parsed is not a terminal's any more). */
    static struct hwinfo_system sys;
    static struct hwinfo_cpu cpu;
    CHECK(hwinfo(HWINFO_SYSTEM, &sys, sizeof sys, 0) >= 0);
    CHECK(hwinfo(HWINFO_CPU, &cpu, sizeof cpu, 0) >= 0);
    char version[48], built[48], machine[48];
    about_kernel_facts(version, built, machine, sizeof version);
    CHECK(version[0] != '\0' && strncmp(version, sys.kernel_name, sizeof version - 1) == 0);
    CHECK(built[0] != '\0' && strncmp(built, sys.build_date, strlen(sys.build_date)) == 0);
    CHECK_STR(machine, cpu.hypervisor[0] ? cpu.hypervisor : "real hardware");
}

/* The Wi-Fi page's arithmetic: bars, names, the passphrase rule the kernel
 * applies, one row per network, the priority choices. */
static struct net_wifi_bss bss(const char *ssid, int dbm, uint8_t flags, uint32_t security)
{
    struct net_wifi_bss b;
    memset(&b, 0, sizeof b);
    b.ssid_len = (uint8_t)strlen(ssid);
    memcpy(b.ssid, ssid, b.ssid_len);
    b.signal_dbm = (int16_t)dbm;
    b.flags = flags;
    b.security = security;
    return b;
}

/* K778: a network's name is whatever bytes an access point sends. The
 * Wi-Fi page shows and names it only after gfx_text_safe: a right-to-left
 * override, a zero-width space or a bad byte never reaches the screen or
 * the meaning tree; the rest of the name does. */
static void test_wifi_hostile_names(void)
{
    fonts_init();
    app.screen_w = 1280;
    app.screen_h = 800;
    struct net_wifi_status st;
    memset(&st, 0, sizeof st);
    st.state = NET_WIFI_CONNECTED;
    st.flags = NET_WIFI_FLAG_SCANNING;          /* no scan of its own */
    strlcpy(st.ssid, "Cafe\xE2\x80\xAEnepO", sizeof st.ssid);
    strlcpy(st.device, "test", sizeof st.device);
    struct net_wifi_bss list[2] = {
        bss("Cafe\xE2\x80\xAEnepO", -40, NET_WIFI_BSS_SUPPORTED, NET_WIFI_SEC_WPA2_PSK),
        bss("Lib\xE2\x80\x8Brary\xFF", -60, NET_WIFI_BSS_SUPPORTED, NET_WIFI_SEC_OPEN),
    };
    struct net_wifi_known saved;
    memset(&saved, 0, sizeof saved);
    strlcpy(saved.ssid, "Home\xEF\xBB\xBFNet", sizeof saved.ssid);
    saved.ssid_len = (uint32_t)strlen(saved.ssid);
    wifi_test_feed(&st, list, 2, &saved, 1);
    kui_app *a = NULL;
    int r = settings_headless_start("network/wifi", 900, 3000, &a);
    CHECK_EQ(r, 0);
    if (r == 0)
        r = settings_headless_settle(a, 900, 3000, 4);
    CHECK_EQ(r, 0);
    static char text[64 * 1024];
    size_t n = r == 0 ? kui_meaning(kui_app_ui(a), text, sizeof text) : 0;
    CHECK(n > 0 && n < sizeof text);
    if (n > 0 && n < sizeof text) {
        CHECK(strstr(text, "\xE2\x80\xAE") == NULL && strstr(text, "\\u202e") == NULL);
        CHECK(strstr(text, "\xE2\x80\x8B") == NULL && strstr(text, "\\u200b") == NULL);
        CHECK(strstr(text, "\xEF\xBB\xBF") == NULL && strstr(text, "\\xff") == NULL);
        CHECK(strstr(text, "Cafe\xEF\xBF\xBDnepO") != NULL);     /* the rest is kept */
        CHECK(strstr(text, "Lib\xEF\xBF\xBDrary\xEF\xBF\xBD") != NULL);
        CHECK(strstr(text, "Home\xEF\xBF\xBDNet") != NULL);
    }
    if (a != NULL) {
        const struct page *page = categories[category_find("network/wifi")].page;
        if (page->leave != NULL)
            page->leave();
        settings_headless_end(a);
    }
    wifi_test_feed(NULL, NULL, 0, NULL, 0);
}

static void test_wifi(void)
{
    CHECK_EQ(wifi_bars(-40), 4);
    CHECK_EQ(wifi_bars(-55), 4);
    CHECK_EQ(wifi_bars(-56), 3);
    CHECK_EQ(wifi_bars(-70), 2);
    CHECK_EQ(wifi_bars(-85), 1);
    CHECK_EQ(wifi_bars(-90), 0);
    CHECK_STR(wifi_security_text(NET_WIFI_SEC_WPA2_PSK), "WPA2-Personal");
    CHECK_STR(wifi_security_text(NET_WIFI_SEC_OPEN), "Open");
    CHECK(text_contains(wifi_security_text(NET_WIFI_SEC_WPA3_SAE), "not supported"));
    CHECK(text_contains(wifi_security_text(99), "not supported"));
    CHECK_STR(wifi_band(2437), "2.4 GHz");
    CHECK_STR(wifi_band(5180), "5 GHz");
    CHECK_STR(wifi_band(6115), "6 GHz");
    CHECK_STR(wifi_band(0), "");

    /* The passphrase: 8-63 plain characters, or the 64-digit key. */
    CHECK(wifi_passphrase_ok("correct horse battery", 21));
    CHECK(wifi_passphrase_ok("12345678", 8));
    CHECK(!wifi_passphrase_ok("1234567", 7));
    CHECK(!wifi_passphrase_ok("", 0));
    char long_one[80];
    memset(long_one, 'a', sizeof long_one);
    CHECK(wifi_passphrase_ok(long_one, 63));
    CHECK(wifi_passphrase_ok(long_one, 64));            /* 64 'a's: hex digits */
    long_one[10] = 'x';
    CHECK(!wifi_passphrase_ok(long_one, 64));           /* 64, not all hex */
    CHECK(!wifi_passphrase_ok(long_one, 65));
    CHECK(!wifi_passphrase_ok("tab\there!", 9));
    CHECK(wifi_passphrase_problem("short", 5) != NULL);

    /* One row per name: the strongest speaks for it, the flags of all;
     * hidden networks out; in use, then saved, then by signal. */
    struct net_wifi_bss list[8];
    list[0] = bss("Cafe", -50, NET_WIFI_BSS_SUPPORTED, NET_WIFI_SEC_OPEN);
    list[1] = bss("Home", -70, NET_WIFI_BSS_SUPPORTED, NET_WIFI_SEC_WPA2_PSK);
    list[2] = bss("", -40, NET_WIFI_BSS_SUPPORTED, NET_WIFI_SEC_WPA2_PSK);
    list[3] = bss("Home", -60, NET_WIFI_BSS_SUPPORTED | NET_WIFI_BSS_SAVED,
                  NET_WIFI_SEC_WPA2_PSK);
    list[4] = bss("Office", -80, NET_WIFI_BSS_SUPPORTED | NET_WIFI_BSS_CURRENT,
                  NET_WIFI_SEC_WPA2_PSK);
    list[5] = bss("Office", -45, NET_WIFI_BSS_SUPPORTED, NET_WIFI_SEC_WPA2_PSK);
    list[6] = bss("Neighbour", -30, 0, NET_WIFI_SEC_WPA3_SAE);
    int n = wifi_list_tidy(list, 7);
    CHECK_EQ(n, 4);
    CHECK_STR(list[0].ssid, "Office");                  /* in use first */
    CHECK_EQ(list[0].signal_dbm, -80);                  /* ...the AP in use */
    CHECK(list[0].flags & NET_WIFI_BSS_CURRENT);
    CHECK_STR(list[1].ssid, "Home");                    /* saved */
    CHECK_EQ(list[1].signal_dbm, -60);
    CHECK(list[1].flags & NET_WIFI_BSS_SAVED);
    CHECK_STR(list[2].ssid, "Neighbour");               /* then by signal */
    CHECK_STR(list[3].ssid, "Cafe");
    CHECK_EQ(wifi_list_tidy(list, 0), 0);

    /* Priorities: Low / Normal / High; any value shows as the nearest. */
    CHECK_EQ(wifi_priority_values[wifi_priority_choice(NET_WIFI_PRIORITY_DEFAULT)],
             NET_WIFI_PRIORITY_DEFAULT);
    CHECK_EQ(wifi_priority_choice(0), 0);
    CHECK_EQ(wifi_priority_choice(15), 2);
    CHECK_EQ(wifi_priority_choice(9), 1);
    CHECK_EQ(wifi_priority_choice(6), 0);               /* a tie: the lower */
    for (int i = 0; i < WIFI_PRIORITY_CHOICES; i++)
        CHECK(wifi_priority_values[i] <= NET_WIFI_PRIORITY_MAX);
    CHECK(text_contains(wifi_fail_text(NET_WIFI_FAIL_PASSWORD), "password"));
    /* K1065: a handshake that did not finish is no wrong password. */
    CHECK(!text_contains(wifi_fail_text(NET_WIFI_FAIL_HANDSHAKE), "password"));
    CHECK(text_contains(wifi_fail_text(NET_WIFI_FAIL_HANDSHAKE), "trying again"));

    /* Your own DNS servers. */
    uint32_t servers[NET_DNS_SERVERS_MAX];
    CHECK_EQ(dns_list_parse("1.1.1.1, 9.9.9.9", servers, NET_DNS_SERVERS_MAX), 2);
    CHECK_EQ(servers[0], NET_IPV4(1, 1, 1, 1));
    CHECK_EQ(servers[1], NET_IPV4(9, 9, 9, 9));
    CHECK_EQ(dns_list_parse(" 8.8.8.8;8.8.4.4  1.0.0.1 ", servers, NET_DNS_SERVERS_MAX), 3);
    CHECK_EQ(dns_list_parse("", servers, NET_DNS_SERVERS_MAX), 0);
    CHECK_EQ(dns_list_parse(" , ", servers, NET_DNS_SERVERS_MAX), 0);
    CHECK_EQ(dns_list_parse("1.1.1.1, 2.2.2.2, 3.3.3.3, 4.4.4.4", servers,
                            NET_DNS_SERVERS_MAX), -1);          /* too many */
    CHECK_EQ(dns_list_parse("dns.example", servers, NET_DNS_SERVERS_MAX), -1);
    CHECK_EQ(dns_list_parse("1.1.1", servers, NET_DNS_SERVERS_MAX), -1);
    CHECK_EQ(dns_list_parse("0.0.0.0", servers, NET_DNS_SERVERS_MAX), -1);
    CHECK_EQ(dns_list_parse("127.0.0.1", servers, NET_DNS_SERVERS_MAX), -1);
    CHECK_EQ(dns_list_parse("224.0.0.1", servers, NET_DNS_SERVERS_MAX), -1);
    CHECK_EQ(dns_list_parse("255.255.255.255", servers, NET_DNS_SERVERS_MAX), -1);
    CHECK_EQ(dns_list_parse("1.1.1.1.1", servers, NET_DNS_SERVERS_MAX), -1);
}

/* The keyboard and clock settings the desktop and Settings share. */
static void test_keyboard_clock_prefs(void)
{
    CHECK_EQ(prefs_repeat_delay(250), 250);
    CHECK_EQ(prefs_repeat_delay(1000), 1000);
    CHECK_EQ(prefs_repeat_delay(100), INPUT_REPEAT_DELAY_DEFAULT);
    CHECK_EQ(prefs_repeat_delay(5000), INPUT_REPEAT_DELAY_DEFAULT);
    CHECK_EQ(prefs_repeat_rate(30), 30);
    CHECK_EQ(prefs_repeat_rate(1), INPUT_REPEAT_RATE_DEFAULT);
    CHECK_EQ(prefs_repeat_rate(-3), INPUT_REPEAT_RATE_DEFAULT);
    for (int i = 0; i < PREFS_REPEAT_DELAY_CHOICE_COUNT; i++)
        CHECK_EQ(prefs_repeat_delay(prefs_repeat_delay_choices[i]),
                 prefs_repeat_delay_choices[i]);
    for (int i = 0; i < PREFS_REPEAT_RATE_CHOICE_COUNT; i++)
        CHECK_EQ(prefs_repeat_rate(prefs_repeat_rate_choices[i]), prefs_repeat_rate_choices[i]);
    CHECK(choice_index(prefs_repeat_delay_choices, PREFS_REPEAT_DELAY_CHOICE_COUNT,
                       INPUT_REPEAT_DELAY_DEFAULT) >= 0);
    CHECK(choice_index(prefs_repeat_rate_choices, PREFS_REPEAT_RATE_CHOICE_COUNT,
                       INPUT_REPEAT_RATE_DEFAULT) >= 0);
    CHECK(prefs_layout_name_ok("de"));
    CHECK(!prefs_layout_name_ok(""));
    CHECK(!prefs_layout_name_ok("DE"));
    CHECK(!prefs_layout_name_ok("de;rm"));
    CHECK(!prefs_layout_name_ok("abcdefghijklmnopq"));

    char t[16];
    prefs_clock_text(t, sizeof t, 14, 5, 9, true, false);
    CHECK_STR(t, "14:05");
    prefs_clock_text(t, sizeof t, 14, 5, 9, true, true);
    CHECK_STR(t, "14:05:09");
    prefs_clock_text(t, sizeof t, 14, 5, 9, false, false);
    CHECK_STR(t, "2:05 PM");
    prefs_clock_text(t, sizeof t, 0, 0, 0, false, false);
    CHECK_STR(t, "12:00 AM");
    prefs_clock_text(t, sizeof t, 12, 30, 0, false, true);
    CHECK_STR(t, "12:30:00 PM");
    prefs_clock_text(t, sizeof t, 23, 59, 59, false, false);
    CHECK_STR(t, "11:59 PM");
    prefs_clock_text(t, sizeof t, 7, 1, 0, true, false);
    CHECK_STR(t, "07:01");
    prefs_clock_text(t, 4, 14, 5, 9, true, false);      /* cut, still ended */
    CHECK_STR(t, "14:");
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
    /* With the working directory, as the shell shows it now. */
    CHECK_EQ(PROMPT("Welcome\nroot@kovalen:/# "), PROMPT_SHELL);
    CHECK_EQ(PROMPT("alice@kovalen:/home/alice> "), PROMPT_SHELL);
    CHECK_EQ(PROMPT("alice@kovalen:/my docs> "), PROMPT_SHELL);
    CHECK_EQ(PROMPT("alice@kovalen:home> "), PROMPT_NONE);  /* not a path */
    CHECK_EQ(PROMPT("x alice@kovalen:/> "), PROMPT_NONE);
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
    t = "alice@kovalen:/home/alice> passwd\nCurrent password: \nWrong password.\n\n"
        "alice@kovalen:/home/alice> ";
    transcript_answer(t, strlen(t), answer, sizeof answer);
    CHECK_STR(answer, "Wrong password.");
    t = "root@kovalen:/# true\nroot@kovalen:/# ";
    transcript_answer(t, strlen(t), answer, sizeof answer);
    CHECK_STR(answer, "");
}

/*
 * Every page, in the window drawn headless (main.c's settings_headless_*:
 * the real kui app, its clock its own), must describe what its search
 * keywords promise: each "Words=Anchor" (or plain "Words") must name an
 * anchor the frame left (parts_anchor), or a search result would jump
 * nowhere. The pages describe a stand-in anchor where a device is
 * missing (no sound card: "Volume" is the card saying so), so this holds
 * on any computer. Every category of the tree is checked, sub-pages
 * included, and each anchor must also have been laid out (a rectangle).
 */
/* K681: Settings > Sound's Apps card names each program as the panel's
 * flyout does - both by app_catalog_program_name: "Music" for music,
 * "Calculator" for calc, a program the Applications list doesn't know by
 * its own name. Each row's label is an anchor, so the names are read
 * back from the frame. */
static void test_sound_names(void)
{
    static const struct audio_program fake[] = {
        { .pid = 11, .volume = 80, .flags = AUDIO_PROGRAM_PLAYING, .streams = 1, .name = "music" },
        { .pid = 12, .volume = 40, .flags = 0, .streams = 1, .name = "calc" },
        { .pid = 13, .volume = 60, .flags = 0, .streams = 1, .name = "mystery" },
    };
    static const char *const expected[] = { "Music", "Calculator", "mystery" };
    for (size_t i = 0; i < 3; i++) {
        const char *icon;
        CHECK_STR(app_catalog_program_name(NULL, fake[i].name, &icon), expected[i]);
    }
    fonts_init();
    app.screen_w = 1280;
    app.screen_h = 800;
    sound_test_programs(fake, 3);
    kui_app *a = NULL;
    int r = settings_headless_start("sound", 900, 3000, &a);
    CHECK_EQ(r, 0);
    if (r == 0)
        r = settings_headless_settle(a, 900, 3000, 4);
    CHECK_EQ(r, 0);
    for (size_t i = 0; r == 0 && i < 3; i++) {
        kui_id id = parts_anchor(expected[i]);
        struct gfx_rect rect = { 0 };
        CHECK(id != 0 && kui_rect_of(kui_app_ui(a), id, &rect) && rect.w > 0);
    }
    CHECK(r != 0 || parts_anchor("calc") == 0);        /* never the program name */
    if (a != NULL) {
        const struct page *page = categories[category_find("sound")].page;
        if (page->leave != NULL)
            page->leave();
        settings_headless_end(a);
    }
    sound_test_programs(NULL, 0);
}

static void test_anchors(void)
{
    fonts_init();
    app.screen_w = 1280;
    app.screen_h = 800;
    for (int i = 0; i < category_count; i++) {
        const struct page *page = categories[i].page;
        CHECK(page->key != NULL && page->key[0] != '\0');
        CHECK(page->view != NULL);
        CHECK(category_find(page->key) == i);
        kui_app *a = NULL;
        int r = settings_headless_start(page->key, 900, 3000, &a);
        CHECK_EQ(r, 0);
        if (r == 0)
            r = settings_headless_settle(a, 900, 3000, 4);
        CHECK_EQ(r, 0);
        const char *p = page->keywords != NULL ? page->keywords : "";
        while (r == 0 && *p != '\0') {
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
            kui_id id = anchor[0] != '\0' ? parts_anchor(anchor) : 1;
            struct gfx_rect rect = { 0 };
            if (id == 0 || (anchor[0] != '\0' && (!kui_rect_of(kui_app_ui(a), id, &rect) ||
                                                  rect.w <= 0 || rect.h <= 0))) {
                failures++;
                printf("settings selftest: FAILED: page %s has no anchor \"%s\"\n",
                       page->key, anchor);
            }
            p = *end == '|' ? end + 1 : end;
        }
        if (a != NULL) {
            if (page->leave != NULL)
                page->leave();
            settings_headless_end(a);
        }
    }
    /* Agents (TK8a): a person-only page's controls and its dialogs refuse
     * them; an ordinary page's take them. Focus is asked, so nothing is
     * changed on this computer whatever the answer. */
    static const struct { const char *page, *row; int expected; } gates[] = {
        { "security/firewall", "Answer pings", -EACCES },
        { "security/agents", "Agents may ask you", -EACCES },
        { "accounts/lock", "Lock Now", -EACCES },
        /* audit 17, M2: Do Not Disturb and the pop-ups silence every
         * app, so they are the person's like the per-app switches; the
         * layout, lid, pointer and desktop layout too (owner questions
         * decided: each takes the machine from the person) */
        { "notifications", "Do Not Disturb", -EACCES },
        { "notifications", "Show pop-up notifications", -EACCES },
        { "notifications", "Send Test Notification", 0 },
        { "devices/keyboard", "English (United States)", -EACCES },
        { "devices/keyboard", "Delay until repeat", 0 },
        { "devices/mouse", "Left-handed", -EACCES },
        { "power", "When the lid closes", -EACCES },
        { "power", "Use Power saver on battery", 0 },
        { "personalisation", "Open apps", -EACCES },
        { "personalisation", "Pinned apps beside the apps", -EACCES },
        { "personalisation", "Theme", 0 },
        { "apps/defaults", "Pictures", -EACCES },
        { "apps/defaults", "Reset to Kovalen's apps", -EACCES },
        { "storage/trash", "Delete items in the Trash after", -EACCES },
        { "storage/trash", "Empty Trash", -EACCES },
        { "storage/trash", "Empty when free space is under", -EACCES },
        { "storage/trash", "Keep the Trash under", -EACCES },
        { "clipboard", "Clipboard history", -EACCES },
        { "clipboard", "Clear the clipboard", -EACCES },
        { "about", "Kovalen name", -EACCES },
        { "personalisation/panel", "Clock", -EACCES },
        { "personalisation/panel", "Usual arrangement", -EACCES },
        { "personalisation/panel", "Position", -EACCES },
        { "personalisation/panel", "Hide automatically", -EACCES },
        { "personalisation/panel", "Gap to its menus", -EACCES },
        { "personalisation/panel", "Kovalen Look", -EACCES },
        { "personalisation/panel", "Home folder", -EACCES },
        { "personalisation/panel", "Power", -EACCES },
        { "personalisation/panel", "Spacing across", -EACCES },
        { "personalisation/panel", "Margin", -EACCES },
        { "personalisation/panel", "Limit the height", -EACCES },
        /* TK9: only High contrast is the person's (docs/AI.md 3.1; the
         * owner, 23 December 2026); the rest stays open to agents */
        { "accessibility", "High contrast", -EACCES },
        { "accessibility", "Text size", 0 },
        { "accessibility", "Reduce motion", 0 },
        { "accessibility", "Always show the focus", 0 },
    };
    for (size_t i = 0; i < sizeof gates / sizeof gates[0]; i++) {
        kui_app *a = NULL;
        int r = settings_headless_start(gates[i].page, 900, 3000, &a);
        CHECK_EQ(r, 0);
        if (r < 0)
            continue;
        kui_ui *ui = kui_app_ui(a);
        CHECK_EQ(kui_set_agents(ui, KUI_AGENTS_ON), 0);
        kui_id id = parts_anchor_control(gates[i].row);
        CHECK(id != 0);
        /* The person first (a control may be disabled here, with no
         * desktop settings: -EPERM), then an agent, who must get the
         * person's answer on an ordinary page and -EACCES on a
         * person-only one. */
        int person = kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        checks++;
        if (person == -EACCES || person == -ENOENT) {
            failures++;
            printf("settings selftest: FAILED: the person on %s's \"%s\": %d\n", gates[i].page,
                   gates[i].row, person);
        }
        int got = kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_AGENT, 7);
        int want = gates[i].expected == -EACCES ? -EACCES : person;
        checks++;
        if (got != want) {
            failures++;
            printf("settings selftest: FAILED: an agent on %s's \"%s\": %d, expected %d\n",
                   gates[i].page, gates[i].row, got, want);
        }
        settings_headless_end(a);
    }

    /* The old keys still find their pages (bookmarks, `settings users`,
     * settings.conf's view.page from before the tree). */
    static const struct { const char *old, *now; } aliases[] = {
        { "users", "accounts" }, { "wifi", "network/wifi" }, { "lock", "accounts/lock" },
        { "agents", "security/agents" }, { "keyboard", "devices/keyboard" },
        { "mouse", "devices/mouse" }, { "datetime", "time" }, { "appearance", "personalisation" },
        { "wallpaper", "personalisation/wallpaper" }, { "region", "time/region" },
        { "firewall", "security/firewall" }, { "startup", "apps/startup" },
        { "battery", "power" }, { "panel", "personalisation/panel" },
        { "taskbar", "personalisation/panel" },
        { "defaults", "apps/defaults" }, { "default-apps", "apps/defaults" },
        { "trash", "storage/trash" }, { "recycle-bin", "storage/trash" },
    };
    for (size_t i = 0; i < sizeof aliases / sizeof aliases[0]; i++) {
        int c = category_find(aliases[i].old);
        checks++;
        if (c < 0 || strcmp(categories[c].page->key, aliases[i].now) != 0) {
            failures++;
            printf("settings selftest: FAILED: \"%s\" opens %s, not %s\n", aliases[i].old,
                   c < 0 ? "nothing" : categories[c].page->key, aliases[i].now);
        }
    }
}

#define GOLDEN_RANDOMNESS_BEFORE  0x084ab170ce67dfbcull
#define GOLDEN_RANDOMNESS_DURING  0xf6b8272993e03a8cull
#define GOLDEN_RANDOMNESS_AFTER   0xf8cb3d84ec4132c0ull

/*
 * "Your own randomness" (page_security.c): what the input earned since
 * the start, per source and in all (a counter that went back is
 * nothing), the time left at the caps, the words for every seed state
 * and for where READY came from - and THE GOLDEN IMAGES: the section
 * drawn from fixed numbers before (the button), during (the area with a
 * trail, 96 of 256 bits, the mouse failing a health test) and after (the
 * new key) training, each hashed (FNV-1a over the pixels, as gfxtest's
 * fonts are) and compared with the picture the owner saw (tests/
 * login-shots.sh makes the PNGs). A change to the look changes a hash:
 * the new picture is looked at and the number made again (printed here).
 */
/* The section in a kui app of its own, 680 x 640 points, painted. */
static const struct randomness_view *picture_view;

static void randomness_scene(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_column(ui, .key = kui_key("column"), .width = KUI_GROW, .height = KUI_GROW, .gap = 10,
               .background = KUI_TOKEN(KUI_C_WINDOW),
               .pad = { .left = 20, .right = 20, .top = 10, .bottom = 10 }) {
        parts_begin(ui, kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("column")),
                    "");
        randomness_view_section(ui, picture_view, 9);
        parts_end();
    }
}

static void randomness_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)a;
    (void)state;
    (void)m;
    (void)user;
}

static int draw_randomness_picture(const char *name, const struct randomness_view *v,
                                   uint64_t expected)
{
    picture_view = v;
    struct kui_app_def def = { .size = sizeof def, .title = "randomness", .width = 680,
                               .height = 640, .view = randomness_scene,
                               .update = randomness_update };
    kui_app *a = NULL;
    int r = kui_app_create(&def, &a);
    if (r < 0)
        return r;
    struct gfx_surface s;
    r = gfx_surface_alloc(&s, 680, 640);
    if (r == 0) {
        r = kui_app_frame(a, 680, 640);
        if (r == 0) {
            kui_paint(kui_app_ui(a), &s, true);
            r = golden_check("settings", name, &s, expected);
        }
        gfx_surface_free(&s);
    }
    kui_app_destroy(a);
    return r;
}

static void test_randomness(void)
{
    struct hwinfo_random a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.source_count = b.source_count = 2;
    a.sources[0].earned_eighths = 10;  b.sources[0].earned_eighths = 10 + 8 * 7 + 3;
    a.sources[1].earned_eighths = 100; b.sources[1].earned_eighths = 100 + 8 * 20;
    CHECK_EQ(randomness_earned_bits(&a, &b, 0), 7);
    CHECK_EQ(randomness_earned_bits(&a, &b, 1), 20);
    CHECK_EQ(randomness_earned_bits(&a, &b, -1), 27);   /* (59 + 160) / 8 */
    CHECK_EQ(randomness_earned_bits(&b, &a, -1), 0);    /* went back: nothing */
    b.source_count = 1;
    CHECK_EQ(randomness_earned_bits(&a, &b, -1), 7);
    b.source_count = 1000;                              /* a hostile count */
    CHECK_EQ(randomness_earned_bits(&a, &b, -1), 27);
    CHECK_EQ(randomness_seconds_left(0, 256, 12), 22);  /* 21.3: at least 22 */
    CHECK_EQ(randomness_seconds_left(250, 256, 12), 1);
    CHECK_EQ(randomness_seconds_left(256, 256, 12), 0);
    CHECK_EQ(randomness_seconds_left(300, 256, 12), 0);
    CHECK_EQ(randomness_seconds_left(0, 256, 0), 0);    /* both sources failing */
    for (uint32_t st = 0; st < HWINFO_RANDOM_SEED_STATES; st++)
        CHECK(strcmp(randomness_seed_text(st), "Unknown") != 0);
    CHECK_STR(randomness_seed_text(HWINFO_RANDOM_SEED_STATES), "Unknown");

    char text[120];
    struct hwinfo_random r;
    memset(&r, 0, sizeof r);
    r.ready_bits = 256;
    r.credited_bits = 96;
    randomness_status_text(&r, text, sizeof text);
    CHECK_STR(text, "Not ready yet: 96 of 256 bits");
    r.flags = HWINFO_RANDOM_READY | HWINFO_RANDOM_CPU_COUNTED;
    r.cpu_source = HWINFO_RANDOM_CPU_RDSEED;
    randomness_status_text(&r, text, sizeof text);
    CHECK_STR(text, "Ready: the processor's generator (RDSEED) seeded it at startup");
    r.flags = HWINFO_RANDOM_READY | HWINFO_RANDOM_SEED_TRUSTED;
    randomness_status_text(&r, text, sizeof text);
    CHECK_STR(text, "Ready: seeded by the seed saved at the last shutdown");
    r.flags = HWINFO_RANDOM_READY;
    r.input_bits = 200;
    r.jitter_bits = 60;
    randomness_status_text(&r, text, sizeof text);
    CHECK_STR(text, "Ready: seeded by your own typing and movements");
    r.input_bits = 34;                                  /* the jitter's 256 did it */
    r.jitter_bits = 256;
    randomness_status_text(&r, text, sizeof text);
    CHECK_STR(text, "Ready: seeded by the processor's timing at startup");

    /* The golden images: before (the button), during (the area with a
     * trail, 96 of 256 bits, the mouse failing a health test) and after
     * (the new key). */
    fonts_init();
    static struct randomness_view v;
    memset(&v, 0, sizeof v);
    v.known = true;
    v.ready = true;
    v.cpu_counted = true;
    v.cpu_source = HWINFO_RANDOM_CPU_RDSEED;
    v.seed_state = HWINFO_RANDOM_SEED_COUNTED;
    v.seed_trusted = true;
    v.input_bits = 37;
    v.goal_bits = RANDOMNESS_GOAL_BITS;
    v.source[0].cap = 4;
    v.source[1].cap = 8;
    v.source[0].healthy = v.source[1].healthy = true;
    CHECK_EQ(draw_randomness_picture("randomness-before", &v, GOLDEN_RANDOMNESS_BEFORE), 0);

    v.stage = RANDOMNESS_TRAINING;
    v.earned_bits = 96;
    v.source[0].earned_bits = 30;
    v.source[1].earned_bits = 66;
    v.source[1].healthy = false;
    v.seconds_left = randomness_seconds_left(96, 256, 4);
    for (int i = 0; i < 40; i++) {
        v.trail[i][0] = (int16_t)(30 + i * 13);
        v.trail[i][1] = (int16_t)(50 + ((i * 37) % 41) - (i % 3) * 7);
    }
    v.trail_count = 40;
    CHECK_EQ(draw_randomness_picture("randomness-during", &v, GOLDEN_RANDOMNESS_DURING), 0);

    v.stage = RANDOMNESS_DONE;
    v.earned_bits = 256;
    CHECK_EQ(draw_randomness_picture("randomness-after", &v, GOLDEN_RANDOMNESS_AFTER), 0);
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

/* About's "Third-party licences": the index tools/make_licenses.sh
 * writes, read back; and the one on this stick, when there is one. */
static void test_licences(void)
{
    static struct licence_entry e[LICENCE_MAX];
    const char *t = "# Kovalen: the third-party components on this stick.\n"
                    "# Entries are separated by a blank line.\n"
                    "\n"
                    "name:    musl\n"
                    "version: 1.2.5\n"
                    "licence: MIT\n"
                    "used in: the C library: a: colon in the value\n"
                    "source:  https://musl.libc.org/\n"
                    "text:    /res/licenses/musl.txt\n"
                    "\n"
                    "name:    no text, left out\n"
                    "version: 1\n"
                    "\n"
                    "name:    SQLite\r\n"
                    "licence: Public domain\r\n"
                    "text:    /res/licenses/sqlite.txt";      /* no blank line at the end */
    int n = licence_index_parse(t, strlen(t), e, LICENCE_MAX, NULL);
    CHECK_EQ(n, 2);
    CHECK_STR(e[0].name, "musl");
    CHECK_STR(e[0].version, "1.2.5");
    CHECK_STR(e[0].licence, "MIT");
    CHECK_STR(e[0].text, "/res/licenses/musl.txt");
    CHECK_STR(e[1].name, "SQLite");
    CHECK_STR(e[1].version, "");
    CHECK_STR(e[1].licence, "Public domain");
    CHECK_STR(e[1].text, "/res/licenses/sqlite.txt");
    int more = -1;
    CHECK_EQ(licence_index_parse(t, strlen(t), e, 1, &more), 1);   /* only room for one */
    CHECK_EQ(more, 1);                                              /* ... and it says so */
    CHECK_EQ(licence_index_parse(t, strlen(t), e, LICENCE_MAX, &more), 2);
    CHECK_EQ(more, 0);
    /* audit 17, L10: 30 entries, room for 24 - 6 more, none lost quietly */
    static char many[30 * 48];
    size_t mlen = 0;
    for (int i = 0; i < 30; i++)
        mlen += (size_t)snprintf(many + mlen, sizeof many - mlen, "name: part%d\ntext: /x%d\n\n",
                                 i, i);
    CHECK_EQ(licence_index_parse(many, mlen, e, 24, &more), 24);
    CHECK_EQ(more, 6);
    CHECK_STR(e[23].name, "part23");
    CHECK_EQ(licence_index_parse("", 0, e, LICENCE_MAX, NULL), 0);
    CHECK_EQ(licence_index_parse("# only a comment\n", 17, e, LICENCE_MAX, NULL), 0);
    /* A value longer than its field is cut, not spilled. */
    const char *longer = "name: a name longer than the forty bytes the field has room for\n"
                         "text: /x\n";
    CHECK_EQ(licence_index_parse(longer, strlen(longer), e, LICENCE_MAX, NULL), 1);
    CHECK_EQ(strlen(e[0].name), sizeof e[0].name - 1);

    /* The stick's own index (tools/make_licenses.sh): every entry read. */
    int h = file_open(LICENCE_INDEX_PATH, FILE_READ);
    if (h < 0) {
        printf("settings selftest: no %s (%s), its check skipped\n", LICENCE_INDEX_PATH,
               error_name(h));
        return;
    }
    static char index[LICENCE_INDEX_MAX];
    long got = 0, part;
    while (got < (long)sizeof index &&
           (part = file_read(h, index + got, sizeof index - (size_t)got)) > 0)
        got += part;
    handle_close(h);
    CHECK(got > 0 && got < (long)sizeof index);
    if (got <= 0)
        return;
    n = licence_index_parse(index, (size_t)got, e, LICENCE_MAX, &more);
    CHECK_EQ(more, 0);                  /* the stick's index fits whole */
    CHECK(n >= 12);
    int names = 0;
    for (size_t i = 0; i + 6 <= (size_t)got; i++)
        names += index[i] == 'n' && (i == 0 || index[i - 1] == '\n') &&
                 memcmp(index + i, "name:", 5) == 0;
    CHECK_EQ(n, names);
}

/* The Apps page: the command it types into the hidden shell, and how it
 * reads what Kondensar and sudo answer (transcripts as they print them,
 * prompts and the echoed command line included). */
static void test_apps(void)
{
    char command[96];
    CHECK(uninstall_command("hello-window", false, command, sizeof command));
    CHECK_STR(command, "uninstall hello-window --yes");
    CHECK(uninstall_command("hello-window", true, command, sizeof command));
    CHECK_STR(command, "uninstall hello-window --yes --delete-data");
    /* Nothing but an app's name ever reaches the shell. */
    CHECK(!uninstall_command("hello; format sata1", false, command, sizeof command));
    CHECK_STR(command, "");
    CHECK(!uninstall_command("", false, command, sizeof command));
    CHECK(!uninstall_command("../etc", false, command, sizeof command));
    CHECK(!uninstall_command("Hello", false, command, sizeof command));
    CHECK(!uninstall_command("hello-window", true, command, 20));    /* doesn't fit */
    CHECK(!uninstall_command(NULL, false, command, sizeof command));

#define VERDICT(t, name, d) uninstall_verdict((t), strlen(t), (name), (d), NULL)
    int deleted = -1;
    const char *done =
        "root@kovalen:/# uninstall hello-window --yes\n"
        "Uninstall hello-window 1.0. People's data (~/AppData/hello-window) is kept "
        "(--delete-data deletes it).\n"
        "hello-window uninstalled.\n"
        "root@kovalen:/# ";
    CHECK_EQ(VERDICT(done, "hello-window", &deleted), UNINSTALL_DONE);
    CHECK_EQ(deleted, 0);
    /* Another app's name in the line is not this one. */
    CHECK_EQ(VERDICT(done, "hello", NULL), UNINSTALL_FAILED);
    const char *with_data =
        "alice@kovalen:/home/alice> sudo uninstall hello-window --yes --delete-data\n"
        "root's password: \n"
        "Uninstall hello-window 2.0. Everyone's data of it (~/AppData/\n"
        "hello-window) is deleted too.\n"
        "hello-window uninstalled.\n"
        "Deleted /home/alice/AppData/hello-window\n"
        "Deleted /home/bob/AppData/hello-window\n"
        "alice@kovalen:/home/alice> ";
    CHECK_EQ(VERDICT(with_data, "hello-window", &deleted), UNINSTALL_DONE);
    CHECK_EQ(deleted, 2);
    /* Data a home kept (a link in the way): counted, never called deleted
     * (audit 18 H2, K1871). */
    int kept = -1;
    const char *partly =
        "hello-window uninstalled.\n"
        "Deleted /home/alice/AppData/hello-window (3 files, 1 folders)\n"
        "Skipped /home/bob/AppData/hello-window: a link is on the way there (never followed)\n"
        "1 home still holds data of hello-window (said above); 1 had it deleted.\n";
    CHECK_EQ(uninstall_verdict(partly, strlen(partly), "hello-window", &deleted, &kept),
             UNINSTALL_DONE);
    CHECK_EQ(deleted, 1);
    CHECK_EQ(kept, 1);
    CHECK_EQ(VERDICT("alice@kovalen:/> sudo uninstall x --yes\nroot's password: \n"
                     "Wrong password.\nalice@kovalen:/> ", "x", &deleted),
             UNINSTALL_WRONG_PASSWORD);
    CHECK_EQ(deleted, 0);
    CHECK_EQ(VERDICT("alice@kovalen:/> sudo uninstall x --yes\nroot's password: \n"
                     "Wrong password. The next try is possible in 4 s.\nalice@kovalen:/> ",
                     "x", NULL), UNINSTALL_WRONG_PASSWORD);
    CHECK_EQ(VERDICT("alice@kovalen:/> sudo uninstall x --yes\n"
                     "Too many wrong passwords. Try again in 30 s.\nalice@kovalen:/> ", "x",
                     NULL), UNINSTALL_TOO_MANY_TRIES);
    CHECK_EQ(VERDICT("root@kovalen:/# uninstall gone --yes\nUninstall gone. People's data "
                     "(~/AppData/\ngone) is kept (--delete-data deletes it).\n"
                     "uninstall: no app of that name is installed\nroot@kovalen:/# ", "gone",
                     NULL), UNINSTALL_NO_APP);
    CHECK_EQ(VERDICT("root@kovalen:/# uninstall x --yes\n"
                     "uninstall: no apps here (files not kept on the stick)\nroot@kovalen:/# ",
                     "x", NULL), UNINSTALL_NO_PLACE);
    /* The shell's root check, and Kondensar's. */
    CHECK_EQ(VERDICT("bob@kovalen:/> uninstall x --yes\nuninstall: only root may do this. "
                     "Try 'sudo uninstall x --yes'.\nbob@kovalen:/> ", "x", NULL),
             UNINSTALL_NOT_ROOT);
    CHECK_EQ(VERDICT("uninstall: only root removes apps (try: sudo uninstall x)\n", "x", NULL),
             UNINSTALL_NOT_ROOT);
    CHECK_EQ(VERDICT("root@kovalen:/# uninstall x --yes\nuninstall: I/O error\n"
                     "root@kovalen:/# ", "x", NULL), UNINSTALL_FAILED);
    CHECK_EQ(VERDICT("", "x", NULL), UNINSTALL_FAILED);
    /* "x uninstalled." echoed as part of a command line is not the answer. */
    CHECK_EQ(VERDICT("root@kovalen:/# echo x uninstalled.\nroot@kovalen:/# ", "x", NULL),
             UNINSTALL_FAILED);
#undef VERDICT
    for (int r = UNINSTALL_DONE; r <= UNINSTALL_FAILED; r++)
        CHECK(uninstall_result_text((enum uninstall_result)r)[0] != '\0');
    CHECK(text_contains(uninstall_result_text(UNINSTALL_WRONG_PASSWORD), "root's password"));
    CHECK(text_contains(uninstall_result_text(UNINSTALL_NO_PLACE), "stick"));

    static struct app_row rows[4];
    memset(rows, 0, sizeof rows);
    strlcpy(rows[0].title, "zebra", sizeof rows[0].title);
    strlcpy(rows[0].name, "zebra", sizeof rows[0].name);
    strlcpy(rows[1].title, "Hello Window", sizeof rows[1].title);
    strlcpy(rows[1].name, "hello-window", sizeof rows[1].name);
    strlcpy(rows[2].title, "apple", sizeof rows[2].title);
    strlcpy(rows[2].name, "b-apple", sizeof rows[2].name);
    strlcpy(rows[3].title, "Apple", sizeof rows[3].title);
    strlcpy(rows[3].name, "a-apple", sizeof rows[3].name);
    app_rows_sort(rows, 4);
    CHECK_STR(rows[0].name, "a-apple");
    CHECK_STR(rows[1].name, "b-apple");
    CHECK_STR(rows[2].name, "hello-window");
    CHECK_STR(rows[3].name, "zebra");
    app_rows_sort(rows, 0);

    CHECK_STR(program_base("hello-window"), "hello-window");
    CHECK_STR(program_base("bin/tool"), "tool");
}

/* The install window (page_install.c): the command it types (the
 * package's path is never in it: only our own path file's name), the
 * progress lines it follows, how it reads what the installer and sudo
 * answer, and what it says an install replaces. */
static void test_install(void)
{
    char command[SHELL_COMMAND_MAX];
    static const char sha[] = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
    /* The longest there is - sudo, an app name of the longest, a path
     * file name as long as the window keeps (63 bytes) - fits what the
     * shell job types (it once didn't: "name too long", K487). */
    CHECK(install_command("/tmp/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.path",
                          "abcdefghijklmnopqrstuvwxyz012345", sha, command,
                          sizeof command));
    CHECK_EQ(strlen("/tmp/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.path"), 63);
    CHECK(install_command("/tmp/settings-install-12-345-0.path", "hello-window", sha,
                          command, sizeof command));
    CHECK_STR(command, "install --path-file /tmp/settings-install-12-345-0.path --expect "
                       "hello-window --sha256 00112233445566778899aabbccddeeff0011223344556677"
                       "8899aabbccddeeff --progress --yes");
    /* audit 17, L7: the path file's name is random (another program
     * can't make it first), the file private and made new */
    char pf1[64], pf2[64];
    CHECK_EQ(install_path_file_write("/home/a/b c.kapp", pf1, sizeof pf1), 0);
    CHECK_EQ(install_path_file_write("/home/a/b c.kapp", pf2, sizeof pf2), 0);
    CHECK(strcmp(pf1, pf2) != 0);
    CHECK(strlen(pf1) == strlen("/tmp/settings-install-") + 16 + strlen(".path") &&
          strncmp(pf1, "/tmp/settings-install-", 22) == 0);
    for (size_t i = 22; i < 38 && i < strlen(pf1); i++)
        CHECK((pf1[i] >= '0' && pf1[i] <= '9') || (pf1[i] >= 'a' && pf1[i] <= 'f'));
    struct file_info pfi;
    CHECK_EQ(file_stat(pf1, &pfi), 0);
    CHECK_EQ(pfi.mode & 0777, 0600);
    CHECK_EQ((long)pfi.size, (long)strlen("/home/a/b c.kapp"));
    CHECK(install_command(pf1, "hello-window", sha, command, sizeof command));
    file_delete(pf1);
    file_delete(pf2);
    /* Nothing the shell could read differently gets in: no quote, space,
     * semicolon, control character - and only an app's name and a
     * SHA-256 (K487). */
    CHECK(!install_command("/tmp/a\"b.path", "x", sha, command, sizeof command));
    CHECK_STR(command, "");
    CHECK(!install_command("/tmp/a b.path", "x", sha, command, sizeof command));
    CHECK(!install_command("/tmp/a;reboot", "x", sha, command, sizeof command));
    CHECK(!install_command("/tmp/a\nb", "x", sha, command, sizeof command));
    CHECK(!install_command("tmp/relative", "x", sha, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "x;reboot", sha, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "Hello", sha, command, sizeof command));
    CHECK(!install_command(NULL, "x", sha, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "hello-window", sha, command, 60));
    CHECK(!install_command("/tmp/x.path", "x", NULL, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "x", "00ff", command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "x",
                           "00112233445566778899AABBCCDDEEFF00112233445566778899aabbccddeeff",
                           command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "x",
                           "0011223344556677 8899aabbccddeeff00112233445566778899aabbccddeef",
                           command, sizeof command));

    /* Progress: the last WHOLE "Progress:" line. */
    char stage[24];
    int percent = 7;
    CHECK(!install_progress("", 0, stage, sizeof stage, &percent));
    const char *p1 = "alice@kovalen:/> sudo install --path-file /tmp/x --progress --yes\n"
                     "root's password: \nProgress: checking 0%\nProgress: checking 45%\n"
                     "Progress: chec";
    CHECK(install_progress(p1, strlen(p1), stage, sizeof stage, &percent));
    CHECK_STR(stage, "checking");
    CHECK_EQ(percent, 45);
    const char *p2 = "Progress: unpacking 100%\nApp:     Hello Window (hello-window)\n"
                     "Progress: installing\n";
    CHECK(install_progress(p2, strlen(p2), stage, sizeof stage, &percent));
    CHECK_STR(stage, "installing");
    CHECK_EQ(percent, -1);
    const char *p3 = "Progress: unpacking 250%\n";
    CHECK(install_progress(p3, strlen(p3), stage, sizeof stage, &percent));
    CHECK_EQ(percent, -1);                  /* nonsense: no percent */

#define VERDICT(t, name) install_verdict((t), strlen(t), (name), detail, sizeof detail)
    char detail[200];
    const char *done =
        "root@kovalen:/# install --path-file /tmp/x.path --expect hello-window --progress "
        "--yes\nProgress: checking 0%\nProgress: checking 100%\n"
        "App:     Hello Window (hello-window)\nVersion: 1.0\nSize:    120 KiB in 5 files\n"
        "         A tiny window from an installed app\nProgress: unpacking 0%\n"
        "Progress: unpacking 100%\nProgress: installing\n"
        "Hello Window 1.0 installed. Start it from the menu, or: run hello-window\n"
        "root@kovalen:/# ";
    CHECK_EQ(VERDICT(done, "hello-window"), INSTALL_DONE);
    CHECK_EQ(VERDICT(done, "hello"), INSTALL_FAILED);          /* another app */
    CHECK_EQ(VERDICT("alice@kovalen:/> sudo install --path-file /tmp/x --yes\n"
                     "root's password: \nHello Window 2.0 updated. Start it from the menu, "
                     "or: run hello-window\nalice@kovalen:/> ", "hello-window"),
             INSTALL_UPDATED);
    /* A package's description (indented) can't pass for the answer. */
    CHECK_EQ(VERDICT("root@kovalen:/# install --path-file /tmp/x --yes\n"
                     "         Fake. Start it from the menu, or: run evil\n"
                     "install: evil was not installed: I/O error\nroot@kovalen:/# ", "evil"),
             INSTALL_FAILED);
    CHECK_STR(detail, "evil was not installed: I/O error");
    CHECK_EQ(VERDICT("alice@kovalen:/> sudo install --path-file /tmp/x --yes\n"
                     "root's password: \nWrong password.\nalice@kovalen:/> ", "x"),
             INSTALL_WRONG_PASSWORD);
    CHECK_EQ(VERDICT("alice@kovalen:/> sudo install --path-file /tmp/x --yes\n"
                     "Too many wrong passwords. Try again in 30 s.\nalice@kovalen:/> ", "x"),
             INSTALL_TOO_MANY_TRIES);
    CHECK_EQ(VERDICT("root@kovalen:/# install --path-file /tmp/x --yes\n"
                     "install: /disk/a\"b.kapp is refused: its program x is not in the "
                     "package\nroot@kovalen:/# ", "x"), INSTALL_REFUSED);
    CHECK_STR(detail, "its program x is not in the package");
    CHECK_EQ(VERDICT("root@kovalen:/# install --path-file /tmp/x --expect x --yes\n"
                     "install: /disk/x.kapp is refused: it is the app y now, not x\n"
                     "root@kovalen:/# ", "x"), INSTALL_REFUSED);
    CHECK_EQ(VERDICT("root@kovalen:/# install --path-file /tmp/x --yes\n"
                     "install: Installing apps needs your files kept on this stick, and "
                     "they are not:\nroot@kovalen:/# ", "x"), INSTALL_NO_PLACE);
    CHECK_EQ(VERDICT("bob@kovalen:/> install --path-file /tmp/x --yes\n"
                     "install: only root installs apps (try: sudo install /disk/x.kapp)\n"
                     "bob@kovalen:/> ", "x"), INSTALL_NOT_ROOT);
    CHECK_EQ(VERDICT("", "x"), INSTALL_FAILED);
    CHECK_STR(detail, "");
#undef VERDICT
    for (int r = INSTALL_DONE; r <= INSTALL_FAILED; r++)
        CHECK(install_result_text((enum install_result)r)[0] != '\0');
    CHECK(text_contains(install_result_text(INSTALL_WRONG_PASSWORD), "root's password"));

    char replaces[160];
    install_replaces_text("", "1.0", replaces, sizeof replaces);
    CHECK(text_contains(replaces, "new app"));
    install_replaces_text(NULL, "1.0", replaces, sizeof replaces);
    CHECK(text_contains(replaces, "new app"));
    install_replaces_text("1.0", "2.0", replaces, sizeof replaces);
    CHECK(text_contains(replaces, "Version 1.0") && text_contains(replaces, "data"));
    install_replaces_text("2.0", "2.0", replaces, sizeof replaces);
    CHECK(text_contains(replaces, "same version, 2.0"));
}

/* The sidebar's sub-pages (the owner's choice, 29 December 2026: option
 * D's bar with option E's dots): a sub-page has a dot and a piece of the
 * accent bar and no icon; the bar's pieces join from the first sub-page
 * to the last, under the parent's icon; a top-level page keeps its icon
 * and has no dot. In the dark and the high-contrast theme. */
static void test_sidebar(void)
{
    static const char *const icon[] = { "line", "icon" };
    static const char *const dot[] = { "line", "dot" };
    static const char *const piece[] = { "line", "bar", "piece" };
    int parent = category_find("personalisation");
    int first = category_find("personalisation/wallpaper");
    int last = category_find("personalisation/desktop-icons");  /* the last, K1023 */
    CHECK(parent >= 0 && first == parent + 1 && last > first);
    for (int contrast = 0; contrast < 2; contrast++) {
        kui_app *a = NULL;
        int r = settings_headless_start("personalisation/panel", 900, 900, &a);
        CHECK_EQ(r, 0);
        if (r == 0 && contrast) {
            struct kui_choices k = *kui_get_choices(kui_app_ui(a));
            k.high_contrast = true;
            int f = kui_app_follow(a, &k, NULL);
            r = f < 0 ? f : 0;
            CHECK_EQ(r, 0);
        }
        if (r == 0)
            r = settings_headless_settle(a, 900, 900, 4);
        CHECK_EQ(r, 0);
        struct gfx_rect p_icon, p_dot, s_icon, s_dot, s_piece, l_piece, l_dot;
        CHECK(settings_sidebar_rect(a, parent, icon, 2, &p_icon) && p_icon.w > 0);
        CHECK(!settings_sidebar_rect(a, parent, dot, 2, &p_dot));    /* no dot on top */
        CHECK(!settings_sidebar_rect(a, first, icon, 2, &s_icon));   /* no icon below */
        CHECK(settings_sidebar_rect(a, first, dot, 2, &s_dot) && s_dot.w > 0 &&
              s_dot.w == s_dot.h);
        CHECK(settings_sidebar_rect(a, first, piece, 3, &s_piece) && s_piece.w > 0);
        CHECK(settings_sidebar_rect(a, last, piece, 3, &l_piece));
        CHECK(settings_sidebar_rect(a, last, dot, 2, &l_dot));
        /* the bar: under the parent's icon (its middle within 2 pixels
         * at any scale: kui_px(2)), thin, its pieces in one line, the
         * dot after it, the first piece below the parent's row */
        int32_t two = kui_px(kui_app_ui(a), 2);
        int32_t bar_mid = s_piece.x + s_piece.w / 2, icon_mid = p_icon.x + p_icon.w / 2;
        CHECK(bar_mid - icon_mid <= two && icon_mid - bar_mid <= two);
        CHECK(s_piece.w <= kui_px(kui_app_ui(a), 4));
        CHECK(l_piece.x == s_piece.x && l_piece.w == s_piece.w);
        CHECK(s_dot.x > s_piece.x + s_piece.w && l_dot.x == s_dot.x);
        CHECK(s_piece.y > p_icon.y + p_icon.h / 2);
        CHECK(l_piece.y > s_piece.y);
        /* every top-level icon in one column, with sub-pages or without
         * (a page without them was 2 points left of one with them) */
        struct gfx_rect leaf_icon;
        CHECK(settings_sidebar_rect(a, category_find("display"), icon, 2, &leaf_icon) &&
              leaf_icon.x == p_icon.x && leaf_icon.w == p_icon.w);
        settings_headless_end(a);
    }
}

/* Settings > Storage > Trash: the numbers walked step by step (folders
 * counted inside), Empty Trash only after the yes in its dialog, done by a
 * transferk of the test's own (as Files' selftest starts one), refused
 * when run as administrator. In a Trash of its own, never the person's. */
static void trash_plant(const char *root, const char *name, const char *text)
{
    char path[FILE_PATH_MAX], note[FILE_PATH_MAX], body[200];
    snprintf(path, sizeof path, "%s/files/%s", root, name);
    snprintf(note, sizeof note, "%s/info/%s.trashinfo", root, name);
    snprintf(body, sizeof body, "[Trash Info]\nPath=/tmp/%s\nDeletionDate=2026-12-01T10:00:00\n",
             name);
    CHECK_EQ(file_save_atomic(path, text, strlen(text)), 0);
    CHECK_EQ(file_save_atomic(note, body, strlen(body)), 0);
}

static void trash_walk(void)
{
    page_trash.enter();
    for (int i = 0; i < 1000 && page_trash.work(uptime_ms()) != UINT64_MAX; i++)
        ;
}

static void test_trash(void)
{
    static const char root[] = "/tmp/settings-trash-test";
    char path[FILE_PATH_MAX];
    struct op_report rep = { 0 };
    (void)delete_tree(root, &rep, NULL);
    CHECK_EQ(dir_create(root), 0);
    CHECK_EQ(trash_prepare(root), 0);
    trash_page_use(NULL, root);
    uint64_t items, files, bytes;
    bool busy;
    trash_walk();
    CHECK(!trash_page_state(&items, &files, &bytes, &busy));
    CHECK(!busy && items == 0 && files == 0 && bytes == 0);
    /* two items: a 5-byte file and a folder of a 3- and a 4-byte file */
    trash_plant(root, "a.txt", "hello");
    snprintf(path, sizeof path, "%s/files/dir", root);
    CHECK_EQ(dir_create(path), 0);
    snprintf(path, sizeof path, "%s/files/dir/x", root);
    CHECK_EQ(file_save_atomic(path, "abc", 3), 0);
    snprintf(path, sizeof path, "%s/files/dir/y", root);
    CHECK_EQ(file_save_atomic(path, "abcd", 4), 0);
    trash_walk();
    trash_page_state(&items, &files, &bytes, &busy);
    CHECK(!busy && items == 2 && files == 3 && bytes == 12);
    /* The page as drawn (K895: the low-space and size rows under the age,
     * all three off), its pixels hashed; --golden-out saves it. */
    {
        kui_app *a = NULL;
        struct gfx_surface pic;
        CHECK_EQ(gfx_surface_alloc(&pic, 900, 900), 0);
        int r = settings_headless_start("storage/trash", 900, 900, &a);
        CHECK_EQ(r, 0);
        if (r == 0 && settings_headless_settle(a, 900, 900, 6) == 0) {
            kui_paint(kui_app_ui(a), &pic, true);
            CHECK(golden_check("settings", "trash", &pic, 0xbd9f2c0cf5454b4full) == 0);
        }
        if (a != NULL)
            settings_headless_end(a);
        gfx_surface_free(&pic);
    }

    /* Empty Trash: nothing before the yes; Cancel closes */
    page_trash.update(3, 0, NULL);                      /* ID_EMPTY      */
    CHECK(trash_page_state(&items, &files, &bytes, &busy));
    page_trash.update(5, 0, NULL);                      /* ID_CANCEL     */
    CHECK(!trash_page_state(&items, &files, &bytes, &busy));
    CHECK_EQ(trash_count(root), 2);
    /* as administrator: refused, saying why */
    app_test_root_task(true);
    page_trash.update(3, 0, NULL);
    page_trash.update(4, 0, NULL);                      /* ID_EMPTY_YES  */
    CHECK(text_contains(app_toast_text(), "administrator"));
    CHECK_EQ(trash_count(root), 2);
    app_test_root_task(false);

    /* a transferk of our own, on this Trash */
    char name[48], config[FILE_PATH_MAX];
    snprintf(name, sizeof name, "settings-selftest-%ld", (long)getpid());
    snprintf(config, sizeof config, "%s-journals", root);
    (void)delete_tree(config, &rep, NULL);
    const char *argv[] = { "/bin/transferk", "--test-port", name, "--config", config,
                           "--trash", root };
    int64_t pid = spawn("/bin/transferk", argv, 7);
    CHECK(pid > 0);
    bool up = false;
    for (uint64_t until = uptime_ms() + 5000; pid > 0 && uptime_ms() < until;) {
        struct tc_client c;
        if (tc_connect_name(&c, name) == 0) {
            tc_close(&c);
            up = true;
            break;
        }
        sleep_ms(10);
    }
    CHECK(up);
    if (up) {
        trash_page_use(name, root);
        trash_walk();
        page_trash.update(3, 0, NULL);
        page_trash.update(4, 0, NULL);
        CHECK(!trash_page_state(&items, &files, &bytes, &busy));     /* dialog closed */
        for (uint64_t until = uptime_ms() + 10000; uptime_ms() < until;) {
            page_trash.tick();
            trash_page_state(&items, &files, &bytes, &busy);
            if (!busy && trash_count(root) == 0)
                break;
            sleep_ms(20);
        }
        CHECK_EQ(trash_count(root), 0);
        CHECK(text_contains(app_toast_text(), "2 items"));
        /* their notes went with them */
        char origin[FILE_PATH_MAX];
        CHECK(trash_origin(root, "a.txt", origin) < 0);
        trash_walk();
        trash_page_state(&items, &files, &bytes, &busy);
        CHECK(items == 0 && bytes == 0);
    }
    if (pid > 0) {
        (void)kill(pid);
        int code;
        (void)wait_child(pid, &code);
    }
    trash_page_use(NULL, NULL);
    (void)delete_tree(config, &rep, NULL);
    (void)delete_tree(root, &rep, NULL);
}

/* Settings > Apps > Default apps (fileops' default_apps.c): the types,
 * the stored choice read as hostile text, the checks on a program, the
 * choice written, read back and used to open a file, a choice that no
 * longer works falling back, and the reset. In a folder of its own, so
 * the person's choices are never touched. */
/* Settings > Clipboard on the kernel's history: what it lists (nothing
 * private), Paste again, pins, Delete and Clear history; a save refused
 * leaves the kernel as it was; the items' text is in no meaning tree. */
static void put(const char *t)
{
    CHECK_EQ(clipboard_put_text(t, strlen(t)), 0);
}

static void test_clipboard(void)
{
    enum { ID_HISTORY = 1, ID_PASTE = 4, ID_PIN, ID_DELETE, ID_CLEAR };
    struct clipboard_history_config was, on = { 1, 10, 1, 0 }, now;
    CHECK_EQ(clipboard_history_config(&was), 0);
    CHECK_EQ(clipboard_history_configure(&on), 0);
    CHECK(clipboard_history_clear(true) >= 0);
    put("the first clip");
    CHECK_EQ(clipboard_put_text_private("hunter2 secret", 14), 0);
    put("the second clip");
    page_clipboard.enter();
    CHECK_EQ(clipboard_page_items(), 2);                /* never the private one */

    /* the drawn rows: their names say what, never the text */
    kui_app *a = NULL;
    int r = settings_headless_start("clipboard", 900, 1400, &a);
    CHECK_EQ(r, 0);
    if (r == 0)
        r = settings_headless_settle(a, 900, 1400, 4);
    static char text[64 * 1024];
    size_t n = r == 0 ? kui_meaning(kui_app_ui(a), text, sizeof text) : 0;
    CHECK(n > 0 && n < sizeof text);
    if (n > 0 && n < sizeof text) {
        CHECK(strstr(text, "Clipboard item 1: Text, 15 bytes") != NULL);
        CHECK(strstr(text, "Paste item 2 again") != NULL);
        CHECK(strstr(text, "second clip") == NULL && strstr(text, "first clip") == NULL);
        CHECK(strstr(text, "hunter2") == NULL);
    }
    if (a != NULL)
        settings_headless_end(a);

    /* Paste again: the older item is the clip once more, and on top */
    page_clipboard.update(ID_PASTE, 1, NULL);
    CHECK(text_contains(app_toast_text(), "again"));
    size_t len = 0;
    int err = 0;
    char *got = clipboard_get_text(&len, &err);
    CHECK(got != NULL && len == 14 && memcmp(got, "the first clip", 14) == 0);
    free(got);
    struct clipboard_history_entry e[4];
    CHECK_EQ(clipboard_history_list(e, 4), 2);
    CHECK(strcmp(e[0].preview, "the first clip") == 0);
    /* pin it; Clear history keeps it */
    page_clipboard.update(ID_PIN, 0, NULL);
    page_clipboard.update(ID_CLEAR, 0, NULL);
    CHECK(text_contains(app_toast_text(), "1 item forgotten"));
    CHECK_EQ(clipboard_page_items(), 1);
    CHECK_EQ(clipboard_history_list(e, 4), 1);
    CHECK(e[0].pinned == 1 && strcmp(e[0].preview, "the first clip") == 0);
    /* an index from a stale view does nothing */
    page_clipboard.update(ID_DELETE, 5, NULL);
    page_clipboard.update(ID_PASTE, -1, NULL);
    CHECK_EQ(clipboard_page_items(), 1);
    page_clipboard.update(ID_DELETE, 0, NULL);
    CHECK_EQ(clipboard_page_items(), 0);
    /* no settings file to save to (the selftest has none): refused, and
     * the kernel keeps what it had */
    page_clipboard.update(ID_HISTORY, 1, NULL);          /* the defaults say off */
    CHECK(text_contains(app_toast_text(), "could not be saved"));
    CHECK_EQ(clipboard_history_config(&now), 0);
    CHECK(now.enabled == 1 && now.max_items == 10);

    (void)clipboard_history_clear(true);
    CHECK_EQ(clipboard_history_configure(&was), 0);
    (void)clipboard_clear(0);
}

/* Settings > Notifications > Apps, on a record and switches of its own:
 * every sender listed newest first, a switch off written where the
 * desktop reads it, a switched-off sender the record let go kept in view,
 * switched back on, a stale index ignored, the switches the person's. */
static void write_record(const char *folder, const struct notify_record *r)
{
    struct settings *f = settings_open_in(folder, NOTIFY_RECORD_DOMAIN);
    CHECK(f != NULL);
    if (f == NULL)
        return;
    CHECK_EQ(settings_remove_all(f), 0);
    CHECK_EQ(notify_record_store(f, r), 0);
    CHECK_EQ(settings_save(f), 0);
    settings_close(f);
}

static bool allowed_on_disk(const char *folder, const char *subject)
{
    struct settings *s = settings_open_in(folder, NOTIFY_DOMAIN);
    bool on = notify_app_allowed(s, subject);
    settings_close(s);
    return on;
}

static bool breaks_on_disk(const char *folder, const char *subject)
{
    struct settings *s = settings_open_in(folder, NOTIFY_DOMAIN);
    bool on = notify_app_breaks_through(s, subject);
    settings_close(s);
    return on;
}

static void test_notifications(void)
{
    static const char folder[] = "/tmp/settings-notify-test";
    struct op_report rep = { 0 };
    (void)delete_tree(folder, &rep, NULL);
    CHECK_EQ(dir_create(folder), 0);
    static struct notify_record r;
    memset(&r, 0, sizeof r);
    CHECK_EQ(notify_record_note(&r, "app:chatty", false, 100), 0);
    CHECK_EQ(notify_record_note(&r, "bin:files", true, 200), 0);
    CHECK_EQ(notify_record_note(&r, "bin:files", true, 200), 0);
    write_record(folder, &r);
    notifications_page_use(folder);
    page_notifications.enter();
    CHECK_EQ(notifications_page_senders(), 2);
    /* newest first: Files is row 0; switched off, on disk for the desktop */
    page_notifications.update(4 + 0, 0, NULL);              /* ID_APP + 0, off */
    CHECK(!allowed_on_disk(folder, "bin:files"));
    CHECK(allowed_on_disk(folder, "app:chatty"));
    /* K1320: chatty's urgent ones let through Do Not Disturb (ID_URGENT,
     * ID_APP + NOTIFY_SENDERS_MAX, + its row); off by default */
    CHECK(!breaks_on_disk(folder, "app:chatty"));
    page_notifications.update(4 + NOTIFY_SENDERS_MAX + 1, 1, NULL);
    CHECK(breaks_on_disk(folder, "app:chatty"));
    CHECK(!breaks_on_disk(folder, "bin:files"));
    page_notifications.update(4 + NOTIFY_SENDERS_MAX + 40, 1, NULL);   /* no such row */
    /* the record forgets Files: still listed, to be switched on again */
    memset(&r, 0, sizeof r);
    CHECK_EQ(notify_record_note(&r, "app:chatty", false, 300), 0);
    write_record(folder, &r);
    page_notifications.enter();
    CHECK_EQ(notifications_page_senders(), 2);

    /* the page as an agent sees it: the switches are the person's */
    kui_app *a = NULL;
    int rr = settings_headless_start("notifications", 900, 1600, &a);
    CHECK_EQ(rr, 0);
    if (rr == 0) {
        CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
        kui_ui *ui = kui_app_ui(a);
        CHECK_EQ(kui_set_agents(ui, KUI_AGENTS_ON), 0);
        kui_id id = parts_anchor_control("Files");
        CHECK(id != 0);
        CHECK_EQ(kui_act(ui, id, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7), -EACCES);
        CHECK(!allowed_on_disk(folder, "bin:files"));
        settings_headless_end(a);
    }
    page_notifications.enter();
    /* chatty (last 300) first, then Files (put back, no time) */
    page_notifications.update(4 + 1, 1, NULL);              /* Files on again */
    CHECK(allowed_on_disk(folder, "bin:files"));
    page_notifications.enter();
    CHECK_EQ(notifications_page_senders(), 1);              /* the record's only */
    page_notifications.update(4 + 40, 0, NULL);             /* no such row */
    CHECK(allowed_on_disk(folder, "app:chatty"));
    /* K1320: the record lets chatty go: still listed while its urgent ones
     * are let through (no grant out of sight); switched off, it goes */
    memset(&r, 0, sizeof r);
    CHECK_EQ(notify_record_note(&r, "bin:files", true, 400), 0);
    write_record(folder, &r);
    page_notifications.enter();
    CHECK_EQ(notifications_page_senders(), 2);
    page_notifications.update(4 + NOTIFY_SENDERS_MAX + 1, 0, NULL);    /* chatty, put back */
    CHECK(!breaks_on_disk(folder, "app:chatty"));
    page_notifications.enter();
    CHECK_EQ(notifications_page_senders(), 1);
    notifications_page_use(NULL);
    (void)delete_tree(folder, &rep, NULL);
}

/* K1310: Settings > Notifications > Pop-ups, in a desktop.conf of the
 * test's own - every row drawn; the switch, the two position rows (the
 * alignment only for top or bottom, and kept when the edge changes), the
 * distance (out of range refused), the time (incl. "Until I close it",
 * and a choice of seconds turning it off again); hostile values in the
 * file read as the defaults. */
static void test_popups(void)
{
    const char *folder = "/tmp/settings-popups";
    (void)dir_create(folder);
    struct settings *was = app.desktop;
    app.desktop = settings_open_in(folder, "desktop");
    CHECK(app.desktop != NULL);
    kui_app *a = NULL;
    int r = settings_headless_start("notifications", 900, 1600, &a);
    CHECK_EQ(r, 0);
    if (r == 0) {
        CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
        static const char *const rows[] = { "Pop-ups", "Show pop-up notifications", "Position",
                                            "Alignment", "Distance from the panel",
                                            "How long a pop-up stays", "Show what is playing",
                                            "Do Not Disturb" };
        for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++)
            CHECK(parts_anchor(rows[i]) != 0);
        settings_headless_end(a);
    }
    struct kui_msg m = { .size = sizeof m };
    const char *sec = "notifications";
    /* defaults */
    CHECK(settings_get_bool(app.desktop, sec, "popups", true));
    /* the switch: off, then on */
    m.value = 0;
    page_notifications.update(200, 0, &m);                  /* ID_POPUPS */
    CHECK(!settings_get_bool(app.desktop, sec, "popups", true));
    m.value = 1;
    page_notifications.update(200, 0, &m);
    CHECK(settings_get_bool(app.desktop, sec, "popups", false));
    /* K1310 step 3: "Show what is playing", on by default, its own switch
     * (pop-ups off leave it as it is) */
    CHECK(settings_get_bool(app.desktop, sec, "media_island", true));
    m.value = 0;
    page_notifications.update(204, 0, &m);                  /* ID_MEDIA */
    CHECK(!settings_get_bool(app.desktop, sec, "media_island", true));
    CHECK(settings_get_bool(app.desktop, sec, "popups", false));
    m.value = 1;
    page_notifications.update(204, 0, &m);
    CHECK(settings_get_bool(app.desktop, sec, "media_island", false));
    /* position: Top, then Right; Bottom keeps Right; Follow; alignment
     * refused while following */
    page_notifications.update(201, 1, NULL);                /* ID_EDGE: Top */
    CHECK(strcmp(settings_get_string(app.desktop, sec, "popup_position", ""), "top-center") == 0);
    page_notifications.update(202, 2, NULL);                /* ID_ALIGN: Right */
    CHECK(strcmp(settings_get_string(app.desktop, sec, "popup_position", ""), "top-right") == 0);
    page_notifications.update(201, 2, NULL);                /* Bottom */
    CHECK(strcmp(settings_get_string(app.desktop, sec, "popup_position", ""),
                 "bottom-right") == 0);
    page_notifications.update(202, 0, NULL);                /* Left */
    CHECK(strcmp(settings_get_string(app.desktop, sec, "popup_position", ""),
                 "bottom-left") == 0);
    page_notifications.update(201, 0, NULL);                /* Follow the panel */
    CHECK(strcmp(settings_get_string(app.desktop, sec, "popup_position", ""), "taskbar") == 0);
    page_notifications.update(202, 2, NULL);                /* no alignment then */
    CHECK(strcmp(settings_get_string(app.desktop, sec, "popup_position", ""), "taskbar") == 0);
    page_notifications.update(201, 7, NULL);                /* no such edge */
    CHECK(strcmp(settings_get_string(app.desktop, sec, "popup_position", ""), "taskbar") == 0);
    /* distance: 0..48 */
    m.value = 0;
    page_notifications.update(203, 0, &m);                  /* ID_DISTANCE */
    CHECK_EQ(settings_get_int(app.desktop, sec, "popup_distance", 99), 0);
    m.value = 48;
    page_notifications.update(203, 0, &m);
    CHECK_EQ(settings_get_int(app.desktop, sec, "popup_distance", 99), 48);
    m.value = 49;
    page_notifications.update(203, 0, &m);
    CHECK_EQ(settings_get_int(app.desktop, sec, "popup_distance", 99), 48);
    m.value = -1;
    page_notifications.update(203, 0, &m);
    CHECK_EQ(settings_get_int(app.desktop, sec, "popup_distance", 99), 48);
    /* time: until closed, then 30 s turns it off again */
    page_notifications.update(2, PREFS_TOAST_CHOICE_COUNT, NULL);   /* ID_DURATION */
    CHECK(settings_get_bool(app.desktop, sec, "toast_until_closed", false));
    page_notifications.update(2, 3, NULL);
    CHECK(!settings_get_bool(app.desktop, sec, "toast_until_closed", true));
    CHECK_EQ(settings_get_int(app.desktop, sec, "toast_seconds", 0), 30);
    page_notifications.update(2, PREFS_TOAST_CHOICE_COUNT + 1, NULL);   /* no such choice */
    CHECK(!settings_get_bool(app.desktop, sec, "toast_until_closed", true));
    /* audit 17, M2: an agent's message that got past kui changes none of
     * the person's controls (the page's second lock) */
    struct kui_msg agent = { .size = sizeof agent, .source = KUI_SOURCE_AGENT, .agent = 7,
                             .value = 1 };
    bool quiet = settings_get_bool(app.desktop, sec, "do_not_disturb", false);
    agent.value = !quiet;
    page_notifications.update(1, 0, &agent);                /* ID_DND */
    CHECK(settings_get_bool(app.desktop, sec, "do_not_disturb", false) == quiet);
    agent.value = 0;
    page_notifications.update(200, 0, &agent);              /* ID_POPUPS */
    CHECK(settings_get_bool(app.desktop, sec, "popups", false));
    page_notifications.update(201, 1, &agent);              /* ID_EDGE */
    CHECK(strcmp(settings_get_string(app.desktop, sec, "popup_position", ""), "taskbar") == 0);
    CHECK(!settings_dirty(app.desktop));
    /* the lid, the desktop's layout and the keyboard layout likewise */
    const char *lid = settings_get_string(app.desktop, "power", "lid", "shutdown");
    bool lid_nothing = strcmp(lid, "nothing") == 0;
    page_power.update(1, lid_nothing ? 0 : 1, &agent);      /* ID_LID */
    CHECK((strcmp(settings_get_string(app.desktop, "power", "lid", "shutdown"), "nothing") ==
           0) == lid_nothing);
    const char *style = settings_get_string(app.desktop, "layout", "style", "pantheon");
    bool classic = strcmp(style, "classic") == 0;
    page_appearance.update(1, classic ? 0 : 1, &agent);     /* ID_STYLE */
    CHECK((strcmp(settings_get_string(app.desktop, "layout", "style", "pantheon"), "classic") ==
           0) == classic);
    struct input_state before_keys;
    bool keys = input_state(&before_keys) == 0;
    page_keyboard.update(1, 1, &agent);                     /* ID_LAYOUT: not the first */
    struct input_state after_keys;
    if (keys && input_state(&after_keys) == 0)
        CHECK(memcmp(before_keys.layout, after_keys.layout, sizeof before_keys.layout) == 0);
    CHECK(!settings_dirty(app.desktop));
    /* the launcher's Pinned switch reaches the desktop's file (it once
     * went to the window choices and was dropped) - the person's press */
    if (!classic) {
        bool pinned = settings_get_bool(app.desktop, "launcher", "show_pinned", true);
        struct kui_msg person = { .size = sizeof person, .value = !pinned };
        page_appearance.update(8, 0, &person);              /* ID_PINNED */
        CHECK(settings_get_bool(app.desktop, "launcher", "show_pinned", true) == !pinned);
        person.value = pinned;
        page_appearance.update(8, 0, &person);
        CHECK(settings_get_bool(app.desktop, "launcher", "show_pinned", true) == pinned);
    }
    /* hostile values read as the defaults (desktop_prefs.h) */
    settings_set_string(app.desktop, sec, "popup_position", "middle-ish");
    settings_set_int(app.desktop, sec, "popup_distance", 4000);
    CHECK(prefs_popup_position(settings_get_string(app.desktop, sec, "popup_position", "")) ==
          PREFS_POPUP_FOLLOW);
    CHECK_EQ(prefs_popup_distance(settings_get_int(app.desktop, sec, "popup_distance", 0)),
             PREFS_POPUP_DISTANCE_DEFAULT);
    settings_close(app.desktop);
    app.desktop = was;
    struct op_report rep = { 0 };
    (void)delete_tree(folder, &rep, NULL);
}

static void test_defaults(void)
{
    struct default_choice c;
    char text[300];
    /* the stored text */
    CHECK_EQ(default_choice_parse(NULL, &c), 0);
    CHECK(c.kind == DC_BUILTIN);
    CHECK_EQ(default_choice_parse("", &c), 0);
    CHECK_EQ(default_choice_parse("bin:paint", &c), 0);
    CHECK(c.kind == DC_SYSTEM && strcmp(c.value, "paint") == 0);
    CHECK_EQ(default_choice_parse("app:video", &c), 0);
    CHECK(c.kind == DC_APP);
    CHECK_EQ(default_choice_parse("path:/home/a/b", &c), 0);
    CHECK(c.kind == DC_PATH && strcmp(c.value, "/home/a/b") == 0);
    static const char *const hostile[] = {
        "paint", "bin:", "bin:/bin/paint", "bin:a b", "bin:..", "bin:-x", "app:a/b",
        "path:", "path:relative", "path:/a/../b", "path:/a//b", "path:/a/./b", "path:/a/",
        "path:/", "path:/a\nb", "BIN:paint", " bin:paint", "bin:paint\x01",
        "bin:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    };
    for (size_t i = 0; i < sizeof hostile / sizeof hostile[0]; i++) {
        CHECK_EQ(default_choice_parse(hostile[i], &c), -EINVAL);
        CHECK(c.kind == DC_BUILTIN && c.value[0] == '\0');
    }
    char longpath[300];
    memset(longpath, 'a', sizeof longpath);
    memcpy(longpath, "path:/", 6);
    longpath[sizeof longpath - 1] = '\0';
    CHECK_EQ(default_choice_parse(longpath, &c), -EINVAL);
    c.kind = DC_PATH;
    strlcpy(c.value, "/home/x/my tool", sizeof c.value);
    CHECK_EQ(default_choice_format(&c, text, sizeof text), 0);
    CHECK_STR(text, "path:/home/x/my tool");
    CHECK_EQ(default_choice_format(&c, text, 8), -ENAMETOOLONG);
    CHECK_STR(text, "");
    c.kind = DC_BUILTIN;
    CHECK_EQ(default_choice_format(&c, text, sizeof text), -EINVAL);
    c.kind = DC_SYSTEM;
    strlcpy(c.value, "a/b", sizeof c.value);
    CHECK_EQ(default_choice_format(&c, text, sizeof text), -EINVAL);
    /* the types */
    CHECK(default_type_by_name("a.kapp") == DT_PACKAGES);
    CHECK(default_type_by_name("A.KAPP") == DT_COUNT);  /* spelled so, as `install` wants */
    CHECK(default_type_by_name(".kapp") == DT_COUNT);
    CHECK(default_type_by_name("x.tar.gz") == DT_ARCHIVES);
    CHECK(default_type_by_name("X.ZIP") == DT_ARCHIVES);
    CHECK(default_type_by_name("r.PDF") == DT_PDF);
    CHECK(default_type_by_name("r.docx") == DT_DOCUMENTS);
    CHECK(default_type_by_name(".pdf") == DT_COUNT);
    CHECK(default_type_of("/a/p.png", KIND_IMAGE) == DT_PICTURES);
    CHECK(default_type_of("/a/s.mp3", KIND_AUDIO) == DT_MUSIC);
    CHECK(default_type_of("/a/f.mkv", KIND_VIDEO) == DT_VIDEO);
    CHECK(default_type_of("/a/n.txt", KIND_TEXT) == DT_TEXT);
    CHECK(default_type_of("/a/n.zip", KIND_FILE) == DT_ARCHIVES);
    CHECK(default_type_of("/a/n.bin", KIND_FILE) == DT_OTHER);
    CHECK(default_type_of("/a", KIND_FOLDER) == DT_COUNT);
    CHECK(default_type_by_key("pictures") == DT_PICTURES && default_type_by_key("x") == DT_COUNT);
    for (int t = 0; t < DT_COUNT; t++) {
        const struct default_type_info *info = default_type_info((enum default_type)t);
        CHECK(info != NULL && (int)default_type_by_key(info->key) == t);
    }
    CHECK(default_type_info(DT_COUNT) == NULL);

    /* the checks on a program */
    char why[200];
    c.kind = DC_SYSTEM;
    strlcpy(c.value, "paint", sizeof c.value);
    CHECK_EQ(default_app_check(&c, why, sizeof why), 0);
    strlcpy(c.value, "kosh", sizeof c.value);          /* in /bin, not an app */
    CHECK_EQ(default_app_check(&c, why, sizeof why), -EINVAL);
    CHECK(why[0] != '\0');
    c.kind = DC_APP;
    strlcpy(c.value, "no-such-app", sizeof c.value);
    CHECK_EQ(default_app_check(&c, why, sizeof why), -ENOENT);
    c.kind = DC_PATH;
    /* /bin by its place: refused (the list has its apps, by name; the
     * fresh review: a text file could have been opened by the shell) */
    strlcpy(c.value, "/bin/notepad", sizeof c.value);
    CHECK_EQ(default_app_check(&c, why, sizeof why), -EINVAL);
    CHECK(text_contains(why, "list"));
    strlcpy(c.value, "/bin/kosh", sizeof c.value);
    CHECK_EQ(default_app_check(&c, why, sizeof why), -EINVAL);
    strlcpy(c.value, "/res/licenses/INDEX.txt", sizeof c.value);
    CHECK_EQ(default_app_check(&c, why, sizeof why), -ENOEXEC);
    strlcpy(c.value, "/bin", sizeof c.value);
    CHECK_EQ(default_app_check(&c, why, sizeof why), -EINVAL);
    strlcpy(c.value, "/tmp/no-such-program", sizeof c.value);
    CHECK_EQ(default_app_check(&c, why, sizeof why), -ENOENT);
    /* The checks on a chosen program, each where it can be seen: a test
     * kernel's /home and /config are FAT (no modes to change, no links),
     * and /tmp is everyone's (1777), so the folder check refuses all in
     * it - after the file's own checks, which come first.
     *   on FAT    an ELF file there passes the file's and the folders'
     *             checks: execution control refuses it (not a trusted
     *             place), and says so;
     *   in /tmp   writable by others: refused for the file; else for its
     *             folder (fresh review: the folders on the way were not
     *             looked at); a link to the shell: refused as a link; a
     *             folder that is a link to /bin: refused (here for /tmp,
     *             else as a link - never run). */
    char fat_dir[64], fat_prog[96];
    {
        struct file_info top;
        const char *base = file_lstat("/home", &top) == 0 && top.type == FILE_TYPE_DIR &&
                                   top.uid == 0 && (top.mode & 022) == 0
                               ? "/home" : "/config";
        snprintf(fat_dir, sizeof fat_dir, "%s/settings-default-progs", base);
        snprintf(fat_prog, sizeof fat_prog, "%s/fake", fat_dir);
    }
    static const char progs[] = "/tmp/settings-default-progs";
    static const char fake[] = "/tmp/settings-default-progs/fake";
    static const char to_shell[] = "/tmp/settings-default-progs/shell";
    static const char to_bin[] = "/tmp/settings-default-progs/bin";
    (void)dir_create(fat_dir);
    int h = file_open(fat_prog, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    if (h >= 0) {
        CHECK_EQ(file_write(h, "\x7f" "ELF....", 8), 8);
        handle_close(h);
        (void)file_chmod(fat_prog, 0755);
        strlcpy(c.value, fat_prog, sizeof c.value);
        CHECK_EQ(default_app_check(&c, why, sizeof why), -EUNTRUSTED);
        CHECK(text_contains(why, "trusted"));
        file_delete(fat_prog);
    }
    dir_delete(fat_dir);
    (void)dir_create(progs);
    CHECK_EQ(file_chmod(progs, 0755), 0);
    h = file_open(fake, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    if (h >= 0) {
        CHECK_EQ(file_write(h, "\x7f" "ELF....", 8), 8);
        handle_close(h);
        strlcpy(c.value, fake, sizeof c.value);
        CHECK_EQ(file_chmod(fake, 0777), 0);
        CHECK_EQ(default_app_check(&c, why, sizeof why), -EPERM);
        CHECK(text_contains(why, "change") && !text_contains(why, "folder"));
        CHECK_EQ(file_chmod(fake, 0755), 0);
        CHECK_EQ(default_app_check(&c, why, sizeof why), -EPERM);
        CHECK(text_contains(why, "folder"));
        file_delete(fake);
    }
    CHECK_EQ(file_symlink("/bin/kosh", to_shell), 0);
    strlcpy(c.value, to_shell, sizeof c.value);
    CHECK_EQ(default_app_check(&c, why, sizeof why), -EINVAL);
    CHECK(text_contains(why, "link"));
    CHECK_EQ(file_symlink("/bin", to_bin), 0);
    strlcpy(c.value, "/tmp/settings-default-progs/bin/kosh", sizeof c.value);
    CHECK(default_app_check(&c, why, sizeof why) < 0);
    CHECK(text_contains(why, "folder"));
    file_delete(to_shell);
    file_delete(to_bin);
    dir_delete(progs);

    /* written, read back, used, refused, reset - in a folder of its own */
    static const char folder[] = "/tmp/settings-defaults-test";
    dir_create(folder);
    default_apps_test_folder(folder);
    CHECK_EQ(default_apps_reset(), 0);
    struct open_command cmd;
    open_command_for("/tmp/x.png", KIND_IMAGE, &cmd);
    CHECK_STR(cmd.program, "imgview");
    CHECK(cmd.flag == NULL && !cmd.runs_itself && !cmd.fell_back && cmd.type == DT_PICTURES);
    open_command_for("/tmp/x.kapp", KIND_FILE, &cmd);
    CHECK_STR(cmd.program, "settings");
    CHECK(cmd.flag != NULL && strcmp(cmd.flag, "--install-app") == 0);
    open_command_for("/bin/paint", KIND_PROGRAM, &cmd);
    CHECK(cmd.runs_itself && strcmp(cmd.program, "/bin/paint") == 0);
    /* K1458: a name with a type opens by that type whatever the bytes;
     * only a name without one runs by them. */
    static const char elf[] = "\x7f" "ELF" "\x02\x01\x01";
    static const char disguised[] = "/tmp/settings-defaults-test/holiday.jpg";
    static const char bare[] = "/tmp/settings-defaults-test/tool";
    CHECK_EQ(file_save_atomic(disguised, elf, sizeof elf - 1), 0);
    CHECK_EQ(file_save_atomic(bare, elf, sizeof elf - 1), 0);
    open_command_for(disguised, KIND_IMAGE, &cmd);
    CHECK(!cmd.runs_itself && strcmp(cmd.program, "imgview") == 0);
    CHECK(!opens_as_program(disguised, KIND_IMAGE));
    open_command_for(bare, KIND_FILE, &cmd);
    CHECK(cmd.runs_itself && strcmp(cmd.program, bare) == 0);
    CHECK(opens_as_program(bare, KIND_FILE));
    file_delete(disguised);
    file_delete(bare);
    c.kind = DC_SYSTEM;
    strlcpy(c.value, "paint", sizeof c.value);
    CHECK_EQ(default_app_write(DT_PICTURES, &c, why, sizeof why), 0);
    struct default_choice back;
    default_app_read(DT_PICTURES, &back);
    CHECK(back.kind == DC_SYSTEM && strcmp(back.value, "paint") == 0);
    open_command_for("/tmp/x.png", KIND_IMAGE, &cmd);
    CHECK_STR(cmd.program, "paint");
    CHECK(!cmd.fell_back);
    char title[64];
    default_choice_title(DT_PICTURES, &back, title, sizeof title);
    CHECK_STR(title, "Paint");
    /* a refused choice is not written */
    strlcpy(c.value, "kosh", sizeof c.value);
    CHECK(default_app_write(DT_PICTURES, &c, why, sizeof why) < 0);
    default_app_read(DT_PICTURES, &back);
    CHECK(strcmp(back.value, "paint") == 0);
    /* a choice that stopped working (written by hand): the built-in, said */
    struct settings *raw = settings_open_in(folder, DEFAULT_APPS_DOMAIN);
    CHECK(raw != NULL);
    CHECK_EQ(settings_set_string(raw, DEFAULT_APPS_SECTION, "text", "path:/tmp/gone"), 0);
    CHECK_EQ(settings_set_string(raw, DEFAULT_APPS_SECTION, "music", "rm -rf /"), 0);
    CHECK_EQ(settings_save(raw), 0);
    settings_close(raw);
    open_command_for("/tmp/n.txt", KIND_TEXT, &cmd);
    CHECK_STR(cmd.program, "notepad");
    CHECK(cmd.fell_back);
    open_command_for("/tmp/s.mp3", KIND_AUDIO, &cmd);
    CHECK_STR(cmd.program, "music");                /* not understood: the built-in */
    default_app_read(DT_MUSIC, &back);
    CHECK(back.kind == DC_BUILTIN);
    /* the page: every type listed, the agent kept off */
    kui_app *a = NULL;
    int r = settings_headless_start("apps/defaults", 900, 2000, &a);
    CHECK_EQ(r, 0);
    if (r == 0) {
        CHECK_EQ(settings_headless_settle(a, 900, 2000, 4), 0);
        for (int t = 0; t < DT_COUNT; t++)
            CHECK(parts_anchor(default_type_info((enum default_type)t)->title) != 0);
        kui_ui *ui = kui_app_ui(a);
        CHECK_EQ(kui_set_agents(ui, KUI_AGENTS_ON), 0);
        kui_id id = parts_anchor_control("Pictures");
        CHECK(id != 0);
        CHECK_EQ(kui_act(ui, id, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7), -EACCES);
        settings_headless_end(a);
    }
    CHECK_EQ(default_apps_reset(), 0);
    default_app_read(DT_PICTURES, &back);
    CHECK(back.kind == DC_BUILTIN);
    default_apps_test_folder(NULL);
    struct settings *gone = settings_open_in(folder, DEFAULT_APPS_DOMAIN);
    if (gone != NULL) {
        settings_remove_all(gone);
        settings_save(gone);
        settings_close(gone);
    }
    dir_delete(folder);
}

/* K1023: Personalisation > Desktop icons, on a desktop.conf of the
 * test's own: every row and heading drawn (the search's anchors), an
 * assistant may change a distance (appearance, as the theme) but not
 * the arrangement or Reset (-EACCES from kui, and update() refuses a
 * forged message too); the person can; Align is greyed under Auto
 * arrange; the margin rows name the side the icons start from; Reset
 * removes the keys; hostile values in the file read as the defaults or
 * pulled into range. */
static void test_desktop_icons(void)
{
    const char *folder = "/tmp/settings-desk-icons";
    (void)dir_create(folder);
    struct settings *was = app.desktop;
    app.desktop = settings_open_in(folder, "desktop");
    CHECK(app.desktop != NULL);
    struct desk_icon_prefs p;
    kui_app *a = NULL;
    int r = settings_headless_start("personalisation/desktop-icons", 900, 1600, &a);
    CHECK_EQ(r, 0);
    if (r == 0) {
        CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
        static const char *const anchors[] = { "Preview", "Icons", "Distances", "Arrangement",
                                               "Start again" };
        for (size_t i = 0; i < sizeof anchors / sizeof anchors[0]; i++)
            CHECK(parts_anchor(anchors[i]) != 0);
        static const char *const rows[] = { "Icon size", "Start from", "From the left edge",
                                            "From the top edge", "Gap between columns",
                                            "Gap between rows", "Auto arrange icons",
                                            "Align icons to grid", "Usual layout" };
        for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++)
            CHECK(parts_anchor_control(rows[i]) != 0);
        kui_ui *ui = kui_app_ui(a);
        CHECK_EQ(kui_set_agents(ui, KUI_AGENTS_ON), 0);
        /* an assistant: a distance yes ... */
        CHECK_EQ(kui_act_value(ui, parts_anchor_control("From the left edge"), 40,
                               KUI_SOURCE_AGENT, 7), 0);
        CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
        desk_icon_prefs_load(app.desktop, &p);
        CHECK_EQ(p.margin_x, 40);
        CHECK_EQ(kui_act_value(ui, parts_anchor_control("Gap between rows"), 5000,
                               KUI_SOURCE_PERSON, 0), 0);    /* typed past the end */
        CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
        desk_icon_prefs_load(app.desktop, &p);
        CHECK_EQ(p.gap_y, DESK_GAP_MAX);
        /* ... the arrangement and Reset no */
        kui_id au = parts_anchor_control("Auto arrange icons");
        CHECK_EQ(kui_act(ui, au, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7), -EACCES);
        CHECK_EQ(kui_act(ui, parts_anchor_control("Align icons to grid"), KUI_ACT_PRESS,
                         KUI_SOURCE_AGENT, 7), -EACCES);
        CHECK_EQ(kui_act(ui, parts_anchor_control("Usual layout"), KUI_ACT_PRESS,
                         KUI_SOURCE_AGENT, 7), -EACCES);
        struct kui_msg forged = { .source = KUI_SOURCE_AGENT, .value = 1 };
        page_desktop_icons.update(7 /* ID_AUTO */, 0, &forged);
        desk_icon_prefs_load(app.desktop, &p);
        CHECK(p.arrange == DESK_ARRANGE_FREE);
        CHECK(strstr(app_toast_text(), "Only the person") != NULL);
        /* the person: Auto arrange on, and Align greyed */
        CHECK_EQ(kui_act(ui, au, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0), 0);
        CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
        desk_icon_prefs_load(app.desktop, &p);
        CHECK(p.arrange == DESK_ARRANGE_AUTO);
        CHECK_EQ(kui_act(ui, parts_anchor_control("Align icons to grid"), KUI_ACT_PRESS,
                         KUI_SOURCE_PERSON, 0), -EPERM);
        /* from the bottom right: the rows say so */
        p.start = DESK_START_BOTTOM_RIGHT;
        CHECK_EQ(desk_icon_prefs_write(app.desktop, &p), 0);
        CHECK_EQ(settings_save(app.desktop), 0);
        settings_headless_end(a);           /* the page opened again on it */
        a = NULL;
        r = settings_headless_start("personalisation/desktop-icons", 900, 1600, &a);
        CHECK_EQ(r, 0);
        if (r < 0)
            goto hostile;
        ui = kui_app_ui(a);
        CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
        CHECK(parts_anchor("From the right edge") != 0);
        CHECK(parts_anchor("From the bottom edge") != 0);
        CHECK(parts_anchor("From the left edge") == 0);
        /* Reset by the person: the keys go, the defaults are back */
        CHECK_EQ(kui_act(ui, parts_anchor_control("Usual layout"), KUI_ACT_PRESS,
                         KUI_SOURCE_PERSON, 0), 0);
        CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
        CHECK(settings_get_string(app.desktop, DESK_ICONS_SECTION, "start", NULL) == NULL);
        struct desk_icon_prefs d;
        desk_icon_prefs_load(app.desktop, &p);
        desk_icon_prefs_default(&d);
        CHECK(desk_icon_prefs_same(&p, &d));
        settings_headless_end(a);
    }
hostile:
    /* Hostile values written by hand. */
    settings_set_string(app.desktop, DESK_ICONS_SECTION, "size", "gigantic");
    settings_set_int(app.desktop, DESK_ICONS_SECTION, "margin_x", 1000000);
    settings_set_int(app.desktop, DESK_ICONS_SECTION, "margin_y", -3);
    settings_set_string(app.desktop, DESK_ICONS_SECTION, "gap_x", "wide");
    settings_set_bool(app.desktop, DESK_ICONS_SECTION, "arrange", true);
    settings_set_int(app.desktop, DESK_ICONS_SECTION, "snap", 3);
    desk_icon_prefs_load(app.desktop, &p);
    CHECK(p.size == DESK_ICON_MEDIUM && p.margin_x == DESK_MARGIN_MAX && p.margin_y == 0 &&
          p.gap_x == DESK_GAP_DEFAULT && p.arrange == DESK_ARRANGE_FREE && p.snap);
    settings_remove_all(app.desktop);
    settings_save(app.desktop);
    settings_close(app.desktop);
    app.desktop = was;
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/desktop.conf", folder);
    file_delete(path);
    dir_delete(folder);
}

/* K1030-K1033: Settings > Personalisation > Panel, the Applications
 * launcher's section. Each toolbar button hidden and shown by its switch
 * (the person's press, end to end into [launcher]); an agent refused;
 * with the panel's power menu hidden, Lock and Power shown on and greyed
 * (the safe minimum) while the rest can still go; the grid's numbers
 * pulled into range however they arrive; Reset to defaults, greyed when
 * there is nothing to reset; (K1043) the height limit: off by default,
 * the person turns it on and sets it, an agent refused, values pulled
 * into range, Reset takes it away; hand-edited junk in the file drawn
 * without harm. In a settings folder of its own. */
static bool meaning_line(kui_ui *ui, const char *name, char *line, size_t size)
{
    static char text[262144];
    size_t n = kui_meaning(ui, text, sizeof text);
    CHECK(n < sizeof text);
    char quoted[96];
    snprintf(quoted, sizeof quoted, "name=\"%s\"", name);
    const char *at = strstr(text, quoted);
    if (at == NULL)
        return false;
    const char *start = at, *end = strchr(at, '\n');
    while (start > text && start[-1] != '\n')
        start--;
    size_t len = end != NULL ? (size_t)(end - start) : strlen(start);
    if (len >= size)
        len = size - 1;
    memcpy(line, start, len);
    line[len] = '\0';
    return true;
}

static void launcher_switch_is(kui_ui *ui, const char *title, bool checked, bool disabled)
{
    char name[80], line[512];
    snprintf(name, sizeof name, "Show %s in the launcher", title);
    bool found = meaning_line(ui, name, line, sizeof line);
    checks++;
    if (!found || (strstr(line, "checked") != NULL) != checked ||
        (strstr(line, "disabled") != NULL) != disabled) {
        failures++;
        printf("settings selftest: FAILED: launcher switch \"%s\": %s (wanted %s%s)\n", title,
               found ? line : "not found", checked ? "on" : "off", disabled ? ", greyed" : "");
    }
}

/* Describe the page again (a change written without a message from the
 * page, as another program's): a frame of another size makes kui ask. */
static void launcher_redescribe(kui_app *a)
{
    CHECK_EQ(kui_app_frame(a, 900, 3201), 0);
    CHECK_EQ(settings_headless_settle(a, 900, 3200, 4), 0);
}

static const char *launcher_hidden_now(void)
{
    return settings_get_string(app.desktop, "launcher", "hidden_shortcuts", "");
}

static void test_launcher_section(void)
{
    static const char *const titles[] = { "Home folder", "Search", "Settings", "Lock", "Power" };
    static const char *const names[] = { "home", "search", "settings", "lock", "power" };
    char folder[64];
    snprintf(folder, sizeof folder, "/tmp/settings-launcher-%ld", (long)getpid());
    struct op_report rep = { 0 };
    (void)delete_tree(folder, &rep, NULL);
    CHECK_EQ(dir_create(folder), 0);
    struct settings *saved = app.desktop;
    app.desktop = settings_open_in(folder, "desktop");
    CHECK(app.desktop != NULL);
    if (app.desktop == NULL) {
        app.desktop = saved;
        return;
    }
    kui_app *a = NULL;
    int r = settings_headless_start("personalisation/panel", 900, 3200, &a);
    CHECK_EQ(r, 0);
    if (r == 0) {
        kui_ui *ui = kui_app_ui(a);
        CHECK_EQ(kui_set_agents(ui, KUI_AGENTS_ON), 0);
        for (int t = 0; t < 5; t++)
            launcher_switch_is(ui, titles[t], true, false);
        /* each hidden by its switch, then shown again */
        for (int t = 0; t < 5; t++) {
            kui_id id = parts_anchor_control(titles[t]);
            CHECK(id != 0);
            CHECK_EQ(kui_act(ui, id, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0), 0);
            launcher_redescribe(a);
            CHECK_STR(launcher_hidden_now(), names[t]);
            launcher_switch_is(ui, titles[t], false, false);
            /* an agent may not bring it back */
            CHECK_EQ(kui_act(ui, parts_anchor_control(titles[t]), KUI_ACT_PRESS,
                             KUI_SOURCE_AGENT, 7), -EACCES);
            CHECK_EQ(panel_launcher_test_send("tool", t, 1, KUI_SOURCE_AGENT), 0);
            CHECK_STR(launcher_hidden_now(), names[t]);
            CHECK_EQ(kui_act(ui, parts_anchor_control(titles[t]), KUI_ACT_PRESS,
                             KUI_SOURCE_PERSON, 0), 0);
            launcher_redescribe(a);
            CHECK_STR(launcher_hidden_now(), "");
            launcher_switch_is(ui, titles[t], true, false);
        }
        /* all hidden; then the panel's power menu hidden too: Lock and
         * Power on and greyed, the others still off and free */
        for (int t = 0; t < 5; t++)
            CHECK_EQ(panel_launcher_test_send("tool", t, 0, KUI_SOURCE_PERSON), 0);
        CHECK_STR(launcher_hidden_now(), "home search settings lock power");
        CHECK_EQ(settings_set_string(app.desktop, "panel", "hidden", "power"), 0);
        launcher_redescribe(a);
        launcher_switch_is(ui, "Lock", true, true);
        launcher_switch_is(ui, "Power", true, true);
        launcher_switch_is(ui, "Home folder", false, false);
        CHECK_EQ(kui_act(ui, parts_anchor_control("Power"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0),
                 -EPERM);
        CHECK_EQ(kui_act(ui, parts_anchor_control("Search"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON,
                         0), 0);
        /* the panel's power menu back: the person's choice shows again */
        CHECK_EQ(settings_remove(app.desktop, "panel", "hidden"), 0);
        launcher_redescribe(a);
        launcher_switch_is(ui, "Power", false, false);
        launcher_switch_is(ui, "Lock", false, false);
        for (int t = 0; t < 5; t++)
            CHECK_EQ(panel_launcher_test_send("tool", t, 1, KUI_SOURCE_PERSON), 0);
        CHECK_STR(launcher_hidden_now(), "");
        /* the grid: kept, pulled into range */
        CHECK_EQ(kui_act(ui, parts_anchor_control("Reset to defaults"), KUI_ACT_FOCUS,
                         KUI_SOURCE_PERSON, 0), -EPERM);    /* nothing to reset */
        static const struct { const char *what, *key; int64_t value, want; } grid[] = {
            { "columns", "columns", 7, 7 }, { "columns", "columns", 0, 1 },
            { "columns", "columns", 99, 12 }, { "column", "column_spacing", 96, 96 },
            { "column", "column_spacing", -4, 80 }, { "column", "column_spacing", 1 << 30, 200 },
            { "row", "row_spacing", 120, 120 }, { "row", "row_spacing", 3, 92 },
            { "margin", "margin", -1, 0 }, { "margin", "margin", 61, 60 },
            { "margin", "margin", 12, 12 },
        };
        for (size_t i = 0; i < sizeof grid / sizeof grid[0]; i++) {
            CHECK_EQ(panel_launcher_test_send(grid[i].what, 0, grid[i].value,
                                              KUI_SOURCE_PERSON), 0);
            int64_t got = settings_get_int(app.desktop, "launcher", grid[i].key, -999);
            checks++;
            if (got != grid[i].want) {
                failures++;
                printf("settings selftest: FAILED: launcher %s %lld kept as %lld, wanted "
                       "%lld\n", grid[i].what, (long long)grid[i].value, (long long)got,
                       (long long)grid[i].want);
            }
        }
        /* an agent's number is refused */
        CHECK_EQ(panel_launcher_test_send("margin", 0, 40, KUI_SOURCE_AGENT), 0);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "margin", -1), 12);
        CHECK_EQ(panel_launcher_test_send("nonsense", 0, 0, KUI_SOURCE_PERSON), -EINVAL);
        /* (K1043) the most height: off by default, its spin box greyed */
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "max_height", -1), 0);
        kui_id limit = parts_anchor_control("Limit the height");
        kui_id most = parts_anchor_control("Maximum height");
        CHECK(limit != 0 && most != 0);
        CHECK_EQ(kui_act(ui, most, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0), -EPERM);
        CHECK_EQ(panel_launcher_test_send("max_height", 0, 350, KUI_SOURCE_PERSON), 0);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "max_height", -1), 0);  /* stale */
        /* an agent may not turn it on */
        CHECK_EQ(kui_act(ui, limit, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7), -EACCES);
        CHECK_EQ(panel_launcher_test_send("limit", 0, 1, KUI_SOURCE_AGENT), 0);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "max_height", -1), 0);
        /* the person: on (480 to start), the switch drawn on, the box free */
        CHECK_EQ(kui_act(ui, limit, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0), 0);
        launcher_redescribe(a);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "max_height", -1), 480);
        char line[512];
        CHECK(meaning_line(ui, "Limit the launcher's height", line, sizeof line) &&
              strstr(line, "checked") != NULL);
        CHECK_EQ(kui_act(ui, most, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0), 0);
        CHECK_EQ(kui_act_value(ui, most, 500, KUI_SOURCE_PERSON, 0), 0);
        launcher_redescribe(a);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "max_height", -1), 500);
        CHECK_EQ(kui_act_value(ui, most, 300, KUI_SOURCE_AGENT, 7), -EACCES);
        static const struct { int64_t value, want; } heights[] = {
            { 350, 350 }, { 5, 260 }, { 0, 260 }, { -9, 260 }, { (int64_t)1 << 40, 4000 },
            { 4001, 4000 }, { 1000, 1000 },
        };
        for (size_t i = 0; i < sizeof heights / sizeof heights[0]; i++) {
            CHECK_EQ(panel_launcher_test_send("max_height", 0, heights[i].value,
                                              KUI_SOURCE_PERSON), 0);
            int64_t got = settings_get_int(app.desktop, "launcher", "max_height", -999);
            checks++;
            if (got != heights[i].want) {
                failures++;
                printf("settings selftest: FAILED: launcher max height %lld kept as %lld, "
                       "wanted %lld\n", (long long)heights[i].value, (long long)got,
                       (long long)heights[i].want);
            }
        }
        CHECK_EQ(panel_launcher_test_send("max_height", 0, 700, KUI_SOURCE_AGENT), 0);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "max_height", -1), 1000);
        /* off by the person: no limit, the box greyed again; on again */
        CHECK_EQ(kui_act(ui, limit, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0), 0);
        launcher_redescribe(a);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "max_height", -1), 0);
        CHECK(meaning_line(ui, "Limit the launcher's height", line, sizeof line) &&
              strstr(line, "checked") == NULL);
        CHECK_EQ(kui_act(ui, most, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0), -EPERM);
        CHECK_EQ(panel_launcher_test_send("limit", 0, 1, KUI_SOURCE_PERSON), 0);
        CHECK_EQ(panel_launcher_test_send("limit", 0, 1, KUI_SOURCE_PERSON), 0);  /* stale */
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "max_height", -1), 480);
        CHECK_EQ(panel_launcher_test_send("max_height", 0, 320, KUI_SOURCE_PERSON), 0);
        /* Reset: live now, then the defaults (the keys gone), the
         * buttons left as they were */
        CHECK_EQ(panel_launcher_test_send("tool", 1, 0, KUI_SOURCE_PERSON), 0);
        launcher_redescribe(a);
        kui_id reset = parts_anchor_control("Reset to defaults");
        CHECK_EQ(kui_act(ui, reset, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7), -EACCES);
        CHECK_EQ(kui_act(ui, reset, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0), 0);
        launcher_redescribe(a);
        /* (the user's keys gone: /res/defaults/desktop.conf's values, which
         * are launcher_prefs.h's defaults) */
        static const char *const grid_keys[] = { "columns", "column_spacing", "row_spacing",
                                                 "margin", "max_height" };
        for (size_t i = 0; i < 5; i++) {
            enum settings_source from = SETTINGS_FROM_USER;
            (void)settings_type_of(app.desktop, "launcher", grid_keys[i], &from);
            CHECK(from != SETTINGS_FROM_USER);
        }
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "columns", -1), 5);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "column_spacing", -1), 110);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "row_spacing", -1), 104);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "margin", -1), 25);
        CHECK_EQ(settings_get_int(app.desktop, "launcher", "max_height", -1), 0);
        CHECK_STR(launcher_hidden_now(), "search");
        CHECK_EQ(kui_act(ui, parts_anchor_control("Reset to defaults"), KUI_ACT_FOCUS,
                         KUI_SOURCE_PERSON, 0), -EPERM);
        /* junk written by hand: drawn without harm, the switches as read */
        CHECK_EQ(settings_set_string(app.desktop, "launcher", "hidden_shortcuts",
                                     "lock,,\tpower power HOME zzzzzzzzzzzzzzzzzzzzzzzz"), 0);
        CHECK_EQ(settings_set_int(app.desktop, "launcher", "columns", INT64_MIN), 0);
        CHECK_EQ(settings_set_string(app.desktop, "launcher", "row_spacing", "wide"), 0);
        CHECK_EQ(settings_set_int(app.desktop, "launcher", "max_height", INT64_MAX), 0);
        launcher_redescribe(a);
        CHECK(meaning_line(ui, "Limit the launcher's height", line, sizeof line) &&
              strstr(line, "checked") != NULL);
        launcher_switch_is(ui, "Lock", false, false);
        launcher_switch_is(ui, "Power", false, false);
        launcher_switch_is(ui, "Home folder", true, false);
        settings_headless_end(a);
    }
    settings_close(app.desktop);
    app.desktop = saved;
    (void)delete_tree(folder, &rep, NULL);
}

/* K1042: Settings > Storage, Copying and moving. The owner clicked
 * "Verify copies" and "Notify me when all transfers are done" on the
 * Legion and neither moved: update() read the message's choice byte
 * (always 0 for a switch) instead of its value, so every click wrote
 * "off". Each switch is clicked here as the person, through kui, the
 * way a mouse does: it flips, the drawn switch says so, the file on disk
 * says so (opened afresh), and a second click turns it back. "When a
 * name is taken" (a segmented choice) the same way. In a settings folder
 * of its own. */
static bool control_line(kui_ui *ui, kui_id id, char *line, size_t size)
{
    static char text[262144];
    size_t n = kui_meaning(ui, text, sizeof text);
    CHECK(n < sizeof text);
    char want[32];
    snprintf(want, sizeof want, " id=%016llx", (unsigned long long)id);
    const char *at = strstr(text, want);
    if (at == NULL)
        return false;
    const char *start = at, *end = strchr(at, '\n');
    while (start > text && start[-1] != '\n')
        start--;
    size_t len = end != NULL ? (size_t)(end - start) : strlen(start);
    if (len >= size)
        len = size - 1;
    memcpy(line, start, len);
    line[len] = '\0';
    return true;
}

static bool storage_on_disk(const char *folder, const char *key)
{
    struct settings *fresh = settings_open_in(folder, SYSTEM_PREFS_DOMAIN);
    CHECK(fresh != NULL);
    bool on = fresh != NULL && settings_get_bool(fresh, "files", key, false);
    settings_close(fresh);
    return on;
}

static void test_storage_switches(void)
{
    char folder[64];
    snprintf(folder, sizeof folder, "/tmp/settings-storage-%ld", (long)getpid());
    struct op_report rep = { 0 };
    (void)delete_tree(folder, &rep, NULL);
    CHECK_EQ(dir_create(folder), 0);
    struct settings *saved = app.system;
    app.system = settings_open_in(folder, SYSTEM_PREFS_DOMAIN);
    CHECK(app.system != NULL);
    if (app.system == NULL) {
        app.system = saved;
        return;
    }
    static const struct { const char *row, *key; } sw[] = {
        { "Verify copies", "verify_copies" },
        { "Notify me when all transfers are done", "notify_done" },
    };
    kui_app *a = NULL;
    int r = settings_headless_start("storage", 900, 2400, &a);
    CHECK_EQ(r, 0);
    if (r == 0) {
        kui_ui *ui = kui_app_ui(a);
        CHECK_EQ(settings_headless_settle(a, 900, 2400, 4), 0);
        for (size_t i = 0; i < sizeof sw / sizeof sw[0]; i++) {
            for (int click = 0; click < 2; click++) {
                bool want = click == 0;     /* on, then off again */
                kui_id id = parts_anchor_control(sw[i].row);
                CHECK(id != 0);
                CHECK_EQ(kui_act(ui, id, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0), 0);
                CHECK_EQ(settings_headless_settle(a, 900, 2400, 4), 0);
                struct system_prefs p;
                app_system_prefs(&p);
                bool held = i == 0 ? p.verify_copies : p.notify_done;
                char line[512];
                bool drawn = control_line(ui, id, line, sizeof line) &&
                             (strstr(line, "checked") != NULL);
                bool disk = storage_on_disk(folder, sw[i].key);
                checks++;
                if (held != want || drawn != want || disk != want) {
                    failures++;
                    printf("settings selftest: FAILED: storage switch \"%s\" click %d: "
                           "read %d, drawn %d, on disk %d (wanted %d)\n", sw[i].row,
                           click + 1, held, drawn, disk, want);
                }
                /* the other switch is left as it was (off) */
                CHECK(!storage_on_disk(folder, sw[1 - i].key));
            }
        }
        /* When a name is taken: Rename, then Ask me again */
        kui_id clash = parts_anchor_control("When a name is taken");
        CHECK(clash != 0);
        static const char *const names[] = { "ask", "rename" };
        for (int pick = 1; pick >= 0; pick--) {
            CHECK_EQ(kui_act(ui, kui_child_id(clash, kui_key_n("seg", (uint64_t)pick)),
                             KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0), 0);
            CHECK_EQ(settings_headless_settle(a, 900, 2400, 4), 0);
            struct settings *fresh = settings_open_in(folder, SYSTEM_PREFS_DOMAIN);
            CHECK(fresh != NULL);
            if (fresh != NULL)
                CHECK_STR(settings_get_string(fresh, "files", "name_clash", ""), names[pick]);
            settings_close(fresh);
        }
        settings_headless_end(a);
    }
    settings_remove_all(app.system);
    settings_save(app.system);
    settings_close(app.system);
    app.system = saved;
    (void)delete_tree(folder, &rep, NULL);
}

/* audit 17, L6: a page of more than 256 keyed parts (the firewall's 256
 * rules, a line between each) gets no id twice: kui takes the frame. */
static int long_rows;
static void long_page_scene(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_column(ui, .key = kui_key("column"), .width = KUI_GROW, .height = KUI_GROW) {
        parts_begin(ui, kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("column")),
                    "");
        part_card_open(ui, "rules");
        for (int i = 0; i < long_rows; i++) {
            char label[32];
            snprintf(label, sizeof label, "Rule %d", i);
            if (i > 0)
                part_line(ui);
            part_value(ui, label, NULL, "allow");
        }
        part_close(ui);
        parts_end();
    }
}

static void test_long_page_keys(void)
{
    long_rows = 300;
    struct kui_app_def def = { .size = sizeof def, .title = "long", .width = 600,
                               .height = 800, .view = long_page_scene,
                               .update = randomness_update, .max_elements = 8192 };
    kui_app *a = NULL;
    int r = kui_app_create(&def, &a);
    CHECK_EQ(r, 0);
    if (r < 0)
        return;
    CHECK_EQ(kui_app_frame(a, 600, 800), 0);
    CHECK_EQ(kui_app_frame(a, 600, 800), 0);    /* the next frame: the set was emptied */
    kui_app_destroy(a);
}

/* audit 17, M4: minimized, Settings stops its once-a-second timer (page
 * ticks and the settings files re-read); back in front, it starts again. */
static void test_idle_when_minimized(void)
{
    kui_app *a = NULL;
    int r = settings_headless_start("about", 900, 1600, &a);
    CHECK_EQ(r, 0);
    if (r < 0)
        return;
    CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
    CHECK(settings_headless_ticking());
    settings_headless_visible(a, false);
    CHECK(!settings_headless_ticking());
    CHECK_EQ(settings_headless_settle(a, 900, 1600, 2500), 0);
    CHECK(!settings_headless_ticking());
    settings_headless_visible(a, true);
    CHECK(settings_headless_ticking());
    settings_headless_visible(a, true);     /* twice: still one timer */
    CHECK(settings_headless_ticking());
    CHECK_EQ(settings_headless_settle(a, 900, 1600, 4), 0);
    settings_headless_end(a);
}

/* audit 17, M1 and M3: a change that could not be saved is not shown
 * (nor written by the next save), and a change of one system choice
 * writes only that key - another program's change saved meanwhile stays,
 * and the defaults are not pinned into the person's file. */
static void test_save_failure_and_merge(void)
{
    struct settings *saved = app.system;
    /* M1: no such folder - every save fails */
    app.system = settings_open_in("/selftest-no-such-folder-m1", SYSTEM_PREFS_DOMAIN);
    CHECK(app.system != NULL);
    if (app.system != NULL) {
        struct system_prefs p, back;
        app_system_prefs(&p);
        CHECK(p.agent_requests == SYSTEM_AGENTS_ASK);
        p.agent_requests = SYSTEM_AGENTS_NEVER;
        CHECK(!app_save_system(&p));
        app_system_prefs(&back);
        CHECK(back.agent_requests == SYSTEM_AGENTS_ASK);   /* not shown as set */
        CHECK(!settings_dirty(app.system));                 /* nor kept to write later */
        settings_close(app.system);
    }
    /* the desktop domain likewise */
    struct settings *saved_desktop = app.desktop;
    app.desktop = settings_open_in("/selftest-no-such-folder-m1", "desktop");
    CHECK(app.desktop != NULL);
    if (app.desktop != NULL) {
        bool before = settings_get_bool(app.desktop, "notifications", "do_not_disturb", false);
        CHECK_EQ(settings_set_bool(app.desktop, "notifications", "do_not_disturb", !before), 0);
        CHECK(!app_save_desktop());
        CHECK(settings_get_bool(app.desktop, "notifications", "do_not_disturb", false) == before);
        CHECK(!settings_dirty(app.desktop));
        settings_close(app.desktop);
    }
    app.desktop = saved_desktop;

    /* M3: two writers on one folder */
    char folder[64];
    snprintf(folder, sizeof folder, "/tmp/settings-merge-%ld", (long)getpid());
    struct op_report rep = { 0 };
    (void)delete_tree(folder, &rep, NULL);
    CHECK_EQ(dir_create(folder), 0);
    app.system = settings_open_in(folder, SYSTEM_PREFS_DOMAIN);
    struct settings *other = settings_open_in(folder, SYSTEM_PREFS_DOMAIN);
    CHECK(app.system != NULL && other != NULL);
    if (app.system != NULL && other != NULL) {
        struct system_prefs p;
        app_system_prefs(&p);                       /* read before the other saves */
        CHECK_EQ(settings_set_string(other, "agents", "requests", "never"), 0);
        CHECK_EQ(settings_save(other), 0);
        p.verify_copies = true;                     /* Settings' one change */
        CHECK(app_save_system(&p));
        struct settings *fresh = settings_open_in(folder, SYSTEM_PREFS_DOMAIN);
        CHECK(fresh != NULL);
        if (fresh != NULL) {
            CHECK_STR(settings_get_string(fresh, "agents", "requests", ""), "never");
            CHECK(settings_get_bool(fresh, "files", "verify_copies", false));
            enum settings_source from = SETTINGS_FROM_USER;
            (void)settings_type_of(fresh, "appearance", "theme", &from);
            CHECK(from == SETTINGS_FROM_DEFAULTS);  /* not pinned */
            (void)settings_type_of(fresh, "clipboard", "history_size", &from);
            CHECK(from == SETTINGS_FROM_DEFAULTS);
            settings_close(fresh);
        }
    }
    settings_close(other);
    settings_close(app.system);
    app.system = saved;
    (void)delete_tree(folder, &rep, NULL);
}

/* ------------------------------------------- the firewall and router -- */

/*
 * K418: the firewall page's other rules, the scan guard's blocks and
 * "Why?"; K920: the Network page's router card. The words come from
 * model.c (checked here), the pictures from plain values drawn by the
 * pages' own section functions, hashed in the dark, light and
 * high-contrast themes (a change of look changes a hash: the picture is
 * looked at, then the number made again).
 */
#define GOLDEN_FIREWALL_DARK      0x5b8b017be78885e3ull
#define GOLDEN_FIREWALL_LIGHT     0x81c8f75ac74cb3e8ull
#define GOLDEN_FIREWALL_CONTRAST  0x489c87cd56fe2ea2ull
#define GOLDEN_ROUTER_DARK        0xff38e8b676873566ull
#define GOLDEN_ROUTER_LIGHT       0x3b5c5e74e43b4bedull
#define GOLDEN_ROUTER_CONTRAST    0xd0f8c6c45965ad5dull

enum { THEME_DARK, THEME_LIGHT, THEME_CONTRAST };
static const struct fw_model_view *picture_fw;
static const struct gateway_view *picture_router;

static void section_scene(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_column(ui, .key = kui_key("column"), .width = KUI_GROW, .height = KUI_GROW, .gap = 10,
               .background = KUI_TOKEN(KUI_C_WINDOW),
               .pad = { .left = 20, .right = 20, .top = 10, .bottom = 10 }) {
        parts_begin(ui, kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("column")),
                    "");
        if (picture_fw != NULL)
            firewall_model_section(ui, picture_fw);
        if (picture_router != NULL)
            gateway_view_section(ui, picture_router);
        parts_end();
    }
}

static int draw_section_picture(const char *name, int theme, int32_t w, int32_t h,
                                uint64_t expected)
{
    struct kui_app_def def = { .size = sizeof def, .title = "section", .width = w,
                               .height = h, .view = section_scene,
                               .update = randomness_update };
    kui_app *a = NULL;
    int r = kui_app_create(&def, &a);
    if (r < 0)
        return r;
    if (theme != THEME_DARK) {
        /* what the runner does when the desktop says light or high contrast */
        struct kui_choices k = *kui_get_choices(kui_app_ui(a));
        k.high_contrast = theme == THEME_CONTRAST;
        if (theme == THEME_LIGHT)
            k.dark = false;
        int f = kui_app_follow(a, &k, theme == THEME_LIGHT ? kui_system_theme(false) : NULL);
        r = f < 0 ? f : 0;
    }
    struct gfx_surface s;
    if (r == 0)
        r = gfx_surface_alloc(&s, w, h);
    if (r == 0) {
        r = kui_app_frame(a, w, h);
        if (r == 0) {
            kui_paint(kui_app_ui(a), &s, true);
            r = golden_check("settings", name, &s, expected);
        }
        gfx_surface_free(&s);
    }
    kui_app_destroy(a);
    return r;
}

static void test_firewall_view(void)
{
    /* K1044: the note's examples are rules the firewall command takes
     * (the same parser); "block in with" is not one ("with" is both). */
    for (size_t i = 0; i < 2; i++) {
        struct net_fw_rule2 ex;
        checks++;
        if (!net_fw_rule2_parse(firewall_rule_examples[i], &ex)) {
            failures++;
            printf("settings selftest: FAILED: firewall example '%s' is refused\n",
                   firewall_rule_examples[i]);
        }
    }
    {
        struct net_fw_rule2 ex;
        CHECK(!net_fw_rule2_parse("block in with 10.0.0.5", &ex));  /* the old one */
        CHECK(net_fw_rule2_parse(firewall_rule_examples[0], &ex) &&
              ex.action == NET_FW_BLOCK && ex.direction == NET_FW_BOTH && ex.prefix == 32);
    }
    /* Which rules are the "Allowed ports" (the kernel's is_v1). */
    struct net_fw_rule2 port = { .action = NET_FW_ALLOW, .direction = NET_FW_IN,
                                 .protocol = NET_FW_PROTO_TCP, .port_first = 22,
                                 .port_last = 22, .profiles = NET_FW_PROFILE_ALL };
    CHECK(fw_rule_is_port(&port));
    struct net_fw_rule2 r = port;
    r.duration_s = 60;
    CHECK(!fw_rule_is_port(&r));                        /* timed */
    r = port;
    r.subject_kind = NET_FW_SUBJECT_APP;
    CHECK(!fw_rule_is_port(&r));                        /* an app's */
    r = port;
    r.action = NET_FW_BLOCK;
    CHECK(!fw_rule_is_port(&r));
    r = port;
    r.direction = NET_FW_OUT;
    CHECK(!fw_rule_is_port(&r));
    r = port;
    r.protocol = NET_FW_PROTO_ANY;
    CHECK(!fw_rule_is_port(&r));

    /* A rule in words. */
    char label[GFX_TEXT_SAFE_SIZE(NET_FW_RULE2_TEXT_MAX)], detail[200];
    struct net_fw_rule2 block = { .id = 7, .action = NET_FW_BLOCK, .direction = NET_FW_BOTH,
                                  .protocol = NET_FW_PROTO_ANY, .prefix = 32,
                                  .peer = 0x0A000005u, .profiles = NET_FW_PROFILE_ALL,
                                  .hits = 3, .last_used_ms = 100000 };
    fw_rule_words(&block, 220000, false, label, sizeof label, detail, sizeof detail);
    CHECK_STR(label, "Block both with 10.0.0.5 profile all");
    CHECK_STR(detail, "Blocks - every network - used 3 times, last 2 minutes ago");
    struct net_fw_rule2 app = { .id = 8, .action = NET_FW_ALLOW, .direction = NET_FW_OUT,
                                .protocol = NET_FW_PROTO_TCP, .port_first = 443,
                                .port_last = 443, .profiles = NET_FW_PROFILE_HOME,
                                .subject_kind = NET_FW_SUBJECT_APP, .subject = "mail",
                                .flags = NET_FW_RULE_TIMED, .duration_s = 3600,
                                .expires_ms = 3600000 + 5000 };
    fw_rule_words(&app, 5000, true, label, sizeof label, detail, sizeof detail);
    CHECK_STR(label, "Allow out tcp 443 app mail profile home for 1h");
    CHECK_STR(detail, "Allows - Home networks only - its use is root's to see - ends in 1 hour");
    fw_rule_words(&app, 5000, false, label, sizeof label, detail, sizeof detail);
    CHECK_STR(detail, "Allows - Home networks only - not used yet - ends in 1 hour");
    /* An app's name with a control character in it: replaced, never drawn. */
    struct net_fw_rule2 hostile = app;
    memcpy(hostile.subject, "m\x1b[2Jx\xe2\x80\xae", 9);
    fw_rule_words(&hostile, 5000, false, label, sizeof label, detail, sizeof detail);
    CHECK(strchr(label, '\x1b') == NULL && strstr(label, "\xe2\x80\xae") == NULL);
    /* A subject with no '\0' in its field stays inside it. */
    memset(hostile.subject, 'a', sizeof hostile.subject);
    fw_rule_words(&hostile, 5000, false, label, sizeof label, detail, sizeof detail);
    CHECK(strlen(label) < sizeof label);
    struct net_fw_rule2 kernel = block;
    kernel.flags = NET_FW_RULE_TEMPORARY;
    kernel.hits = 0;
    fw_rule_words(&kernel, 5000, false, label, sizeof label, detail, sizeof detail);
    CHECK_STR(detail, "Blocks - every network - not used yet - the kernel's own, until the "
                      "next start");

    /* A guard block in words. */
    struct net_guard_entry scan = { .address = 0xC0A8010Au, .reason = NET_GUARD_SCAN,
                                    .strikes = 2, .ports = 20, .left_ms = 240000,
                                    .dropped = 31 };
    char gl[96], gd[160];
    fw_guard_words(&scan, gl, sizeof gl, gd, sizeof gd);
    CHECK_STR(gl, "192.168.1.10 probed 20 closed ports");
    CHECK_STR(gd, "Blocked 4 minutes more - block 2 (each repeat doubles) - 31 packets dropped");
    struct net_guard_entry flood = { .address = 0x0A000009u, .reason = NET_GUARD_FLOOD,
                                     .strikes = 1, .left_ms = 60000, .dropped = 1 };
    fw_guard_words(&flood, gl, sizeof gl, gd, sizeof gd);
    CHECK_STR(gl, "10.0.0.9 sent a flood of new connections");
    CHECK_STR(gd, "Blocked 1 minute more - block 1 (each repeat doubles) - 1 packet dropped");

    /* "Why?": the question, and what is refused before the kernel. */
    struct net_fw_explain q;
    const char *why;
    CHECK_EQ(fw_explain_question(0, 0, "22", "192.168.1.20", "", &q, &why), 0);
    CHECK(q.direction == NET_FW_IN && q.protocol == NET_FW_PROTO_TCP && q.port == 22 &&
          q.peer == 0xC0A80114u && q.app[0] == '\0');
    CHECK_EQ(fw_explain_question(1, 1, "53", "9.9.9.9", "mail", &q, &why), 0);
    CHECK(q.direction == NET_FW_OUT && q.protocol == NET_FW_PROTO_UDP && q.port == 53 &&
          strcmp(q.app, "mail") == 0);
    CHECK_EQ(fw_explain_question(0, 2, "", "10.0.0.1", "", &q, &why), 0);   /* a ping */
    CHECK(q.protocol == NET_FW_PROTO_ICMP && q.port == 0);
    CHECK_EQ(fw_explain_question(0, 0, "0", "10.0.0.1", "", &q, &why), -EINVAL);
    CHECK(why != NULL);
    CHECK_EQ(fw_explain_question(0, 0, "65536", "10.0.0.1", "", &q, &why), -EINVAL);
    CHECK_EQ(fw_explain_question(0, 0, "123456", "10.0.0.1", "", &q, &why), -EINVAL);
    CHECK_EQ(fw_explain_question(0, 0, "2 2", "10.0.0.1", "", &q, &why), -EINVAL);
    CHECK_EQ(fw_explain_question(0, 0, "", "10.0.0.1", "", &q, &why), -EINVAL);
    CHECK_EQ(fw_explain_question(0, 0, "22", "10.0.0", "", &q, &why), -EINVAL);
    CHECK_EQ(fw_explain_question(0, 0, "22", "0.0.0.0", "", &q, &why), -EINVAL);
    CHECK_EQ(fw_explain_question(0, 0, "22", "10.0.0.1", "a b", &q, &why), -EINVAL);
    CHECK_EQ(fw_explain_question(0, 0, "22", "10.0.0.1", "abcdefghijklmnopqrstuvwxyzabcdefg",
                                 &q, &why), -EINVAL);      /* 33 characters */
    /* audit 17, L4: a security log line shows no character that turns
     * text around or breaks the line */
    char log_title[192], log_line[320];
    static const char evil_subject[32] = "evil\xE2\x80\xAEtxt.exe\nroot";
    security_log_words("Login failed", evil_subject, sizeof evil_subject, "2027-01-01 10:00",
                       "tried \x1b[2J\xE2\x80\x8Bhidden", 92, log_title, sizeof log_title,
                       log_line, sizeof log_line);
    CHECK(strstr(log_title, "\xE2\x80\xAE") == NULL && strchr(log_title, '\n') == NULL);
    CHECK(strncmp(log_title, "Login failed - evil", 19) == 0);
    CHECK(strstr(log_line, "\xE2\x80\x8B") == NULL && strchr(log_line, 0x1b) == NULL);
    CHECK(strncmp(log_line, "2027-01-01 10:00  tried ", 24) == 0);
    security_log_words("Boot", "", 32, "", "plain", 92, log_title, sizeof log_title, log_line,
                       sizeof log_line);
    CHECK_STR(log_title, "Boot");
    CHECK_STR(log_line, "plain");
    /* audit 17, L5: 32 is the kernel's most (NET_FW_APP_NAME_MAX, the NUL
     * besides); a name its rule refuses gets the page's words */
    CHECK_EQ(fw_explain_question(0, 0, "22", "10.0.0.1", "abcdefghijklmnopqrstuvwxyzabcdef",
                                 &q, &why), 0);
    CHECK(strlen(q.app) == 32 && net_fw_app_name_ok(q.app));
    CHECK_EQ(fw_explain_question(0, 0, "22", "10.0.0.1", "Mail", &q, &why), -EINVAL);
    CHECK(why != NULL && strstr(why, "small letters") != NULL);
    CHECK_EQ(fw_explain_question(0, 0, "22", "10.0.0.1", "-mail", &q, &why), -EINVAL);
    CHECK_EQ(fw_explain_question(2, 0, "22", "10.0.0.1", "", &q, &why), -EINVAL);
    CHECK_EQ(fw_explain_question(0, 3, "22", "10.0.0.1", "", &q, &why), -EINVAL);

    /* The router's pin: only one in force on that adapter, for that
     * router's address. */
    struct net_arp_pin pins[4];
    memset(pins, 0, sizeof pins);
    pins[0] = (struct net_arp_pin){ .flags = NET_ARP_PIN_ACTIVE, .gateway = 0x0A000202u,
                                    .address = 0x0A000203u, .adapter = 0 };  /* not the router */
    pins[1] = (struct net_arp_pin){ .flags = 0, .gateway = 0x0A000202u,
                                    .address = 0x0A000202u, .adapter = 0 };  /* not in force */
    pins[2] = (struct net_arp_pin){ .flags = NET_ARP_PIN_ACTIVE, .gateway = 0x0A000202u,
                                    .address = 0x0A000202u, .adapter = 1 };  /* other adapter */
    pins[3] = (struct net_arp_pin){ .flags = NET_ARP_PIN_ACTIVE, .gateway = 0x0A000202u,
                                    .address = 0x0A000202u, .adapter = 0 };
    CHECK(gateway_pin_find(pins, 4, 0, 0x0A000202u) == &pins[3]);
    CHECK(gateway_pin_find(pins, 3, 0, 0x0A000202u) == NULL);
    CHECK(gateway_pin_find(pins, 4, 1, 0x0A000202u) == &pins[2]);
    CHECK(gateway_pin_find(pins, 4, 0, 0) == NULL);
    CHECK(gateway_pin_find(pins, -1, 0, 0x0A000202u) == NULL);
    CHECK(gateway_pin_find(pins, 4, 2, 0x0A000202u) == NULL);

    /* The pictures: the firewall's section as root sees it - a block
     * rule, an app's timed rule, a guard block, an answer to "Why?". */
    struct net_fw_rule2 shown[2] = { block, app };
    struct net_guard_entry blocked[1] = { scan };
    struct fw_model_view fv = {
        .root = true, .strict = false, .rules = shown, .rule_count = 2, .now_ms = 220000,
        .guard = blocked, .guard_count = 1, .ex_direction = 0, .ex_kind = 0, .ex_port = "22",
        .ex_address = "192.168.1.20", .ex_app = "", .ex_state = FW_EXPLAIN_BLOCKED,
        .ex_text = "Blocked: in tcp 22 from 192.168.1.20 on eth0 - no rule lets it in on a "
                   "public network (default deny); to allow: firewall allow in tcp 22 profile "
                   "public",
    };
    picture_fw = &fv;
    picture_router = NULL;
    CHECK_EQ(draw_section_picture("firewall-rules", THEME_DARK, 760, 720,
                                  GOLDEN_FIREWALL_DARK), 0);
    CHECK_EQ(draw_section_picture("firewall-rules-light", THEME_LIGHT, 760, 720,
                                  GOLDEN_FIREWALL_LIGHT), 0);
    CHECK_EQ(draw_section_picture("firewall-rules-contrast", THEME_CONTRAST, 760, 720,
                                  GOLDEN_FIREWALL_CONTRAST), 0);
    /* The router card as root sees it: eth0 trusted, with refused claims
     * (the warning); wlan0 not yet. */
    struct gateway_view gv = { .root = true, .can_read = true, .count = 2 };
    gv.a[0] = (struct gateway_trust){ .ifname = "eth0", .gateway = 0xC0A80101u,
                                      .mac_known = true, .pinned = true, .refused = 3,
                                      .refused_ago_ms = 125000, .claimant_known = true,
                                      .mac = { 0x52, 0x54, 0x00, 0x12, 0x35, 0x02 },
                                      .pinned_mac = { 0x52, 0x54, 0x00, 0x12, 0x35, 0x02 },
                                      .claimant = { 0x02, 0xde, 0xad, 0xbe, 0xef, 0x01 } };
    gv.a[1] = (struct gateway_trust){ .ifname = "wlan0", .gateway = 0xC0A80001u,
                                      .mac_known = true,
                                      .mac = { 0xa4, 0x2b, 0xb0, 0x11, 0x22, 0x33 } };
    picture_fw = NULL;
    picture_router = &gv;
    CHECK_EQ(draw_section_picture("network-router", THEME_DARK, 760, 300,
                                  GOLDEN_ROUTER_DARK), 0);
    CHECK_EQ(draw_section_picture("network-router-light", THEME_LIGHT, 760, 300,
                                  GOLDEN_ROUTER_LIGHT), 0);
    CHECK_EQ(draw_section_picture("network-router-contrast", THEME_CONTRAST, 760, 300,
                                  GOLDEN_ROUTER_CONTRAST), 0);
    picture_router = NULL;
}

/* The window drawn headless (main.c's scenes), its pixels hashed: the
 * pictures Settings keeps when it moves to kui (TK7). A changed hash is
 * printed with the new number; the picture is looked at (--golden-out)
 * before the number here changes. */
static void test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[SETTINGS_SCENE_COUNT] = {
        [SETTINGS_SCENE_APPEARANCE]    = { "appearance", 0xe0de35634ced3563ull },
        [SETTINGS_SCENE_ACCESSIBILITY] = { "accessibility", 0x7c93a8f633b2e56dull },
        [SETTINGS_SCENE_REGION]        = { "region", 0x315c7a8a71b5abceull },
        [SETTINGS_SCENE_NOTIFICATIONS] = { "notifications", 0xf93a0ef3d9388cb2ull },
        [SETTINGS_SCENE_SHORT]         = { "short", 0x54ac8dfad09be412ull },
        [SETTINGS_SCENE_SEARCH]        = { "search", 0x2c713330bd3fa579ull },
        [SETTINGS_SCENE_PANEL]         = { "panel", 0xa0f60052b136557full },
        [SETTINGS_SCENE_ACCESSIBILITY_CONTRAST] = { "accessibility-contrast", 0x13b03784ad069b20ull },
        [SETTINGS_SCENE_PANEL_CONTRAST] = { "panel-contrast", 0xe48fe33b1f45e039ull },
        [SETTINGS_SCENE_PANEL_LIGHT]    = { "panel-light", 0xac199243dd0a4aadull },
        [SETTINGS_SCENE_DEFAULTS]       = { "defaults", 0x6c44dd20ac410daeull },
        [SETTINGS_SCENE_DESKTOP_ICONS]          = { "desktop-icons", 0x4c2e19e8c7d0973cull },
        [SETTINGS_SCENE_DESKTOP_ICONS_LIGHT]    = { "desktop-icons-light", 0xba3491f2a3a39807ull },
        [SETTINGS_SCENE_DESKTOP_ICONS_CONTRAST] = { "desktop-icons-contrast", 0xb4ac21cacd5da728ull },
        [SETTINGS_SCENE_LAUNCHER]          = { "launcher", 0xa1ed46eac2603bc7ull },
        [SETTINGS_SCENE_LAUNCHER_LIGHT]    = { "launcher-light", 0xad4cba9ef2c97bd7ull },
        [SETTINGS_SCENE_LAUNCHER_CONTRAST] = { "launcher-contrast", 0xd233aac007bf6351ull },
    };
    for (int i = 0; i < SETTINGS_SCENE_COUNT; i++) {
        struct gfx_surface pic;
        int r = settings_scene(i, &pic);
        CHECK(r == 0);
        if (r < 0)
            continue;
        CHECK(golden_check("settings", scenes[i].name, &pic, scenes[i].expected) == 0);
        gfx_surface_free(&pic);
    }
}

/* K539 final review: Settings run as administrator (a root task) starts
 * only the root dialog's allow-list - the licence viewer (Notepad) and
 * Keep your files are refused with the reason, before anything is
 * started; Disks (on the list) is not refused by this rule. */
static void test_root_task(void)
{
    app_test_root_task(true);
    CHECK(!app_launch_with("/bin/notepad", "/res/licences/x.txt"));
    CHECK(strstr(app_toast_text(), ROOT_TASK_NOT_HERE) != NULL &&
          strstr(app_toast_text(), "notepad") != NULL);
    CHECK(!app_launch("/bin/keepfiles"));
    CHECK(strstr(app_toast_text(), "Opening keepfiles is " ROOT_TASK_NOT_HERE) != NULL);
    CHECK(!app_launch_with("/bin/disks", "--selftest"));         /* a test switch */
    CHECK(strstr(app_toast_text(), ROOT_TASK_NOT_HERE) != NULL);
    CHECK(!app_launch("/InstalledApps/x/x"));
    CHECK(strstr(app_toast_text(), ROOT_TASK_NOT_HERE) != NULL);
    CHECK(app_root_task());
    app_test_root_task(false);
    CHECK(!app_root_task() && app_toast_text()[0] == '\0');
}

int selftest_run(void)
{
    test_root_task();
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
    test_system_prefs();
    test_keyboard_clock_prefs();
    test_wifi();
    test_wifi_hostile_names();
    test_shell_text();
    test_real_shell_prompt();
    test_apps();
    test_install();
    test_licences();
    test_anchors();
    test_sound_names();
    test_sidebar();
    test_launcher_section();
    test_storage_switches();
    test_save_failure_and_merge();
    test_idle_when_minimized();
    test_long_page_keys();
    test_defaults();
    test_trash();
    test_clipboard();
    test_notifications();
    test_popups();
    test_about_name();
    test_randomness();
    test_desktop_icons();
    test_firewall_view();
    test_pictures();
    printf("settings selftest: %d of %d checks passed\n", checks - failures, checks);
    return failures;
}
