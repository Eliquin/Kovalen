/*
 * islands_test.c - host checks of the notification islands' places and
 * moves (user/lib/islands.c, K1310) and of the pop-up settings both the
 * desktop and Settings read (user/include/desktop_prefs.h): every
 * position setting with the panel at each edge, the distance at 0, 10,
 * 48 and out of range, the stack of up to three with the gap, widths cut
 * to the work area, the slide in from each edge, the eased move and its
 * end, and hostile setting values. Then a few hundred thousand random
 * work areas and sizes: never outside the work area along the stack's
 * cross axis, never two overlapping, always in order away from the edge.
 * K1310 step 2: the live islands' message check (user/wm/island.c, the
 * same code in the window library and the desktop) - every field at its
 * limits and past them, hostile texts (unended, bytes after the end,
 * controls, overlong and cut UTF-8, surrogates, C1), and a million
 * random and mutated messages that must never crash it, with every
 * accepted one meeting each rule; and the progress line's words. And
 * notify --live's line reader (user/include/line_feed.h): the last line
 * without a newline, empty lines, a line too long refused whole, fed
 * in every piece size.
 * K1310 step 3: the media session's checks (wm_media_check,
 * wm_media_art_check: every rule at its limit and past it, a million
 * random and mutated messages, every accepted one meeting each rule),
 * wm_media_fit over hostile tag texts (always accepted, never cut in a
 * letter), and the media island's pure helpers (the clock, the times,
 * when it is wanted, where a press on the line seeks).
 * Built with -Wall -Wextra -Werror and ASan/UBSan (make islands-host-test).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "islands.h"
#include "line_feed.h"
#include "wm/protocol.h"

static int failures, checks;

#define CHECK(c)                                                              \
    do {                                                                      \
        checks++;                                                             \
        if (!(c)) {                                                           \
            failures++;                                                       \
            if (failures < 40)                                                \
                printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);         \
        }                                                                     \
    } while (0)

static uint64_t seed = 0x9E3779B97F4A7C15ull;
static uint64_t next(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}
static int32_t rnd(int32_t lo, int32_t hi)
{
    return lo + (int32_t)(next() % (uint64_t)(hi - lo + 1));
}

static bool same_spot(struct island_spot s, enum island_edge e, enum island_align a)
{
    return s.edge == e && s.align == a;
}

static void check_prefs(void)
{
    /* positions: every name round-trips; unknown, NULL, near misses follow */
    for (int i = 0; i < PREFS_POPUP_POSITIONS; i++)
        CHECK(prefs_popup_position(prefs_popup_position_names[i]) == (enum prefs_popup_position)i);
    CHECK(prefs_popup_position(NULL) == PREFS_POPUP_FOLLOW);
    CHECK(prefs_popup_position("") == PREFS_POPUP_FOLLOW);
    CHECK(prefs_popup_position("top") == PREFS_POPUP_FOLLOW);
    CHECK(prefs_popup_position("top-centre") == PREFS_POPUP_FOLLOW);
    CHECK(prefs_popup_position("top-center ") == PREFS_POPUP_FOLLOW);
    CHECK(prefs_popup_position("TOP-LEFT") == PREFS_POPUP_FOLLOW);
    CHECK(prefs_popup_position("bottom-right") == PREFS_POPUP_BOTTOM_RIGHT);
    /* distance: 0..48, else the default */
    CHECK(prefs_popup_distance(0) == 0);
    CHECK(prefs_popup_distance(10) == 10);
    CHECK(prefs_popup_distance(48) == 48);
    CHECK(prefs_popup_distance(49) == PREFS_POPUP_DISTANCE_DEFAULT);
    CHECK(prefs_popup_distance(-1) == PREFS_POPUP_DISTANCE_DEFAULT);
    CHECK(prefs_popup_distance(INT64_MIN) == PREFS_POPUP_DISTANCE_DEFAULT);
    CHECK(prefs_popup_distance(INT64_MAX) == PREFS_POPUP_DISTANCE_DEFAULT);
    CHECK(PREFS_POPUP_DISTANCE_DEFAULT == 10);
    /* duration: the seconds' rule, or 0 = until closed */
    CHECK(prefs_popup_ms(6, false) == 6000);
    CHECK(prefs_popup_ms(30, false) == 30000);
    CHECK(prefs_popup_ms(31, false) == PREFS_TOAST_SECONDS_DEFAULT * 1000u);
    CHECK(prefs_popup_ms(3, false) == PREFS_TOAST_SECONDS_DEFAULT * 1000u);
    CHECK(prefs_popup_ms(6, true) == 0);
    CHECK(prefs_popup_ms(-5, true) == 0);
    for (int i = 0; i < PREFS_TOAST_CHOICE_COUNT; i++)
        CHECK(prefs_toast_seconds(prefs_toast_choices[i]) == prefs_toast_choices[i]);
    /* shown: pop-ups on and Do Not Disturb off, nothing else */
    CHECK(prefs_popup_shown(true, false));
    CHECK(!prefs_popup_shown(true, true));
    CHECK(!prefs_popup_shown(false, false));
    CHECK(!prefs_popup_shown(false, true));
}

