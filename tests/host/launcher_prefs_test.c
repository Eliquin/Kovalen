/*
 * launcher_prefs_test.c - host checks of the Applications launcher's
 * settings and size (user/lib/launcher_prefs.c, K1030-K1033): the
 * defaults (the launcher's old look), forgiving reading of hand-edited and
 * hostile values, the safe minimum of Lock and Power, the snug size for
 * few and many apps, small and large screens, and a few hundred thousand
 * random inputs that must always give a box inside the room (and the
 * height limit, K1043) with at least one column. Built with -Wall -Wextra -Werror and ASan/UBSan
 * (make launcher-prefs-host-test).
 */
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "launcher_prefs.h"

static int failures, checks;

#define CHECK(c)                                                              \
    do {                                                                      \
        checks++;                                                             \
        if (!(c)) {                                                           \
            failures++;                                                       \
            printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);             \
        }                                                                     \
    } while (0)

static void hidden_is(const struct launcher_prefs *p, const char *want)
{
    char out[128];
    CHECK(launcher_prefs_format_hidden(p, out, sizeof out) == 0);
    checks++;
    if (strcmp(out, want) != 0) {
        failures++;
        printf("FAILED hidden: \"%s\", wanted \"%s\"\n", out, want);
    }
}

static void defaults(void)
{
    struct launcher_prefs p;
    launcher_prefs_default(&p);
    hidden_is(&p, "");
    CHECK(p.columns == 5 && p.column == 110 && p.row == 104 && p.margin == 25);
    CHECK(p.max_height == 0);                       /* no limit (K1043) */
    CHECK(launcher_prefs_spacing_default(&p));
    /* the old launcher: a 600-pixel apps side, 832 with the Pinned list */
    CHECK(p.columns * p.column + 2 * p.margin == 600);
    for (int i = 0; i < LAUNCHER_TOOL_COUNT; i++) {
        const struct launcher_tool_info *in = launcher_tool_info(i);
        CHECK(in != NULL && in->name[0] != '\0' && in->title[0] != '\0' && in->about[0] != '\0');
        CHECK(launcher_tool_find(in->name, strlen(in->name)) == i);
        CHECK(launcher_tool_shown(&p, i, true) && launcher_tool_shown(&p, i, false));
        CHECK(!launcher_tool_kept(&p, i, false));
    }
    CHECK(launcher_tools_shown(&p, true) == LAUNCHER_TOOL_COUNT);
    CHECK(launcher_tool_info(-1) == NULL && launcher_tool_info(LAUNCHER_TOOL_COUNT) == NULL);
    CHECK(launcher_tool_find("homes", 5) == -1 && launcher_tool_find("hom", 3) == -1);
    CHECK(!launcher_tool_shown(&p, -1, true) && !launcher_tool_shown(&p, 99, true));
    /* only Lock and Power are the safe minimum */
    CHECK(launcher_tool_info(LAUNCHER_TOOL_LOCK)->safe && launcher_tool_info(LAUNCHER_TOOL_POWER)->safe);
    CHECK(!launcher_tool_info(LAUNCHER_TOOL_HOME)->safe &&
          !launcher_tool_info(LAUNCHER_TOOL_SEARCH)->safe &&
          !launcher_tool_info(LAUNCHER_TOOL_SETTINGS)->safe);
}

static void forgiving(void)
{
    struct launcher_prefs p;
    /* unknown names skipped, twice counts once, commas and tabs separate */
    launcher_prefs_read(&p, " search,,lock\tbogus search  HOME power-off ", 5, 110, 104, 25, 0);
    hidden_is(&p, "search lock");
    CHECK(p.hidden[LAUNCHER_TOOL_SEARCH] && p.hidden[LAUNCHER_TOOL_LOCK]);
    CHECK(!p.hidden[LAUNCHER_TOOL_HOME] && !p.hidden[LAUNCHER_TOOL_POWER]);
    /* hostile numbers: pulled to the nearest limit */
    launcher_prefs_read(&p, NULL, INT64_MIN, INT64_MAX, -5, 1000000, 0);
    CHECK(p.columns == LAUNCHER_COLUMNS_MIN && p.column == LAUNCHER_COLUMN_MAX &&
          p.row == LAUNCHER_ROW_MIN && p.margin == LAUNCHER_MARGIN_MAX);
    launcher_prefs_read(&p, NULL, 13, 79, 201, -1, 0);
    CHECK(p.columns == 12 && p.column == 80 && p.row == 200 && p.margin == 0);
    CHECK(!launcher_prefs_spacing_default(&p));
    launcher_prefs_read(&p, "", 1, 80, 92, 0, 0);
    CHECK(p.columns == 1 && p.column == 80 && p.row == 92 && p.margin == 0);
    CHECK(launcher_clamp_columns(7) == 7 && launcher_clamp_column(150) == 150 &&
          launcher_clamp_row(120) == 120 && launcher_clamp_margin(30) == 30);
    /* every one hidden, formatted back in order */
    launcher_prefs_read(&p, "power lock settings search home", 5, 110, 104, 25, 0);
    hidden_is(&p, "home search settings lock power");
    char tiny[8];
    CHECK(launcher_prefs_format_hidden(&p, tiny, sizeof tiny) == -E2BIG && tiny[0] == '\0');
    CHECK(launcher_prefs_format_hidden(&p, tiny, 0) == -E2BIG);
    /* a 2000-byte value of junk: nothing found, nothing overrun */
    char junk[2001];
    memset(junk, 'x', sizeof junk - 1);
    junk[sizeof junk - 1] = '\0';
    launcher_prefs_read(&p, junk, 5, 110, 104, 25, 0);
    hidden_is(&p, "");
}

