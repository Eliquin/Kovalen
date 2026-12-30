/*
 * launcherscene.c - the Applications launcher's settings checked without
 * a screen (K1030-K1033; part of `desktop --selftest shell`, shellscene.c
 * calls it with a scratch settings folder):
 *
 *   - each toolbar button hidden alone and shown again, taken while the
 *     launcher is open (live, as the desktop's two-second settings read
 *     does it);
 *   - every button hidden: none drawn while the panel shows its power
 *     menu; with that hidden too, Lock and Power stay (the safe minimum);
 *   - hostile values in the settings file, pulled into range, the window
 *     still on the screen;
 *   - the window's size following the grid: few apps (narrow, one row),
 *     today's catalog (snug, no band below), many apps (as tall as the
 *     room, then the grid scrolls by the wheel), tighter spacing (smaller);
 *   - the panel at each edge: the window on the screen and off the panel;
 *   - (K1043) the person's most height: few apps unchanged, many apps
 *     cut to it and scrolled by the wheel and the arrows, a stack still
 *     showing a row at the least height, hostile values pulled into
 *     range, the panel at each edge, live while open;
 *   - reference pictures of a launcher with two buttons hidden and
 *     tighter spacing, and of a short launcher scrolled, in the dark,
 *     light and high-contrast looks.
 *
 * The default look is shellscene.c's own pictures (shell-launcher and the
 * edges); this file only adds pictures of settings a person changed.
 */
#include "desktop.h"
#include "golden.h"
#include "launcher_prefs.h"

#define LCHECK(condition, ...) do {                                             \
        if (!(condition)) {                                                     \
            printf("desktop shell scene: launcher: " __VA_ARGS__);              \
            printf("\n");                                                       \
            failures++;                                                         \
        }                                                                       \
    } while (0)

static int failures;

/* Add `word` to the words in `out` (a space between). */
static void add_word(char *out, size_t size, const char *word)
{
    size_t n = strlen(out);
    snprintf(out + n, size - n, "%s%s", n > 0 ? " " : "", word);
}

/* Write [launcher]'s keys (NULL / -1: removed, the default) and tell the
 * desktop, as its settings read does when the file changed. */
static void set_prefs(const char *hidden, int64_t columns, int64_t column, int64_t row,
                      int64_t margin)
{
    struct settings *s = desktop.settings;
    if (hidden != NULL)
        LCHECK(settings_set_string(s, "launcher", "hidden_shortcuts", hidden) == 0, "set hidden");
    else
        settings_remove(s, "launcher", "hidden_shortcuts");
    static const char *const keys[4] = { "columns", "column_spacing", "row_spacing", "margin" };
    int64_t v[4] = { columns, column, row, margin };
    for (int i = 0; i < 4; i++) {
        if (v[i] == -1)
            settings_remove(s, "launcher", keys[i]);
        else
            LCHECK(settings_set_int(s, "launcher", keys[i], v[i]) == 0, "set %s", keys[i]);
    }
    launcher_settings_changed();
}

/* (K1043) [launcher] max_height (-1: removed, the default: no limit). */
static void set_max_height(int64_t v)
{
    if (v == -1)
        settings_remove(desktop.settings, "launcher", "max_height");
    else
        LCHECK(settings_set_int(desktop.settings, "launcher", "max_height", v) == 0,
               "set max_height");
    launcher_settings_changed();
}

static void open_launcher(void)
{
    popup_close();
    panel_open_part("apps");
    LCHECK(popup.kind == POPUP_LAUNCHER, "it opens");
}

/* The buttons drawn, as their names ("home search ..."). */
static void tools_now(char *out, size_t size)
{
    int t[LAUNCHER_TOOL_COUNT];
    int n = launcher_shown_tools(t, LAUNCHER_TOOL_COUNT);
    out[0] = '\0';
    for (int i = 0; i < n; i++) {
        add_word(out, size, launcher_tool_info(t[i])->name);
    }
}

static void tools_are(const char *want, const char *why)
{
    char got[96];
    tools_now(got, sizeof got);
    LCHECK(strcmp(got, want) == 0, "%s: buttons \"%s\", expected \"%s\"", why, got, want);
}