static void check_spots(void)
{
    /* follow: top -> top centre, bottom -> bottom centre, sides -> top-aligned */
    CHECK(same_spot(island_spot_for(PREFS_POPUP_FOLLOW, ISLAND_EDGE_TOP), ISLAND_EDGE_TOP,
                    ISLAND_ALIGN_CENTER));
    CHECK(same_spot(island_spot_for(PREFS_POPUP_FOLLOW, ISLAND_EDGE_BOTTOM), ISLAND_EDGE_BOTTOM,
                    ISLAND_ALIGN_CENTER));
    CHECK(same_spot(island_spot_for(PREFS_POPUP_FOLLOW, ISLAND_EDGE_LEFT), ISLAND_EDGE_LEFT,
                    ISLAND_ALIGN_START));
    CHECK(same_spot(island_spot_for(PREFS_POPUP_FOLLOW, ISLAND_EDGE_RIGHT), ISLAND_EDGE_RIGHT,
                    ISLAND_ALIGN_START));
    /* a chosen spot ignores the panel's edge */
    for (int e = 0; e < 4; e++) {
        enum island_edge f = (enum island_edge)e;
        CHECK(same_spot(island_spot_for(PREFS_POPUP_TOP_CENTER, f), ISLAND_EDGE_TOP,
                        ISLAND_ALIGN_CENTER));
        CHECK(same_spot(island_spot_for(PREFS_POPUP_TOP_LEFT, f), ISLAND_EDGE_TOP,
                        ISLAND_ALIGN_START));
        CHECK(same_spot(island_spot_for(PREFS_POPUP_TOP_RIGHT, f), ISLAND_EDGE_TOP,
                        ISLAND_ALIGN_END));
        CHECK(same_spot(island_spot_for(PREFS_POPUP_BOTTOM_CENTER, f), ISLAND_EDGE_BOTTOM,
                        ISLAND_ALIGN_CENTER));
        CHECK(same_spot(island_spot_for(PREFS_POPUP_BOTTOM_LEFT, f), ISLAND_EDGE_BOTTOM,
                        ISLAND_ALIGN_START));
        CHECK(same_spot(island_spot_for(PREFS_POPUP_BOTTOM_RIGHT, f), ISLAND_EDGE_BOTTOM,
                        ISLAND_ALIGN_END));
    }
    /* a value out of the enum: as follow */
    CHECK(same_spot(island_spot_for(PREFS_POPUP_POSITIONS, ISLAND_EDGE_LEFT), ISLAND_EDGE_LEFT,
                    ISLAND_ALIGN_START));
}

/* The known answers: a 1280 x 720 screen with a 28 px top panel. */
static void check_known(void)
{
    struct island_box work = { 0, 28, 1280, 692 }, out[3];
    int32_t w[3] = { 400, 360, 420 }, h[3] = { 60, 100, 60 };
    struct island_spot top = { ISLAND_EDGE_TOP, ISLAND_ALIGN_CENTER };
    CHECK(island_layout(work, top, 10, w, h, 3, out) == 3);
    CHECK(out[0].x == 440 && out[0].y == 38 && out[0].w == 400 && out[0].h == 60);
    CHECK(out[1].x == 460 && out[1].y == 38 + 60 + ISLAND_GAP && out[1].h == 100);
    CHECK(out[2].x == 430 && out[2].y == 38 + 60 + 8 + 100 + 8);
    /* distance 0 and 48 */
    CHECK(island_layout(work, top, 0, w, h, 1, out) == 1 && out[0].y == 28);
    CHECK(island_layout(work, top, 48, w, h, 1, out) == 1 && out[0].y == 76);
    /* out of range distances pulled in */
    CHECK(island_layout(work, top, -20, w, h, 1, out) == 1 && out[0].y == 28);
    CHECK(island_layout(work, top, 500, w, h, 1, out) == 1 && out[0].y == 76);
    /* corners: ISLAND_MARGIN from the side */
    struct island_spot tl = { ISLAND_EDGE_TOP, ISLAND_ALIGN_START };
    struct island_spot tr = { ISLAND_EDGE_TOP, ISLAND_ALIGN_END };
    CHECK(island_layout(work, tl, 10, w, h, 1, out) == 1 && out[0].x == 12 && out[0].y == 38);
    CHECK(island_layout(work, tr, 10, w, h, 1, out) == 1 && out[0].x == 1280 - 12 - 400);
    /* bottom: rising, the next above */
    struct island_spot bc = { ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_CENTER };
    struct island_box classic = { 0, 0, 1280, 680 };      /* a 40 px taskbar under it */
    CHECK(island_layout(classic, bc, 10, w, h, 2, out) == 2);
    CHECK(out[0].y == 680 - 10 - 60 && out[0].x == 440);
    CHECK(out[1].y == 680 - 10 - 60 - 8 - 100);
    struct island_spot bl = { ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_START };
    struct island_spot br = { ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_END };
    CHECK(island_layout(classic, bl, 4, w, h, 1, out) == 1 && out[0].x == 12 && out[0].y == 616);
    CHECK(island_layout(classic, br, 4, w, h, 1, out) == 1 && out[0].x == 868);
    /* a left panel 56 wide: from its edge, top-aligned, stacking down */
    struct island_box left = { 56, 0, 1224, 720 };
    struct island_spot ls = { ISLAND_EDGE_LEFT, ISLAND_ALIGN_START };
    CHECK(island_layout(left, ls, 10, w, h, 2, out) == 2);
    CHECK(out[0].x == 66 && out[0].y == 12 && out[1].x == 66 && out[1].y == 12 + 60 + 8);
    struct island_box right = { 0, 0, 1224, 720 };
    struct island_spot rs = { ISLAND_EDGE_RIGHT, ISLAND_ALIGN_START };
    CHECK(island_layout(right, rs, 10, w, h, 2, out) == 2);
    CHECK(out[0].x == 1224 - 10 - 400 && out[0].y == 12 && out[1].x == 1224 - 10 - 360);
    /* side, centred and at the end: the stack as a whole */
    struct island_spot lc = { ISLAND_EDGE_LEFT, ISLAND_ALIGN_CENTER };
    CHECK(island_layout(left, lc, 10, w, h, 2, out) == 2);
    CHECK(out[0].y == (720 - 168) / 2 && out[1].y == out[0].y + 68);
    struct island_spot le = { ISLAND_EDGE_LEFT, ISLAND_ALIGN_END };
    CHECK(island_layout(left, le, 10, w, h, 2, out) == 2);
    CHECK(out[1].y + out[1].h == 720 - 12);
    /* widths cut to the room; nothing laid out for bad counts or areas */
    int32_t wide[1] = { 5000 }, tiny[1] = { -3 };
    CHECK(island_layout(work, top, 10, wide, h, 1, out) == 1 && out[0].w == 1280 - 24 &&
          out[0].x == 12);
    CHECK(island_layout(work, top, 10, tiny, h, 1, out) == 1 && out[0].w == 1);
    CHECK(island_layout(work, top, 10, w, h, 0, out) == 0);
    CHECK(island_layout(work, top, 10, w, h, 4, out) == 0);
    CHECK(island_layout(work, top, 10, w, h, -1, out) == 0);
    struct island_box none = { 0, 0, 0, 720 };
    CHECK(island_layout(none, top, 10, w, h, 1, out) == 0);
    struct island_box narrow = { 0, 0, 10, 720 };
    CHECK(island_layout(narrow, top, 10, w, h, 1, out) == 1 && out[0].w == 1);
}