/* The safe minimum: with the panel's power menu hidden, Lock and Power
 * stay whatever the setting says; the others go. */
static void safe_minimum(void)
{
    struct launcher_prefs p;
    launcher_prefs_read(&p, "home search settings lock power", 5, 110, 104, 25, 0);
    CHECK(launcher_tools_shown(&p, true) == 0);     /* the panel has its own */
    CHECK(launcher_tools_shown(&p, false) == 2);
    CHECK(launcher_tool_shown(&p, LAUNCHER_TOOL_LOCK, false) &&
          launcher_tool_shown(&p, LAUNCHER_TOOL_POWER, false));
    CHECK(launcher_tool_kept(&p, LAUNCHER_TOOL_POWER, false) &&
          launcher_tool_kept(&p, LAUNCHER_TOOL_LOCK, false));
    CHECK(!launcher_tool_kept(&p, LAUNCHER_TOOL_POWER, true));
    CHECK(!launcher_tool_shown(&p, LAUNCHER_TOOL_HOME, false) &&
          !launcher_tool_shown(&p, LAUNCHER_TOOL_SEARCH, false) &&
          !launcher_tool_shown(&p, LAUNCHER_TOOL_SETTINGS, false));
    /* each one hidden alone */
    for (int t = 0; t < LAUNCHER_TOOL_COUNT; t++) {
        launcher_prefs_read(&p, launcher_tool_info(t)->name, 5, 110, 104, 25, 0);
        CHECK(!launcher_tool_shown(&p, t, true));
        CHECK(launcher_tools_shown(&p, true) == LAUNCHER_TOOL_COUNT - 1);
        CHECK(launcher_tool_shown(&p, t, false) == launcher_tool_info(t)->safe);
        for (int o = 0; o < LAUNCHER_TOOL_COUNT; o++)
            if (o != t)
                CHECK(launcher_tool_shown(&p, o, true));
    }
}

static struct launcher_box fit(const struct launcher_prefs *p, int top, int stack, bool pinned,
                               int tools, int32_t room_w, int32_t room_h)
{
    struct launcher_fit_in in = { .top_tiles = top, .stack_tiles = stack, .pinned = pinned,
                                  .tools = tools, .room_w = room_w, .room_h = room_h };
    struct launcher_box b;
    launcher_fit(p, &in, &b);
    return b;
}