static bool on_screen(struct gfx_rect r)
{
    return r.x >= 0 && r.y >= 0 && r.w > 0 && r.h > 0 && r.x + r.w <= desktop.width &&
           r.y + r.h <= desktop.height;
}

/* The tiles the top of the launcher holds now (stacks, the apps in none). */
static int top_tiles(void)
{
    int n = app_stack_count;
    for (int i = 0; i < app_count; i++)
        if (stack_of(i) < 0)
            n++;
    return n;
}

static void buttons(void)
{
    set_prefs(NULL, -1, -1, -1, -1);
    open_launcher();
    tools_are("home search settings lock power", "by default");
    /* each alone, live: the launcher stays open and redraws */
    for (int t = 0; t < LAUNCHER_TOOL_COUNT; t++) {
        const char *name = launcher_tool_info(t)->name;
        set_prefs(name, -1, -1, -1, -1);
        LCHECK(popup.kind == POPUP_LAUNCHER, "still open after hiding %s", name);
        char want[96] = "";
        for (int o = 0; o < LAUNCHER_TOOL_COUNT; o++)
            if (o != t) {
                add_word(want, sizeof want, launcher_tool_info(o)->name);
            }
        tools_are(want, name);
        set_prefs("", -1, -1, -1, -1);
        tools_are("home search settings lock power", "shown again");
    }
    /* all hidden: none while the panel has its power menu ... */
    int32_t full_w = popup.rect.w;
    set_prefs("home search settings lock power", -1, -1, -1, -1);
    tools_are("", "all hidden, the panel's power menu shown");
    LCHECK(popup.rect.w <= full_w, "fewer buttons never widen it");
    /* ... and Lock and Power kept when the panel's power menu is hidden */
    struct panel_items items;
    panel_items_default(&items);
    LCHECK(panel_items_set_hidden(&items, PANEL_ITEM_POWER, true) == 0, "hide the power item");
    panel_items_use(&items);
    launcher_settings_changed();
    tools_are("lock power", "all hidden, no power menu on the panel");
    /* (and a fresh open the same) */
    open_launcher();
    tools_are("lock power", "opened again");
    panel_items_default(&items);
    panel_items_use(&items);
    launcher_settings_changed();
    tools_are("", "the panel's power menu back");
    set_prefs(NULL, -1, -1, -1, -1);
    popup_close();
}

/* Hand-edited values: pulled into range; the launcher on the screen. */
static void hostile(void)
{
    static const struct { int64_t columns, column, row, margin; } bad[] = {
        { -40, -7, 99999, -1 },
        { 1000000, 1000000, -1000000, 1000000 },
        { INT64_MAX, INT64_MIN, 0, 61 },
        { 0, 79, 91, 0 },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        set_prefs("power,,  junk\tlock lock", bad[i].columns, bad[i].column, bad[i].row,
                  bad[i].margin);
        open_launcher();
        int c, vis, total, scroll;
        launcher_grid_facts(&c, &vis, &total, &scroll);
        LCHECK(c >= LAUNCHER_COLUMNS_MIN && c <= LAUNCHER_COLUMNS_MAX,
               "hostile set %zu: %d columns", i, c);
        LCHECK(on_screen(popup.rect), "hostile set %zu: off the screen (%d,%d %dx%d)", i,
               popup.rect.x, popup.rect.y, popup.rect.w, popup.rect.h);
        LCHECK(vis >= 1, "hostile set %zu: no row shown", i);
        tools_are("home search settings", "hostile names");
    }
    /* words where numbers go: the defaults */
    LCHECK(settings_set_string(desktop.settings, "launcher", "columns", "banana") == 0 &&
           settings_set_string(desktop.settings, "launcher", "row_spacing", "12px") == 0,
           "set words");
    settings_remove(desktop.settings, "launcher", "column_spacing");
    settings_remove(desktop.settings, "launcher", "margin");
    settings_remove(desktop.settings, "launcher", "hidden_shortcuts");
    launcher_settings_changed();
    open_launcher();
    int c, vis, total, scroll;
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(c == LAUNCHER_COLUMNS_DEFAULT || c == top_tiles(), "words: %d columns", c);
    set_prefs(NULL, -1, -1, -1, -1);
    popup_close();
}