static void check_moves(void)
{
    struct island_box to = { 440, 38, 400, 60 };
    /* from under each edge: by its size and the distance */
    struct island_box e = island_entry(to, ISLAND_EDGE_TOP, 10);
    CHECK(e.x == 440 && e.y == 38 - 70 && e.w == 400 && e.h == 60);
    e = island_entry(to, ISLAND_EDGE_BOTTOM, 10);
    CHECK(e.y == 38 + 70);
    e = island_entry(to, ISLAND_EDGE_LEFT, 10);
    CHECK(e.x == 440 - 410 && e.y == 38);
    e = island_entry(to, ISLAND_EDGE_RIGHT, 10);
    CHECK(e.x == 440 + 410);
    e = island_entry(to, ISLAND_EDGE_TOP, -5);
    CHECK(e.y == 38 - 60);
    /* the move: starts at from, ends at to, eased (past half way at half time) */
    struct island_box from = island_entry(to, ISLAND_EDGE_TOP, 10);
    struct island_box m = island_moving(from, to, 0, 250);
    CHECK(m.y == from.y && m.x == from.x);
    m = island_moving(from, to, 125, 250);
    CHECK(m.y > from.y + (to.y - from.y) / 2 && m.y < to.y);
    m = island_moving(from, to, 250, 250);
    CHECK(m.y == to.y && m.x == to.x && m.w == to.w && m.h == to.h);
    m = island_moving(from, to, 100000, 250);
    CHECK(m.y == to.y);
    /* reduce motion (0): at once */
    m = island_moving(from, to, 0, 0);
    CHECK(m.y == to.y && m.x == to.x);
    /* monotonic, never past the end, both ways */
    for (int dir = 0; dir < 2; dir++) {
        struct island_box a = dir ? to : from, b = dir ? from : to;
        int32_t last = a.y;
        for (uint64_t t = 0; t <= 260; t++) {
            struct island_box k = island_moving(a, b, t, 250);
            bool ok = dir ? (k.y <= last && k.y >= b.y) : (k.y >= last && k.y <= b.y);
            CHECK(ok);
            last = k.y;
        }
        CHECK(last == b.y);
    }
}

static void check_random(void)
{
    for (int round = 0; round < 300000; round++) {
        struct island_box work = { rnd(-100, 400), rnd(-100, 400), rnd(1, 4000), rnd(1, 3000) };
        struct island_spot spot = { (enum island_edge)rnd(0, 3), (enum island_align)rnd(0, 2) };
        int n = rnd(1, 3);
        int32_t d = rnd(-10, 60);
        int32_t w[3], h[3];
        for (int i = 0; i < 3; i++) {
            w[i] = rnd(-10, 5000);
            h[i] = rnd(0, 200);
        }
        struct island_box out[3];
        CHECK(island_layout(work, spot, d, w, h, n, out) == n);
        int32_t dist = d < 0 ? 0 : d > 48 ? 48 : d;
        bool side = spot.edge == ISLAND_EDGE_LEFT || spot.edge == ISLAND_EDGE_RIGHT;
        for (int i = 0; i < n; i++) {
            CHECK(out[i].w >= 1 && out[i].h == h[i]);
            if (work.w > 2 * ISLAND_MARGIN)
                CHECK(out[i].w <= work.w - 2 * ISLAND_MARGIN);
            /* across a top or bottom stack: inside the work area when it fits */
            if (!side && work.w > 2 * ISLAND_MARGIN)
                CHECK(out[i].x >= work.x && out[i].x + out[i].w <= work.x + work.w);
            /* the first one exactly `distance` from its edge */
            if (i == 0) {
                switch (spot.edge) {
                case ISLAND_EDGE_TOP:    CHECK(out[0].y == work.y + dist); break;
                case ISLAND_EDGE_BOTTOM: CHECK(out[0].y + out[0].h == work.y + work.h - dist); break;
                case ISLAND_EDGE_LEFT:   CHECK(out[0].x == work.x + dist); break;
                case ISLAND_EDGE_RIGHT:  CHECK(out[0].x + out[0].w == work.x + work.w - dist); break;
                }
            } else {
                /* each next one ISLAND_GAP further from the edge, no overlap */
                switch (spot.edge) {
                case ISLAND_EDGE_TOP:
                case ISLAND_EDGE_LEFT:
                case ISLAND_EDGE_RIGHT:
                    CHECK(out[i].y == out[i - 1].y + out[i - 1].h + ISLAND_GAP);
                    break;
                case ISLAND_EDGE_BOTTOM:
                    CHECK(out[i].y + out[i].h + ISLAND_GAP == out[i - 1].y);
                    break;
                }
            }
        }
    }
}


