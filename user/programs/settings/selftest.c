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
    CHECK_EQ(system_prefs_write(st, &p), 0);
    system_prefs_read(st, &back);
    CHECK(memcmp(&p, &back, sizeof p) == 0);
    CHECK(strcmp(settings_get_string(st, "appearance", "accent", ""), "graphite") == 0);
    CHECK(strcmp(settings_get_string(st, "regional", "week_start", ""), "sunday") == 0);
    CHECK(strcmp(settings_get_string(st, "files", "name_clash", ""), "rename") == 0);
    CHECK(settings_get_bool(st, "files", "verify_copies", false));

    /* each bad field refused, and nothing of it written */
    struct system_prefs bad[9];
    for (int i = 0; i < 9; i++)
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
    for (int i = 0; i < 9; i++) {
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
    settings_close(st);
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
        { "notifications", "Do Not Disturb", 0 },
        { "personalisation/panel", "Clock", -EACCES },
        { "personalisation/panel", "Usual arrangement", -EACCES },
        { "personalisation/panel", "Position", -EACCES },
        { "personalisation/panel", "Hide automatically", -EACCES },
        { "personalisation/panel", "Gap to its menus", -EACCES },
        { "personalisation/panel", "Kovalen Look", -EACCES },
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
        CHECK(person != -EACCES && person != -ENOENT);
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
    int n = licence_index_parse(t, strlen(t), e, LICENCE_MAX);
    CHECK_EQ(n, 2);
    CHECK_STR(e[0].name, "musl");
    CHECK_STR(e[0].version, "1.2.5");
    CHECK_STR(e[0].licence, "MIT");
    CHECK_STR(e[0].text, "/res/licenses/musl.txt");
    CHECK_STR(e[1].name, "SQLite");
    CHECK_STR(e[1].version, "");
    CHECK_STR(e[1].licence, "Public domain");
    CHECK_STR(e[1].text, "/res/licenses/sqlite.txt");
    CHECK_EQ(licence_index_parse(t, strlen(t), e, 1), 1);          /* only room for one */
    CHECK_EQ(licence_index_parse("", 0, e, LICENCE_MAX), 0);
    CHECK_EQ(licence_index_parse("# only a comment\n", 17, e, LICENCE_MAX), 0);
    /* A value longer than its field is cut, not spilled. */
    const char *longer = "name: a name longer than the forty bytes the field has room for\n"
                         "text: /x\n";
    CHECK_EQ(licence_index_parse(longer, strlen(longer), e, LICENCE_MAX), 1);
    CHECK_EQ(strlen(e[0].name), sizeof e[0].name - 1);

    /* The stick's own index (tools/make_licenses.sh): every entry read. */
    int h = file_open(LICENCE_INDEX_PATH, FILE_READ);
    if (h < 0) {
        printf("settings selftest: no %s (%s), its check skipped\n", LICENCE_INDEX_PATH,
               error_name(h));
        return;
    }
    static char index[16384];
    long got = 0, part;
    while (got < (long)sizeof index &&
           (part = file_read(h, index + got, sizeof index - (size_t)got)) > 0)
        got += part;
    handle_close(h);
    CHECK(got > 0 && got < (long)sizeof index);
    if (got <= 0)
        return;
    n = licence_index_parse(index, (size_t)got, e, LICENCE_MAX);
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
    CHECK(uninstall_command("hello-window", false, true, command, sizeof command));
    CHECK_STR(command, "uninstall hello-window --yes");
    CHECK(uninstall_command("hello-window", true, false, command, sizeof command));
    CHECK_STR(command, "sudo uninstall hello-window --yes --delete-data");
    /* Nothing but an app's name ever reaches the shell. */
    CHECK(!uninstall_command("hello; format sata1", false, true, command, sizeof command));
    CHECK_STR(command, "");
    CHECK(!uninstall_command("", false, true, command, sizeof command));
    CHECK(!uninstall_command("../etc", false, true, command, sizeof command));
    CHECK(!uninstall_command("Hello", false, true, command, sizeof command));
    CHECK(!uninstall_command("hello-window", true, false, command, 20));    /* doesn't fit */
    CHECK(!uninstall_command(NULL, false, true, command, sizeof command));

#define VERDICT(t, name, d) uninstall_verdict((t), strlen(t), (name), (d))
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
                          "abcdefghijklmnopqrstuvwxyz012345", sha, false, command,
                          sizeof command));
    CHECK_EQ(strlen("/tmp/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.path"), 63);
    CHECK(install_command("/tmp/settings-install-12-345-0.path", "hello-window", sha, true,
                          command, sizeof command));
    CHECK_STR(command, "install --path-file /tmp/settings-install-12-345-0.path --expect "
                       "hello-window --sha256 00112233445566778899aabbccddeeff0011223344556677"
                       "8899aabbccddeeff --progress --yes");
    CHECK(install_command("/tmp/x.path", "hello-window", sha, false, command, sizeof command));
    CHECK(strncmp(command, "sudo install --path-file /tmp/x.path --expect hello-window "
                           "--sha256 ", 68) == 0);
    /* Nothing the shell could read differently gets in: no quote, space,
     * semicolon, control character - and only an app's name and a
     * SHA-256 (K487). */
    CHECK(!install_command("/tmp/a\"b.path", "x", sha, true, command, sizeof command));
    CHECK_STR(command, "");
    CHECK(!install_command("/tmp/a b.path", "x", sha, true, command, sizeof command));
    CHECK(!install_command("/tmp/a;reboot", "x", sha, true, command, sizeof command));
    CHECK(!install_command("/tmp/a\nb", "x", sha, true, command, sizeof command));
    CHECK(!install_command("tmp/relative", "x", sha, true, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "x;reboot", sha, true, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "Hello", sha, true, command, sizeof command));
    CHECK(!install_command(NULL, "x", sha, true, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "hello-window", sha, false, command, 60));
    CHECK(!install_command("/tmp/x.path", "x", NULL, true, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "x", "00ff", true, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "x",
                           "00112233445566778899AABBCCDDEEFF00112233445566778899aabbccddeeff",
                           true, command, sizeof command));
    CHECK(!install_command("/tmp/x.path", "x",
                           "0011223344556677 8899aabbccddeeff00112233445566778899aabbccddeef",
                           true, command, sizeof command));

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