/* K1035: an app dragged near the grid's bottom edge scrolls it by itself,
 * a row at a time at a bounded speed, to the last row and no further; in
 * the middle it doesn't; near the top it scrolls back; the wheel works
 * mid-drag; let go over the search row, nothing changes. The launcher is
 * open with many apps (more rows than shown). */
static void edge_scroll(void)
{
    uint64_t was_now = desktop.now;
    int c, vis, total, scroll;
    struct input_event wheel = { .type = INPUT_EVENT_POINTER, .x = popup.rect.x + 100,
                                 .y = popup.rect.y + 300, .wheel = 100 };
    popup.pointer(&wheel);              /* to the top */
    launcher_grid_facts(&c, &vis, &total, &scroll);
    struct gfx_rect box = { 0 };
    for (int i = 0; i < c * vis && box.w == 0; i++)
        box = launcher_tile_box(i);
    LCHECK(scroll == 0 && box.w > 0 && vis < total, "edge scroll: an app tile to drag");
    if (box.w == 0)
        return;
    int stacks = app_stack_count;
    int32_t x = box.x + box.w / 2, y = box.y + box.h / 2;
    struct input_event e = { .type = INPUT_EVENT_POINTER, .x = x, .y = y,
                             .buttons = BUTTON_LEFT, .changed = BUTTON_LEFT };
    popup.pointer(&e);                  /* press */
    e.changed = 0;
    e.y = y + 12;
    popup.pointer(&e);                  /* past the drag threshold */
    desktop.now = 1000000;
    LCHECK(launcher_tick() == UINT64_MAX, "edge scroll: nothing in the middle");
    e.y = popup.rect.y + popup.rect.h - 9;      /* the very bottom edge */
    popup.pointer(&e);
    uint64_t first = launcher_tick();
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == 0 && first > 0 && first < 450,
           "edge scroll: a moment before the first row (%llu ms), none yet (%d)",
           (unsigned long long)first, scroll);
    desktop.now += first;
    (void)launcher_tick();
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == 1, "edge scroll: one row when due: %d", scroll);
    (void)launcher_tick();
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == 1, "edge scroll: never two rows at one time: %d", scroll);
    /* late passes never make up rows: one per pass at most, then stop */
    int passes = 0, last = scroll;
    bool bounded = true;
    while (passes++ < 4 * total) {
        desktop.now += 5000;
        uint64_t next = launcher_tick();
        launcher_grid_facts(&c, &vis, &total, &scroll);
        bounded &= scroll - last <= 1;
        last = scroll;
        if (next == UINT64_MAX)
            break;
    }
    LCHECK(bounded && scroll == total - vis, "edge scroll: a row a pass, to the end: %d of %d",
           scroll, total - vis);
    desktop.now += 5000;
    LCHECK(launcher_tick() == UINT64_MAX, "edge scroll: stops at the end");
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == total - vis, "edge scroll: no further than the end: %d", scroll);
    /* near the top: back up, to the first row */
    struct gfx_rect top_box = { 0 };
    for (int i = scroll * c; i < (scroll + 1) * c && top_box.w == 0; i++)
        top_box = launcher_tile_box(i);
    LCHECK(top_box.w > 0, "edge scroll: a tile in the first row shown");
    e.y = top_box.y + 2;
    popup.pointer(&e);
    for (passes = 0; passes < 4 * total; passes++) {
        desktop.now += 5000;
        if (launcher_tick() == UINT64_MAX)
            break;
    }
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == 0, "edge scroll: near the top, back to the first row: %d", scroll);
    /* the wheel works mid-drag */
    e.y = y;
    popup.pointer(&e);
    struct input_event w2 = e;
    w2.wheel = -1;
    popup.pointer(&w2);
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == 3, "edge scroll: the wheel mid-drag: %d", scroll);
    /* let go over the search row: no stack made, the drag over */
    e.y = popup.rect.y + LAUNCHER_HEADER_H + 10;
    popup.pointer(&e);
    e.buttons = 0;
    e.changed = BUTTON_LEFT;
    popup.pointer(&e);
    desktop.now += 5000;
    LCHECK(app_stack_count == stacks && launcher_tick() == UINT64_MAX,
           "edge scroll: let go over the search row, nothing changed");
    desktop.now = was_now;
}