/* ------------------------------------------------ live islands (step 2) -- */

static struct wm_island_set good_set(void)
{
    struct wm_island_set m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_ISLAND_SET;
    m.id = 3;
    m.kind = WM_ISLAND_PROGRESS;
    m.flags = WM_ISLAND_ONGOING;
    m.progress = 640;
    m.seconds_left = 180;
    strcpy(m.title, "Copying 3 files to STICK");
    strcpy(m.icon, "transfers");
    strcpy(m.buttons[0], "Stop");
    return m;
}

/* What the check promises of anything it accepts. */
static bool meets_rules(const struct wm_island_set *m)
{
    if (m->id >= WM_ISLANDS_PER_PROGRAM || m->kind < 1 || m->kind > 3 ||
        (m->flags & ~WM_ISLAND_FLAGS_KNOWN) || m->header.window != 0)
        return false;
    if (m->kind == WM_ISLAND_PROGRESS) {
        if (m->progress > 1000 && m->progress != WM_ISLAND_BUSY)
            return false;
        if (m->seconds_left > WM_ISLAND_SECONDS_MAX && m->seconds_left != WM_ISLAND_NO_TIME)
            return false;
    } else if (m->progress != WM_ISLAND_NO_PROGRESS || m->seconds_left != WM_ISLAND_NO_TIME) {
        return false;
    }
    const char *fields[] = { m->title, m->body, m->icon, m->buttons[0], m->buttons[1] };
    size_t sizes[] = { sizeof m->title, sizeof m->body, sizeof m->icon, sizeof m->buttons[0],
                       sizeof m->buttons[1] };
    for (int f = 0; f < 5; f++) {
        size_t len = strnlen(fields[f], sizes[f]);
        if (len == sizes[f])
            return false;
        for (size_t i = 0; i < len; i++)
            if ((unsigned char)fields[f][i] < 0x20 || fields[f][i] == 0x7F)
                return false;
        for (size_t i = len; i < sizes[f]; i++)
            if (fields[f][i] != 0)
                return false;
    }
    if (m->title[0] == '\0' || (m->buttons[0][0] == '\0' && m->buttons[1][0] != '\0'))
        return false;
    return true;
}