static void sizes(void)
{
    struct launcher_prefs p;
    launcher_prefs_default(&p);
    /* today's catalog on a 1280 x 720 screen: 20 tiles at the top (one
     * stack of 3), 5 columns, 4 rows - snug, no band below */
    struct launcher_box b = fit(&p, 20, 3, true, 5, 1272, 684);
    CHECK(b.columns == 5 && b.pinned && b.left_w == 600 && b.w == 832);
    CHECK(b.h == LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + 4 * 104 + LAUNCHER_BOTTOM);
    CHECK(b.grid_h == 4 * 104);
    /* one app more: a fifth row */
    b = fit(&p, 21, 3, true, 5, 1272, 684);
    CHECK(b.h == LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + 5 * 104 + LAUNCHER_BOTTOM);
    /* few apps: fewer columns, narrower, one row */
    b = fit(&p, 3, 0, false, 5, 1272, 684);
    CHECK(b.columns == 3 && b.left_w == 3 * 110 + 50 && b.w == b.left_w);
    CHECK(b.h == LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + 104 + LAUNCHER_BOTTOM);
    /* a stack with more apps than the top has tiles: its rows and title */
    b = fit(&p, 2, 9, false, 5, 1272, 684);
    CHECK(b.columns == 5 && b.grid_h == 2 * 104 + LAUNCHER_TITLE_H);
    /* many apps: as tall as the room, then the grid scrolls */
    b = fit(&p, 64, 8, true, 5, 1272, 684);
    CHECK(b.h == 684 && b.grid_h == 13 * 104);
    /* tighter spacing: the window shrinks with it */
    struct launcher_prefs tight;
    launcher_prefs_read(&tight, NULL, 5, 84, 94, 8, 0);
    b = fit(&tight, 20, 3, true, 5, 1272, 684);
    CHECK(b.left_w == 5 * 84 + 16 && b.w == b.left_w + LAUNCHER_PINNED_W);
    CHECK(b.h == LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + 4 * 94 + LAUNCHER_BOTTOM);
    /* more columns allowed: wider and shorter */
    struct launcher_prefs wide;
    launcher_prefs_read(&wide, NULL, 8, 110, 104, 25, 0);
    b = fit(&wide, 20, 3, true, 5, 1272, 684);
    CHECK(b.columns == 8 && b.left_w == 8 * 110 + 50 &&
          b.grid_h == 3 * 104);
    /* a narrow screen: the Pinned column goes first, then columns */
    b = fit(&wide, 20, 3, true, 5, 1000, 684);
    CHECK(!b.pinned && b.columns == 8 && b.w == 930);
    b = fit(&wide, 20, 3, true, 5, 600, 684);
    CHECK(!b.pinned && b.columns == 5 && b.w <= 600);
    /* no apps at all: one row for the words, never 0 columns */
    b = fit(&p, 0, 0, true, 5, 1272, 684);
    CHECK(b.columns == 1 && b.grid_h == 104);
    /* the toolbar keeps its room: one tile, every button */
    b = fit(&p, 1, 0, false, 5, 1272, 684);
    CHECK(b.w == launcher_toolbar_min(5) && b.columns == 1);
    CHECK(launcher_toolbar_min(5) > launcher_toolbar_min(0));
    CHECK(launcher_toolbar_min(-3) == launcher_toolbar_min(0) &&
          launcher_toolbar_min(99) == launcher_toolbar_min(LAUNCHER_TOOL_COUNT));
    /* fewer buttons: a narrower minimum */
    CHECK(fit(&p, 1, 0, false, 1, 1272, 684).w < b.w);
    /* a hostile room (zero, negative): still a box of at least 1 x 1 */
    b = fit(&p, 20, 3, true, 5, 0, -7);
    CHECK(b.w == 1 && b.h == 1 && b.columns >= 1);
}

/* K1043: the person's most height. Off (0) changes nothing; a limit
 * cuts the box and the grid scrolls (grid_h still says what it wants);
 * never under one row in a stack; never past the room; hostile values
 * in the file pulled into range; part of Reset's "defaults". */