/* The window drawn headless (main.c's scenes), its pixels hashed: the
 * pictures Settings keeps when it moves to kui (TK7). A changed hash is
 * printed with the new number; the picture is looked at (--golden-out)
 * before the number here changes. */
static void test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[SETTINGS_SCENE_COUNT] = {
        [SETTINGS_SCENE_APPEARANCE]    = { "appearance", 0xd1c5fa016a32da6eull },
        [SETTINGS_SCENE_ACCESSIBILITY] = { "accessibility", 0xee7024fc99a6a641ull },
        [SETTINGS_SCENE_REGION]        = { "region", 0x409aea4d74c5e29bull },
        [SETTINGS_SCENE_NOTIFICATIONS] = { "notifications", 0xc1facc5f3883c3d4ull },
        [SETTINGS_SCENE_SHORT]         = { "short", 0x4db651b7f73fa49aull },
        [SETTINGS_SCENE_SEARCH]        = { "search", 0x2c713330bd3fa579ull },
        [SETTINGS_SCENE_PANEL]         = { "panel", 0x6e4defd27dbb70ecull },
        [SETTINGS_SCENE_ACCESSIBILITY_CONTRAST] = { "accessibility-contrast", 0x85b61674215f31a8ull },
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
    test_info();
    test_apps();
    test_install();
    test_licences();
    test_anchors();
    test_sound_names();
    test_randomness();
    test_pictures();
    printf("settings selftest: %d of %d checks passed\n", checks - failures, checks);
    return failures;
}