static void check_island_messages(void)
{
    struct wm_island_set m = good_set();
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    CHECK(wm_island_check(&m, sizeof m - 1) == WM_ISLAND_RULE_SIZE);
    CHECK(wm_island_check(&m, sizeof m + 1) == WM_ISLAND_RULE_SIZE);
    CHECK(wm_island_check(NULL, sizeof m) == WM_ISLAND_RULE_SIZE);
    CHECK(sizeof m <= 256);
    /* the id, kind and flags */
    m.id = WM_ISLANDS_PER_PROGRAM;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_ID);
    m = good_set();
    m.kind = 0;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_KIND);
    m.kind = 4;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_KIND);
    m = good_set();
    m.flags = 4;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_FLAGS);
    m.flags = WM_ISLAND_ONGOING | WM_ISLAND_URGENT;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    /* progress and time, and how they fit the kind */
    m = good_set();
    m.progress = 1000;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    m.progress = 1001;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_PROGRESS);
    m.progress = WM_ISLAND_BUSY;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    m.progress = WM_ISLAND_NO_PROGRESS;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_PROGRESS);
    m = good_set();
    m.seconds_left = WM_ISLAND_SECONDS_MAX;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    m.seconds_left = WM_ISLAND_SECONDS_MAX + 1;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_TIME);
    m.seconds_left = WM_ISLAND_NO_TIME;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    m = good_set();
    m.kind = WM_ISLAND_REMINDER;            /* progress on a kind without one */
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_PROGRESS);
    m.progress = WM_ISLAND_NO_PROGRESS;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_TIME);
    m.seconds_left = WM_ISLAND_NO_TIME;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    /* the generation is the program's own: any value (L3) */
    m = good_set();
    m.generation = 0xFFFFFFFFu;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    m = good_set();
    m.header.window = 7;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_RESERVED);
    /* texts: empty title, unended, bytes after the end, controls */
    m = good_set();
    m.title[0] = '\0';
    memset(m.title, 0, sizeof m.title);
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_TITLE);
    m = good_set();
    memset(m.title, 'a', sizeof m.title);
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_TITLE);
    m.title[sizeof m.title - 1] = '\0';     /* 47 letters: fits */
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    m = good_set();
    m.title[30] = 'x';                      /* hidden after the end */
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_TITLE);
    m = good_set();
    m.title[2] = '\n';
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_TITLE);
    m = good_set();
    m.title[2] = 0x7F;
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_TITLE);
    m = good_set();
    strcpy(m.body, "tab\there");
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_BODY);
    /* UTF-8: good, overlong, cut, surrogate, past U+10FFFF, C1, a lone
     * continuation */
    static const struct { const char *text; bool ok; } utf8[] = {
        { "Caf\xC3\xA9 \xC2\xB7 \xE2\x80\xA6 \xF0\x9F\x93\x81", true },
        { "\xC0\xAF", false }, { "\xE0\x80\xAF", false }, { "\xF0\x80\x80\xAF", false },
        { "\xC3", false }, { "\xE2\x80", false }, { "\xED\xA0\x80", false },
        { "\xF4\x90\x80\x80", false }, { "\xC2\x85", false }, { "\x80", false },
        { "\xFF", false }, { "\xF5\x80\x80\x80", false }, { "\xEF\xBF\xBF", true },
    };
    for (size_t i = 0; i < sizeof utf8 / sizeof utf8[0]; i++) {
        m = good_set();
        memset(m.body, 0, sizeof m.body);
        strcpy(m.body, utf8[i].text);
        CHECK((wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE) == utf8[i].ok);
        if ((wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE) != utf8[i].ok)
            printf("  the text #%zu\n", i);
    }
    /* the icon: a picture's name only */
    static const char *const bad_icons[] = { "../etc", "a/b", "Info", "a.bmp", "x y", "\xC3\xA9" };
    for (size_t i = 0; i < sizeof bad_icons / sizeof bad_icons[0]; i++) {
        m = good_set();
        memset(m.icon, 0, sizeof m.icon);
        strcpy(m.icon, bad_icons[i]);
        CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_ICON);
    }
    m = good_set();
    memset(m.icon, 0, sizeof m.icon);
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);    /* "" = info */
    /* buttons: the second without a first; unended */
    m = good_set();
    memset(m.buttons, 0, sizeof m.buttons);
    strcpy(m.buttons[1], "Dismiss");
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_BUTTONS);
    strcpy(m.buttons[0], "Snooze");
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_NONE);
    memset(m.buttons[1], 'z', sizeof m.buttons[1]);
    CHECK(wm_island_check(&m, sizeof m) == WM_ISLAND_RULE_BUTTONS);
    /* every rule has words; an unknown one too */
    for (uint32_t r = 0; r <= WM_ISLAND_RULE_LAST + 3; r++)
        CHECK(wm_island_rule_text(r) != NULL && wm_island_rule_text(r)[0] != '\0');

    /* random and mutated messages: never a crash (ASan/UBSan), and
     * whatever is accepted meets every rule */
    int accepted = 0;
    for (int round = 0; round < 1000000; round++) {
        struct wm_island_set r = good_set();
        unsigned char *bytes = (unsigned char *)&r;
        if (round % 8 == 0) {
            for (size_t i = 0; i < sizeof r; i++)
                bytes[i] = (unsigned char)next();
        } else {
            int flips = 1 + (int)(next() % 4);
            for (int f = 0; f < flips; f++)
                bytes[next() % sizeof r] = (unsigned char)next();
        }
        size_t size = round % 97 == 0 ? (size_t)(next() % (sizeof r + 1)) : sizeof r;
        uint32_t rule = wm_island_check(&r, size);
        CHECK(rule <= WM_ISLAND_RULE_LAST);
        if (rule == WM_ISLAND_RULE_NONE) {
            accepted++;
            CHECK(size == sizeof r && meets_rules(&r));
        }
    }
    CHECK(accepted > 1000);             /* the mutations do reach "fine" */

    /* the progress line */
    char line[160];
    island_progress_line(640, 180, "", line, sizeof line);
    CHECK(strcmp(line, "64% \xC2\xB7 3 min left") == 0);
    island_progress_line(999, 0xFFFFFFFFu, NULL, line, sizeof line);
    CHECK(strcmp(line, "99%") == 0);
    island_progress_line(1000, 0, "", line, sizeof line);
    CHECK(strcmp(line, "100% \xC2\xB7 0 s left") == 0);
    island_progress_line(0xFFFE, 40, "to STICK", line, sizeof line);
    CHECK(strcmp(line, "Working\xE2\x80\xA6 \xC2\xB7 40 s left \xC2\xB7 to STICK") == 0);
    island_progress_line(5, 61, "", line, sizeof line);
    CHECK(strcmp(line, "0% \xC2\xB7 2 min left") == 0);
    island_progress_line(500, 3600, "", line, sizeof line);
    CHECK(strcmp(line, "50% \xC2\xB7 1 h left") == 0);
    island_progress_line(500, 3661, "", line, sizeof line);
    CHECK(strcmp(line, "50% \xC2\xB7 1 h 2 min left") == 0);
    island_progress_line(500, WM_ISLAND_SECONDS_MAX, "", line, sizeof line);
    CHECK(strcmp(line, "50% \xC2\xB7 168 h left") == 0);
    /* cut short: always ended, never half a letter */
    for (size_t size = 1; size < 40; size++) {
        char small[40];
        memset(small, 'Q', sizeof small);
        island_progress_line(0xFFFE, 40, "\xE2\x80\xA6\xE2\x80\xA6", small, size);
        size_t len = strnlen(small, size);
        CHECK(len < size);
        /* the end is a whole letter: no lead byte without its continuations */
        size_t i = 0;
        bool whole = true;
        while (i < len) {
            unsigned char c = (unsigned char)small[i];
            size_t n = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
            if (i + n > len)
                whole = false;
            i += n;
        }
        CHECK(whole);
    }
}

/* ------------------------------------------------------- media sessions -- */

static struct wm_media_set good_media(void)
{
    struct wm_media_set m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_MEDIA_SET;
    m.state = WM_MEDIA_PLAYING;
    m.controls = WM_MEDIA_CAN_KNOWN;
    m.track = 7;
    m.position_ms = 83000;
    m.length_ms = 214000;
    strcpy(m.title, "Northern Lights");
    strcpy(m.artist, "The Quiet Hours");
    strcpy(m.album, "Night Roads");
    strcpy(m.icon, "music");
    return m;
}

static bool clean_field(const char *f, size_t size, bool may_be_empty)
{
    size_t len = strnlen(f, size);
    if (len == size || (len == 0 && !may_be_empty))
        return false;
    for (size_t i = 0; i < len; i++)
        if ((unsigned char)f[i] < 0x20 || f[i] == 0x7F)
            return false;
    for (size_t i = len; i < size; i++)
        if (f[i] != 0)
            return false;
    return true;
}