static void max_height(void)
{
    struct launcher_prefs p, off;
    launcher_prefs_default(&off);
    /* clamping: 0 and below are no limit; a limit is in its range */
    CHECK(launcher_clamp_max_height(0) == 0 && launcher_clamp_max_height(-1) == 0 &&
          launcher_clamp_max_height(INT64_MIN) == 0);
    CHECK(launcher_clamp_max_height(1) == LAUNCHER_MAX_HEIGHT_MIN &&
          launcher_clamp_max_height(259) == 260 && launcher_clamp_max_height(260) == 260 &&
          launcher_clamp_max_height(500) == 500 && launcher_clamp_max_height(4000) == 4000 &&
          launcher_clamp_max_height(4001) == 4000 &&
          launcher_clamp_max_height(INT64_MAX) == LAUNCHER_MAX_HEIGHT_MAX);
    CHECK(LAUNCHER_MAX_HEIGHT_MIN == LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + LAUNCHER_TITLE_H +
                                     LAUNCHER_ROW_MIN + LAUNCHER_BOTTOM);
    CHECK(LAUNCHER_MAX_HEIGHT_START >= LAUNCHER_MAX_HEIGHT_MIN &&
          LAUNCHER_MAX_HEIGHT_START <= LAUNCHER_MAX_HEIGHT_MAX);
    launcher_prefs_read(&p, NULL, 5, 110, 104, 25, INT64_MIN);
    CHECK(p.max_height == 0 && launcher_prefs_spacing_default(&p));
    launcher_prefs_read(&p, NULL, 5, 110, 104, 25, INT64_MAX);
    CHECK(p.max_height == 4000 && !launcher_prefs_spacing_default(&p));
    launcher_prefs_read(&p, NULL, 5, 110, 104, 25, 7);
    CHECK(p.max_height == 260);
    /* few apps: one row (238 px) fits under a 400-px limit - unchanged */
    launcher_prefs_read(&p, NULL, 5, 110, 104, 25, 400);
    struct launcher_box b = fit(&p, 3, 0, false, 5, 1272, 684),
                        u = fit(&off, 3, 0, false, 5, 1272, 684);
    CHECK(b.h == u.h && b.w == u.w && b.h == 238);
    /* many apps: cut to the limit, the same width, the grid scrolls */
    b = fit(&p, 64, 8, true, 5, 1272, 684);
    u = fit(&off, 64, 8, true, 5, 1272, 684);
    CHECK(b.h == 400 && u.h == 684 && b.w == u.w && b.columns == u.columns &&
          b.grid_h == 13 * 104);
    /* today's 20 tiles (562 px) under 400: cut */
    CHECK(fit(&p, 20, 3, true, 5, 1272, 684).h == 400);
    /* a limit above the room: the room still decides */
    launcher_prefs_read(&p, NULL, 5, 110, 104, 25, 3000);
    CHECK(fit(&p, 64, 8, true, 5, 1272, 684).h == 684);
    /* the least: one row in a stack, at any row spacing */
    launcher_prefs_read(&p, NULL, 5, 110, 92, 25, 260);
    CHECK(launcher_max_height_floor(&p) == 260 && fit(&p, 64, 8, true, 5, 1272, 684).h == 260);
    launcher_prefs_read(&p, NULL, 5, 110, 200, 25, 260);
    CHECK(launcher_max_height_floor(&p) == 64 + 62 + 34 + 200 + 8);
    CHECK(fit(&p, 64, 8, true, 5, 1272, 684).h == launcher_max_height_floor(&p));
    /* ... unless the screen has less room than that */
    CHECK(fit(&p, 64, 8, true, 5, 1272, 300).h == 300);
    /* the panel at each edge is a different room (the flyout code gives
     * it: under or over a top/bottom panel, beside a side one) - the
     * limit applies the same in each */
    static const int32_t rooms[][2] = { { 1272, 684 }, { 1272, 684 }, { 1180, 712 },
                                        { 1180, 712 } };
    launcher_prefs_read(&p, NULL, 5, 110, 104, 25, 330);
    for (size_t e = 0; e < sizeof rooms / sizeof rooms[0]; e++) {
        b = fit(&p, 40, 0, true, 5, rooms[e][0], rooms[e][1]);
        CHECK(b.h == 330 && b.w <= rooms[e][0]);
    }
}

/* Random inputs: the box is always inside the room, columns in range. */
static void random_values(void)
{
    srand(4242);
    for (int k = 0; k < 300000; k++) {
        struct launcher_prefs p;
        launcher_prefs_read(&p, NULL, rand() % 40 - 10, rand() % 400 - 50, rand() % 400 - 50,
                            rand() % 200 - 50, rand() % 3 == 0 ? 0 : rand() % 5000 - 500);
        struct launcher_fit_in in = { .top_tiles = rand() % 80 - 5, .stack_tiles = rand() % 20 - 2,
                                      .pinned = rand() % 2, .tools = rand() % 9 - 2,
                                      .room_w = rand() % 4000 - 100,
                                      .room_h = rand() % 3000 - 100 };
        struct launcher_box b;
        launcher_fit(&p, &in, &b);
        int32_t rw = in.room_w > 0 ? in.room_w : 1, rh = in.room_h > 0 ? in.room_h : 1;
        bool ok = b.columns >= 1 && b.columns <= p.columns && b.w >= 1 && b.w <= rw &&
                  b.h >= 1 && b.h <= rh && b.left_w <= b.w && (!b.pinned || in.pinned) &&
                  b.grid_h >= p.row &&
                  (p.max_height == 0 || b.h <= (p.max_height > launcher_max_height_floor(&p)
                                                    ? p.max_height
                                                    : launcher_max_height_floor(&p)));
        checks++;
        if (!ok) {
            failures++;
            printf("FAILED random %d: box %dx%d cols %d for room %dx%d\n", k, b.w, b.h,
                   b.columns, in.room_w, in.room_h);
            break;
        }
    }
}

int main(void)
{
    defaults();
    forgiving();
    safe_minimum();
    sizes();
    max_height();
    random_values();
    printf("launcher prefs: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}