/* The size follows the grid. */
static void sizes(void)
{
    int real_count = app_count;
    set_prefs(NULL, -1, -1, -1, -1);
    /* today's catalog: snug, every row shown, no band below */
    open_launcher();
    int c, vis, total, scroll;
    launcher_grid_facts(&c, &vis, &total, &scroll);
    int tiles = top_tiles();
    int want_c = tiles < LAUNCHER_COLUMNS_DEFAULT ? tiles : LAUNCHER_COLUMNS_DEFAULT;
    int rows = (tiles + want_c - 1) / want_c;
    int32_t want_h = LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + rows * LAUNCHER_ROW_DEFAULT +
                     LAUNCHER_BOTTOM;
    if (want_h > panel_flyout_room())
        want_h = panel_flyout_room();
    LCHECK(c == want_c && popup.rect.h == want_h,
           "the catalog (%d tiles): %d columns, %d px tall, expected %d and %d", tiles, c,
           popup.rect.h, want_c, want_h);
    LCHECK(want_h < panel_flyout_room() ? vis == total : vis < total,
           "the catalog: %d of %d rows shown", vis, total);
    int32_t default_w = popup.rect.w, default_h = popup.rect.h;
    /* tighter spacing: smaller both ways */
    set_prefs(NULL, -1, 84, 94, 6);
    LCHECK(popup.rect.w < default_w && popup.rect.h <= default_h,
           "tighter spacing: %dx%d, not smaller than %dx%d", popup.rect.w, popup.rect.h,
           default_w, default_h);
    set_prefs(NULL, -1, -1, -1, -1);
    LCHECK(popup.rect.w == default_w && popup.rect.h == default_h, "back to the defaults");
    /* (K1043) the least height, in a stack (its title row too): still a
     * whole row of its apps. Enter with nothing chosen opens the first
     * tile, and stacks come first. */
    set_max_height(LAUNCHER_MAX_HEIGHT_MIN);
    open_launcher();
    LCHECK(popup.rect.h == LAUNCHER_MAX_HEIGHT_MIN + LAUNCHER_ROW_DEFAULT - LAUNCHER_ROW_MIN,
           "the least height: %d px", popup.rect.h);
    LCHECK(app_stack_count > 0, "a stack in today's catalog");
    struct input_event enter = { .type = INPUT_EVENT_KEY, .key = KEY_ENTER,
                                 .action = KEY_ACTION_PRESS };
    popup.key(&enter);
    LCHECK(popup.kind == POPUP_LAUNCHER, "a stack opens");
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(vis >= 1, "the least height in a stack: %d rows shown", vis);
    set_max_height(-1);
    popup_close();

    /* few apps: three, no stack (its apps aren't among them) - one row,
     * three columns, as wide as the toolbar needs at least */
    app_count = 3;
    stacks_forget();
    stacks_load();
    open_launcher();
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(app_stack_count == 0, "no stack among three apps");
    struct gfx_rect r = popup.rect;
    int32_t left = 3 * LAUNCHER_COLUMN_DEFAULT + 2 * LAUNCHER_MARGIN_DEFAULT;
    LCHECK(c == 3 && total == 1 && vis == 1, "three apps: %d columns, %d rows", c, total);
    LCHECK(r.h == LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + LAUNCHER_ROW_DEFAULT +
                  LAUNCHER_BOTTOM, "three apps: %d px tall", r.h);
    LCHECK(r.w == left + LAUNCHER_PINNED_W, "three apps: %d px wide, expected %d", r.w,
           left + LAUNCHER_PINNED_W);
    /* (K1043) a limit above what they need changes nothing */
    set_max_height(400);
    LCHECK(popup.rect.h == r.h && popup.rect.w == r.w, "three apps, max height 400: %dx%d",
           popup.rect.w, popup.rect.h);
    set_max_height(-1);

    /* many apps: the catalog filled to its limit with copies */
    for (int i = 3; i < APPS_CATALOG_MAX; i++)
        apps[i] = apps[i % 3];
    app_count = APPS_CATALOG_MAX;
    stacks_forget();
    stacks_load();
    open_launcher();
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(popup.rect.h == panel_flyout_room(), "many apps: %d px tall, the room is %d",
           popup.rect.h, panel_flyout_room());
    LCHECK(c == LAUNCHER_COLUMNS_DEFAULT && vis < total && scroll == 0,
           "many apps: %d columns, %d of %d rows", c, vis, total);
    /* the wheel scrolls the grid, and stops at the last row */
    struct input_event wheel = { .type = INPUT_EVENT_POINTER, .x = popup.rect.x + 100,
                                 .y = popup.rect.y + 300, .wheel = -1 };
    popup.pointer(&wheel);
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == 3, "the wheel scrolls three rows: %d", scroll);
    for (int i = 0; i < 20; i++)
        popup.pointer(&wheel);
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == total - vis, "the wheel stops at the end: %d of %d", scroll, total - vis);
    /* the keys bring the chosen tile into sight */
    wheel.wheel = 100;
    popup.pointer(&wheel);
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == 0, "back at the top: %d", scroll);
    struct input_event down = { .type = INPUT_EVENT_KEY, .key = KEY_DOWN,
                                .action = KEY_ACTION_PRESS };
    for (int i = 0; i < vis + 2; i++)
        popup.key(&down);
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll >= 2, "the arrows scroll the grid: %d", scroll);
    edge_scroll();

    /* (K1043) a most height: taken live while open, cut to it, the
     * same width, the wheel and the arrows scroll the rest */
    int32_t full_w = popup.rect.w;
    set_max_height(330);
    LCHECK(popup.kind == POPUP_LAUNCHER && popup.rect.h == 330 && popup.rect.w == full_w,
           "max height 330: %dx%d (was %d wide)", popup.rect.w, popup.rect.h, full_w);
    LCHECK(on_screen(popup.rect), "max height 330: off the screen");
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(vis == 1 && total > vis, "max height 330: %d of %d rows", vis, total);
    wheel.y = popup.rect.y + 200;
    wheel.wheel = -1;
    popup.pointer(&wheel);
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == 3, "max height 330: the wheel scrolls three rows: %d", scroll);
    for (int i = 0; i < 100; i++)
        popup.pointer(&wheel);
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll == total - vis, "max height 330: the wheel stops at the end: %d of %d",
           scroll, total - vis);
    open_launcher();
    for (int i = 0; i < 3; i++)
        popup.key(&down);
    launcher_grid_facts(&c, &vis, &total, &scroll);
    LCHECK(scroll >= 2 && popup.rect.h == 330, "max height 330: the arrows scroll: %d",
           scroll);
    /* hostile values: pulled into range, a row always shown */
    static const struct { int64_t v; int32_t want; } odd[] = {
        { -5, 0 }, { INT64_MIN, 0 }, { 7, -1 }, { INT64_MAX, 0 }, { 99999, 0 },
    };
    for (size_t i = 0; i < sizeof odd / sizeof odd[0]; i++) {
        set_max_height(odd[i].v);
        open_launcher();
        launcher_grid_facts(&c, &vis, &total, &scroll);
        int32_t want = odd[i].want == 0 ? panel_flyout_room()
                     : LAUNCHER_HEADER_H + LAUNCHER_SEARCH_ROW + LAUNCHER_TITLE_H +
                       LAUNCHER_ROW_DEFAULT + LAUNCHER_BOTTOM;
        LCHECK(popup.rect.h == want && vis >= 1 && on_screen(popup.rect),
               "max height %lld: %d px tall, %d rows shown (expected %d px)",
               (long long)odd[i].v, popup.rect.h, vis, want);
    }
    set_max_height(-1);
    open_launcher();
    LCHECK(popup.rect.h == panel_flyout_room(), "no limit again: %d px", popup.rect.h);

    /* the panel at each edge: on the screen, off the panel, with the
     * defaults and with tight spacing */
    static const char *const edges[] = { "bottom", "left", "right", "top" };
    for (int tight = 0; tight < 3; tight++) {
        if (tight == 1)
            set_prefs("search", 8, 80, 92, 0);
        if (tight == 2) {
            set_prefs(NULL, -1, -1, -1, -1);
            set_max_height(300);        /* (K1043) a short one at each edge */
        }
        for (size_t e = 0; e < sizeof edges / sizeof edges[0]; e++) {
            struct panel_shape sh;
            panel_shape_read(&sh, edges[e], 28, 56, true, false, 4);
            panel_shape_use(&sh);
            desktop.work = panel_work_area();
            open_launcher();
            struct gfx_rect p = popup.rect, bar = panel_rect();
            LCHECK(on_screen(p), "%s edge%s: off the screen (%d,%d %dx%d)", edges[e],
                   tight ? ", tight" : "", p.x, p.y, p.w, p.h);
            LCHECK(gfx_rect_empty(gfx_rect_intersect(p, bar)),
                   "%s edge%s: over the panel", edges[e], tight ? ", tight" : "");
            if (tight == 2) {
                int32_t want = panel_flyout_room() < 300 ? panel_flyout_room() : 300;
                LCHECK(p.h == want, "%s edge, max height 300: %d px tall", edges[e], p.h);
            }
        }
    }
    set_prefs(NULL, -1, -1, -1, -1);
    set_max_height(-1);
    popup_close();
    app_count = real_count;
    apps_catalog_init();                /* the copies go */
    stacks_load();
}