/* What wm_media_check promises of anything it accepts. */
static bool media_meets_rules(const struct wm_media_set *m)
{
    if (m->state < 1 || m->state > 3 || (m->controls & ~WM_MEDIA_CAN_KNOWN) ||
        m->reserved != 0 || m->header.window != 0)
        return false;
    if (m->length_ms > WM_MEDIA_TIME_MAX || m->position_ms > WM_MEDIA_TIME_MAX ||
        (m->length_ms != 0 && m->position_ms > m->length_ms))
        return false;
    return clean_field(m->title, sizeof m->title, false) &&
           clean_field(m->artist, sizeof m->artist, true) &&
           clean_field(m->album, sizeof m->album, true) &&
           clean_field(m->icon, sizeof m->icon, true);
}

/* Is `text` whole UTF-8 (every lead byte with all its continuations)? */
static bool whole_letters(const char *text)
{
    size_t len = strlen(text);
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)text[i];
        size_t n = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        if (c >= 0x80 && c < 0xC2)
            return false;
        if (i + n > len)
            return false;
        for (size_t k = 1; k < n; k++)
            if (((unsigned char)text[i + k] & 0xC0) != 0x80)
                return false;
        i += n;
    }
    return true;
}

static void check_media_messages(void)
{
    struct wm_media_set m = good_media();
    CHECK(sizeof m <= 256 && sizeof(struct wm_media_art) <= 256);
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_NONE);
    CHECK(wm_media_check(&m, sizeof m - 1) == WM_MEDIA_RULE_SIZE);
    CHECK(wm_media_check(&m, sizeof m + 1) == WM_MEDIA_RULE_SIZE);
    CHECK(wm_media_check(NULL, sizeof m) == WM_MEDIA_RULE_SIZE);
    /* the state */
    for (int st = 0; st < 256; st++) {
        m = good_media();
        m.state = (uint8_t)st;
        CHECK((wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_NONE) == (st >= 1 && st <= 3));
        if (st == 0 || st > 3)
            CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_STATE);
    }
    /* each unknown control bit */
    for (int bit = 0; bit < 8; bit++) {
        m = good_media();
        m.controls = (uint8_t)(1u << bit);
        bool known = (m.controls & ~WM_MEDIA_CAN_KNOWN) == 0;
        CHECK(wm_media_check(&m, sizeof m) == (known ? WM_MEDIA_RULE_NONE
                                                     : WM_MEDIA_RULE_CONTROLS));
    }
    m = good_media();
    m.controls = 0;                     /* a session with no controls: allowed */
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_NONE);
    /* the times: at the week and past it; position at and past the length;
     * an unknown length (a stream) takes any position up to the week */
    m = good_media();
    m.length_ms = WM_MEDIA_TIME_MAX;
    m.position_ms = WM_MEDIA_TIME_MAX;
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_NONE);
    m.length_ms = WM_MEDIA_TIME_MAX + 1;
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_TIME);
    m.length_ms = 0;
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_NONE);
    m.position_ms = WM_MEDIA_TIME_MAX + 1;
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_TIME);
    m = good_media();
    m.position_ms = m.length_ms;
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_NONE);
    m.position_ms = m.length_ms + 1;
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_TIME);
    m.position_ms = 0xFFFFFFFFu;
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_TIME);
    /* reserved fields and the header's window */
    m = good_media();
    m.reserved = 1;
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_RESERVED);
    m = good_media();
    m.header.window = 5;
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_RESERVED);
    /* texts: the title must be there; every field ended, clean, zero after */
    m = good_media();
    memset(m.title, 0, sizeof m.title);
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_TITLE);
    m = good_media();
    memset(m.title, 'A', sizeof m.title);           /* not ended */
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_TITLE);
    m = good_media();
    memset(m.title, 'A', sizeof m.title - 1);       /* exactly full: fine */
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_NONE);
    m = good_media();
    m.title[sizeof m.title - 1] = 'x';              /* a byte hidden after the end */
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_TITLE);
    static const char *const bad[] = { "a\nb", "\x1B[2J", "\x7F", "\xC0\xAF", "\xE0\x80\xAF",
                                       "\xED\xA0\x80", "\xF4\x90\x80\x80", "\xC2\x85",
                                       "\xE2\x82", "\x80", "\xFF" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        m = good_media();
        memset(m.artist, 0, sizeof m.artist);
        strcpy(m.artist, bad[i]);
        CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_ARTIST);
        m = good_media();
        memset(m.album, 0, sizeof m.album);
        strcpy(m.album, bad[i]);
        CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_ALBUM);
        m = good_media();
        memset(m.title, 0, sizeof m.title);
        strcpy(m.title, bad[i]);
        CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_TITLE);
    }
    m = good_media();
    m.artist[0] = '\0';
    m.album[0] = '\0';
    memset(m.artist, 0, sizeof m.artist);
    memset(m.album, 0, sizeof m.album);
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_NONE);   /* both optional */
    m = good_media();
    strcpy(m.icon, "../x");
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_ICON);
    m = good_media();
    strcpy(m.title, "Caf\xC3\xA9 \xE2\x80\x94 \xF0\x9F\x8E\xB5");  /* é, —, a note */
    CHECK(wm_media_check(&m, sizeof m) == WM_MEDIA_RULE_NONE);

    /* the art's numbers */
    struct wm_media_art a;
    memset(&a, 0, sizeof a);
    a.header.type = WM_MEDIA_ART;
    CHECK(wm_media_art_check(&a, sizeof a) == WM_MEDIA_RULE_NONE);          /* none */
    CHECK(wm_media_art_check(&a, sizeof a - 1) == WM_MEDIA_RULE_SIZE);
    CHECK(wm_media_art_check(NULL, sizeof a) == WM_MEDIA_RULE_SIZE);
    a.stride = 4;
    CHECK(wm_media_art_check(&a, sizeof a) == WM_MEDIA_RULE_ART);           /* none with rows */
    a.width = a.height = WM_MEDIA_ART_MAX;
    a.stride = WM_MEDIA_ART_MAX;
    CHECK(wm_media_art_check(&a, sizeof a) == WM_MEDIA_RULE_NONE);
    a.width = WM_MEDIA_ART_MAX + 1;
    a.stride = WM_MEDIA_ART_MAX + 1;
    CHECK(wm_media_art_check(&a, sizeof a) == WM_MEDIA_RULE_ART);
    a.width = 64;
    a.height = 0;
    a.stride = 64;
    CHECK(wm_media_art_check(&a, sizeof a) == WM_MEDIA_RULE_ART);
    a.height = 64;
    a.stride = 63;
    CHECK(wm_media_art_check(&a, sizeof a) == WM_MEDIA_RULE_ART);           /* rows too short */
    a.stride = WM_MEDIA_ART_MAX + 1;
    CHECK(wm_media_art_check(&a, sizeof a) == WM_MEDIA_RULE_ART);
    a.stride = 64;
    a.reserved = 1;
    CHECK(wm_media_art_check(&a, sizeof a) == WM_MEDIA_RULE_RESERVED);
    a.reserved = 0;
    a.header.window = 1;
    CHECK(wm_media_art_check(&a, sizeof a) == WM_MEDIA_RULE_RESERVED);
    for (uint32_t r = 0; r <= WM_MEDIA_RULE_LAST + 1; r++)
        CHECK(wm_media_rule_text(r) != NULL && wm_media_rule_text(r)[0] != '\0');

    /* a million random and mutated messages: never a crash, everything
     * accepted meets every rule */
    long accepted = 0;
    for (int round = 0; round < 1000000; round++) {
        struct wm_media_set r = good_media();
        unsigned char *b = (unsigned char *)&r;
        if (round % 4 == 0) {
            for (size_t i = 0; i < sizeof r; i++)
                b[i] = (unsigned char)next();
        } else {
            int flips = 1 + (int)(next() % 6);
            for (int f = 0; f < flips; f++)
                b[next() % sizeof r] = (unsigned char)next();
        }
        size_t size = round % 97 == 0 ? (size_t)(next() % 300) : sizeof r;
        uint32_t rule = wm_media_check(&r, size);
        CHECK(rule <= WM_MEDIA_RULE_LAST);
        if (rule == WM_MEDIA_RULE_NONE) {
            accepted++;
            if (!media_meets_rules(&r))
                CHECK(!"an accepted media SET breaks a rule");
        }
        struct wm_media_art ar;
        unsigned char *ab = (unsigned char *)&ar;
        for (size_t i = 0; i < sizeof ar; i++)
            ab[i] = round % 3 == 0 ? (unsigned char)next() : 0;
        ar.width = (uint16_t)(next() % 160);
        ar.height = (uint16_t)(next() % 160);
        ar.stride = (uint32_t)(next() % 160);
        if (wm_media_art_check(&ar, sizeof ar) == WM_MEDIA_RULE_NONE) {
            bool none = ar.width == 0 && ar.height == 0 && ar.stride == 0;
            CHECK(ar.reserved == 0 && ar.header.window == 0);
            CHECK(none || (ar.width >= 1 && ar.height >= 1 && ar.width <= WM_MEDIA_ART_MAX &&
                           ar.height <= WM_MEDIA_ART_MAX && ar.stride >= ar.width &&
                           ar.stride <= WM_MEDIA_ART_MAX));
        }
    }
    CHECK(accepted > 1000);             /* the mutations reach the accepted side */

    /* wm_media_fit: anything at all becomes a text the check takes, cut at
     * a letter, the rest of the field zero */
    char field[WM_MEDIA_TITLE_MAX];
    wm_media_fit(field, sizeof field, "Northern Lights");
    CHECK(strcmp(field, "Northern Lights") == 0);
    wm_media_fit(field, sizeof field, NULL);
    CHECK(field[0] == '\0');
    wm_media_fit(field, sizeof field, "a\nb");
    CHECK(strcmp(field, "a\xEF\xBF\xBD" "b") == 0);
    wm_media_fit(field, sizeof field, "\xC0\xAF!");
    CHECK(strcmp(field, "\xEF\xBF\xBD\xEF\xBF\xBD!") == 0);
    wm_media_fit(field, sizeof field, "x\xE2\x82");                 /* cut short at the end */
    CHECK(strcmp(field, "x\xEF\xBF\xBD") == 0);
    wm_media_fit(field, sizeof field, "\xED\xA0\x80" "z");          /* a surrogate */
    CHECK(strcmp(field, "\xEF\xBF\xBD" "z") == 0);
    wm_media_fit(field, sizeof field, "\xC2\x85" "c");              /* C1 */
    CHECK(strcmp(field, "\xEF\xBF\xBD" "c") == 0);
    char lots[300];
    memset(lots, 0, sizeof lots);
    for (size_t i = 0; i + 2 < sizeof lots - 1; i += 2)
        memcpy(lots + i, "\xC3\xA9", 2);                            /* é, é, ... */
    wm_media_fit(field, sizeof field, lots);
    CHECK(strlen(field) == 62 && whole_letters(field));             /* 31 whole é */
    wm_media_fit(field, 1, "abc");
    CHECK(field[0] == '\0');
    for (int round = 0; round < 200000; round++) {
        char text[120];
        size_t len = (size_t)(next() % sizeof text);
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)next();
            text[i] = (char)(c == 0 ? 'q' : c);
        }
        text[len] = '\0';
        struct wm_media_set f = good_media();
        size_t sizes[3] = { sizeof f.title, sizeof f.artist, sizeof f.album };
        char *fields[3] = { f.title, f.artist, f.album };
        int which = round % 3;
        memset(fields[which], 'Z', sizes[which]);       /* garbage the fit must clear */
        wm_media_fit(fields[which], sizes[which], text);
        if (which == 0 && f.title[0] == '\0')
            strcpy(f.title, "t");                       /* (an empty title is the check's) */
        CHECK(wm_media_check(&f, sizeof f) == WM_MEDIA_RULE_NONE);
        CHECK(whole_letters(fields[which]));
    }

    /* the media island's helpers */
    CHECK(island_media_position(1000, 200000, true, 5000) == 6000);
    CHECK(island_media_position(1000, 200000, false, 5000) == 1000);
    CHECK(island_media_position(199000, 200000, true, 5000) == 200000);
    CHECK(island_media_position(1000, 0, true, 5000) == 6000);           /* a stream */
    CHECK(island_media_position(0, 0, true, UINT64_MAX) == WM_MEDIA_TIME_MAX);
    CHECK(island_media_position(WM_MEDIA_TIME_MAX, 0, true, 1000) == WM_MEDIA_TIME_MAX);
    char t[16];
    island_media_time(7000, t, sizeof t);
    CHECK(strcmp(t, "0:07") == 0);
    island_media_time(214000, t, sizeof t);
    CHECK(strcmp(t, "3:34") == 0);
    island_media_time(3723000, t, sizeof t);
    CHECK(strcmp(t, "1:02:03") == 0);
    island_media_time(3599999, t, sizeof t);
    CHECK(strcmp(t, "59:59") == 0);
    island_media_time(WM_MEDIA_TIME_MAX, t, sizeof t);
    CHECK(strcmp(t, "168:00:00") == 0);
    island_media_time(0xFFFFFFFFu, t, 4);
    CHECK(strlen(t) < 4);
    island_media_time(5000, t, 1);
    CHECK(t[0] == '\0');
    CHECK(island_media_wanted(WM_MEDIA_PLAYING, 999999999, WM_MEDIA_PAUSED_KEEP_MS));
    CHECK(island_media_wanted(WM_MEDIA_PAUSED, WM_MEDIA_PAUSED_KEEP_MS - 1,
                              WM_MEDIA_PAUSED_KEEP_MS));
    CHECK(!island_media_wanted(WM_MEDIA_PAUSED, WM_MEDIA_PAUSED_KEEP_MS,
                               WM_MEDIA_PAUSED_KEEP_MS));
    CHECK(!island_media_wanted(WM_MEDIA_STOPPED, 0, WM_MEDIA_PAUSED_KEEP_MS));
    CHECK(!island_media_wanted(0, 0, WM_MEDIA_PAUSED_KEEP_MS));
    CHECK(island_media_seek_at(150, 100, 200, 200000) == 50000);
    CHECK(island_media_seek_at(50, 100, 200, 200000) == 0);
    CHECK(island_media_seek_at(400, 100, 200, 200000) == 200000);
    CHECK(island_media_seek_at(150, 100, 200, 0) == 0);
    CHECK(island_media_seek_at(150, 100, 0, 200000) == 0);
    CHECK(island_media_seek_at(INT32_MIN, INT32_MAX, INT32_MAX, WM_MEDIA_TIME_MAX) == 0);
    CHECK(island_media_seek_at(INT32_MAX, INT32_MIN, INT32_MAX, WM_MEDIA_TIME_MAX) ==
          WM_MEDIA_TIME_MAX);
}

/* ---------------------------------------------- notify --live's lines -- */

static char fed[16][64];
static int fed_count, fed_long;

static void fed_line(void *ctx, enum line_feed_what what, const char *line)
{
    (void)ctx;
    if (what == LINE_FEED_TOO_LONG) {
        fed_long++;
        return;
    }
    if (fed_count < 16)
        snprintf(fed[fed_count], sizeof fed[0], "%s", line);
    fed_count++;
}

/* `text` fed in pieces of `step` bytes into a 16-byte buffer. */
static void feed_all(const char *text, size_t step, bool end)
{
    char buf[16];
    struct line_feed f;
    line_feed_init(&f, buf, sizeof buf);
    fed_count = fed_long = 0;
    size_t n = strlen(text);
    for (size_t at = 0; at < n; at += step)
        line_feed_put(&f, text + at, n - at < step ? n - at : step, fed_line, NULL);
    if (end)
        line_feed_end(&f, fed_line, NULL);
}

static void check_line_feed(void)
{
    for (size_t step = 1; step <= 40; step++) {
        /* the last line without a newline counts at the end (K1310 L8) */
        feed_all("progress 10\nprogress 20", step, true);
        CHECK(fed_count == 2 && strcmp(fed[1], "progress 20") == 0 && fed_long == 0);
        feed_all("progress 10\nprogress 20", step, false);
        CHECK(fed_count == 1 && strcmp(fed[0], "progress 10") == 0);
        /* empty lines and \r\n skipped */
        feed_all("\r\na\r\n\n\nb\n", step, true);
        CHECK(fed_count == 2 && strcmp(fed[0], "a") == 0 && strcmp(fed[1], "b") == 0);
        /* 15 bytes fit; 16 are refused whole, once, never cut */
        feed_all("123456789012345\n1234567890123456\nnext", step, true);
        CHECK(fed_count == 2 && strcmp(fed[0], "123456789012345") == 0 &&
              strcmp(fed[1], "next") == 0 && fed_long == 1);
        feed_all("a very long last line with no end", step, true);
        CHECK(fed_count == 0 && fed_long == 1);
    }
}

int main(void)
{
    check_line_feed();
    check_prefs();
    check_spots();
    check_known();
    check_moves();
    check_random();
    check_island_messages();
    check_media_messages();
    if (failures != 0) {
        printf("islands: %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("islands: all %d checks passed\n", checks);
    return 0;
}