/* Two buttons hidden and tighter spacing, in each look. */
static void pictures(struct gfx_surface *screen)
{
    static const uint64_t want[3] = {
        0xceea768e3e8e3badull, 0x10042d62bc63c406ull, 0x2346fa1cef355112ull,
    };
    static const char *const names[3] = {
        "shell-launcher-tight", "shell-launcher-tight-light", "shell-launcher-tight-contrast",
    };
    set_prefs("search settings", 6, 90, 96, 12);
    for (int l = 0; l < 3; l++) {
        desktop.choices.dark = l != 1;
        desktop.choices.high_contrast = l == 2;
        shell_look_refresh();
        open_launcher();
        gfx_reset_clip(screen);
        compose_scene(screen);
        if (golden_check("desktop", names[l], screen, want[l]) < 0)
            failures++;
    }
    /* (K1043) a short launcher: today's catalog under a 300-pixel
     * limit, scrolled down by the wheel (the thumb shows where) */
    static const uint64_t short_want[3] = {
        0xfac47686e6b95fdaull, 0x0b1d58023858183cull, 0xe1ec98a899990e8dull,
    };
    static const char *const short_names[3] = {
        "shell-launcher-short", "shell-launcher-short-light", "shell-launcher-short-contrast",
    };
    set_prefs(NULL, -1, -1, -1, -1);
    set_max_height(300);
    for (int l = 0; l < 3; l++) {
        desktop.choices.dark = l != 1;
        desktop.choices.high_contrast = l == 2;
        shell_look_refresh();
        open_launcher();
        struct input_event wheel = { .type = INPUT_EVENT_POINTER, .x = popup.rect.x + 100,
                                     .y = popup.rect.y + 200, .wheel = -1 };
        popup.pointer(&wheel);
        int c, vis, total, scroll;
        launcher_grid_facts(&c, &vis, &total, &scroll);
        LCHECK(popup.rect.h == 300 && scroll > 0, "the short picture: %d px, scrolled %d",
               popup.rect.h, scroll);
        gfx_reset_clip(screen);
        compose_scene(screen);
        if (golden_check("desktop", short_names[l], screen, short_want[l]) < 0)
            failures++;
    }
    set_max_height(-1);
    desktop.choices.dark = 1;
    desktop.choices.high_contrast = 0;
    shell_look_refresh();
    set_prefs(NULL, -1, -1, -1, -1);
    popup_close();
}

int launcher_scene(struct gfx_surface *screen, const char *folder)
{
    failures = 0;
    struct settings *saved = desktop.settings;
    struct gfx_rect saved_work = desktop.work;
    desktop.settings = settings_open_in(folder, "desktop");
    LCHECK(desktop.settings != NULL, "a settings file in %s", folder);
    if (desktop.settings != NULL) {
        stacks_forget();                /* this file's (none: the defaults) */
        stacks_load();
        buttons();
        hostile();
        pictures(screen);
        sizes();
        settings_close(desktop.settings);
    }
    desktop.settings = saved;
    struct panel_shape top;
    panel_shape_read(&top, "top", 28, 56, true, false, 4);
    panel_shape_use(&top);
    desktop.work = saved_work;
    stacks_forget();
    stacks_load();
    popup_close();
    return failures;
}
