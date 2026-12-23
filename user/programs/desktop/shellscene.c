/*
 * shellscene.c - `desktop --selftest shell`: the Pantheon screen drawn
 * without a screen, as reference pictures (golden.h).
 *
 * A made-up session on a 1280 x 720 screen: a plain wallpaper, three
 * windows of the desktop's own (Notes active over Files, Music
 * minimized), the panel along the top, and then each of the panel's
 * drop-downs open in turn - Applications, the open apps, the calendar,
 * the power menu, the notifications, the network, the sound and the
 * tray - each a whole-screen picture. The clock is fixed (Wednesday 23
 * December 2026, 15:42), so the panel and the calendar draw the same
 * every time. What the machine has (Wi-Fi, a sound card, a battery) is
 * whatever the test machine has; the pictures are taken on QEMU.
 *
 * Why: the shell's look is about to change (PLAN.md, the shell's stages:
 * the theme, the items, the position); its pictures before and after
 * are compared side by side, and a change after that is seen at once.
 */
#include "desktop.h"
#include "golden.h"
#include "lib/time.h"
#include "calendar.h"

int desktop_unix_time(int64_t *out)
{
    if (desktop.fixed_time != 0) {
        *out = desktop.fixed_time;
        return 0;
    }
    return unix_time(out);
}

/* cal_now (user/lib/calendar.c) on desktop_unix_time's clock. */
bool desktop_cal_now(struct cal_date *today, int *minute_of_day, int64_t *seconds)
{
    int64_t now = 0;
    bool ok = desktop_unix_time(&now) == 0;
    if (!ok)
        now = 0;
    struct date_time dt;
    time_from_unix(now, &dt);
    if (today != NULL)
        *today = cal_date_make(dt.year, dt.month, dt.day);
    if (minute_of_day != NULL)
        *minute_of_day = dt.hour * 60 + dt.minute;
    if (seconds != NULL)
        *seconds = now;
    return ok;
}

/* A window of the desktop's own with a plain grey body. */
static void body_draw(struct window *w)
{
    gfx_clear(&w->shown, gfx_rgb(0xF4, 0xF4, 0xF4));
}
static void body_pointer(struct window *w, const struct input_event *e) { (void)w; (void)e; }
static void body_close(struct window *w) { (void)w; }
static const struct window_ops body_ops = { body_draw, body_pointer, body_pointer, body_close };

static struct window *scene_window(const char *title, const char *icon, int32_t x, int32_t y,
                                   int32_t w, int32_t h)
{
    struct window *win = window_new(NULL, title, w, h, WM_FLAG_RESIZABLE, icon);
    if (win == NULL)
        return NULL;
    struct gfx_rect c = window_content(win);
    if (gfx_surface_alloc(&win->shown, c.w, c.h) < 0)
        return NULL;
    win->ops = &body_ops;
    win->drawn = true;
    body_draw(win);
    if (window_show_new(win, 0) < 0)
        return NULL;
    struct gfx_rect f = win->frame;
    f.x = x;
    f.y = y;
    window_set_frame(win, f);
    win->restore = f;
    return win;
}

struct shot {
    const char *name;
    uint64_t expected, light;           /* the dark theme's, the light one's */
};
static const struct shot shots[] = {
    { "shell-panel", 0x60cdc466c8bc383cull, 0xe05cf96bd89accc1ull }, { "shell-launcher", 0x66bb0be90c939b9eull, 0x3e3c56ba9e3b7c40ull }, { "shell-windows", 0xa3dfb8d6b06231c5ull, 0xf5eee69d5c985ef9ull },
    { "shell-calendar", 0x6cf09bb4a341b94full, 0xf3015a4729602abeull }, { "shell-power", 0xe35b7661008919bdull, 0x6e6995f6dc131171ull }, { "shell-notify", 0x7a73a19bbccf3f3eull, 0x027f4fddf9404777ull },
    { "shell-network", 0x96f7adcaf7a3d94cull, 0xf063674f55f81b79ull }, { "shell-volume", 0xe64caba9e80f51e5ull, 0x1b3f8c1febfab82aull }, { "shell-tray", 0xb78b5c79f6565bb8ull, 0xd1e34c1663a386bdull },
};

static void open_for(const char *name)
{
    /* Each drop-down by its own entry point, anchored where the panel
     * puts it (the panel's own click: panel_open_part). */
    if (strcmp(name, "shell-launcher") == 0)
        panel_open_part("apps");
    else if (strcmp(name, "shell-windows") == 0)
        panel_open_part("windows");
    else if (strcmp(name, "shell-calendar") == 0)
        panel_open_part("clock");
    else if (strcmp(name, "shell-power") == 0)
        panel_open_part("power");
    else if (strcmp(name, "shell-notify") == 0)
        panel_open_part("bell");
    else if (strcmp(name, "shell-network") == 0)
        panel_open_part("network");
    else if (strcmp(name, "shell-volume") == 0)
        panel_open_part("volume");
    else if (strcmp(name, "shell-tray") == 0)
        panel_open_part("tray");
}

int shell_scene(void)
{
    desktop.width = 1280;
    desktop.height = 720;
    desktop.font = gfx_font_get(GFX_FONT_SANS, 13);
    desktop.font_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    desktop.font_small = gfx_font_get(GFX_FONT_SANS, 11);
    desktop.font_large = gfx_font_get(GFX_FONT_SANS, 20);
    desktop.font_huge = gfx_font_get(GFX_FONT_SANS, 28);
    system_choices_defaults(&desktop.choices);
    desktop.choices.dark = 1;
    shell_look_refresh();
    desktop.layout = LAYOUT_PANTHEON;
    desktop.work = gfx_rect_make(0, PANEL_HEIGHT, desktop.width, desktop.height - PANEL_HEIGHT);
    desktop.pointer_x = desktop.pointer_y = -100;      /* no cursor in sight */
    desktop.now = 10000;
    /* Wednesday 23 December 2026, 15:42:00 (UTC; the time zone is the
     * machine's). */
    desktop.fixed_time = 1798040520;
    desktop.uid = 1000;
    apps_catalog_init();                /* the launcher's apps, as at login */

    struct gfx_surface screen, wall;
    if (gfx_surface_alloc(&screen, desktop.width, desktop.height) < 0 ||
        gfx_surface_alloc(&wall, desktop.width, desktop.height) < 0) {
        printf("desktop shell scene: no memory for the screen\n");
        return 1;
    }
    gfx_fill_gradient(&wall, gfx_surface_rect(&wall), gfx_rgb(0x2A, 0x4E, 0x6E),
                      gfx_rgb(0x6A, 0x8A, 0x9E), GFX_VERTICAL);
    desktop.wallpaper = wall;

    struct window *music = scene_window("Music", "music", 520, 120, 560, 380);
    scene_window("Files", "files", 80, 90, 640, 420);
    scene_window("Notes", "notepad", 300, 200, 520, 340);
    if (music != NULL) {
        music->minimized = true;        /* (the desktop's own can't be, by hand) */
        winlist_changed(music, WM_CHANGE_MINIMIZED);
    }

    int failures = 0;
    for (int light = 0; light <= 1; light++) {
        desktop.choices.dark = !light;
        shell_look_refresh();
        for (size_t i = 0; i < sizeof shots / sizeof shots[0]; i++) {
            popup_close();
            open_for(shots[i].name);
            gfx_reset_clip(&screen);
            compose_scene(&screen);
            char name[48];
            snprintf(name, sizeof name, "%s%s", shots[i].name, light ? "-light" : "");
            if (golden_check("desktop", name, &screen,
                             light ? shots[i].light : shots[i].expected) < 0)
                failures++;
        }
    }
    /* Shell stage 2: the items rearranged - the clock at the end, the
     * bell and the sound hidden, the open apps in the centre - in the
     * dark theme, with the launcher and the calendar opening under
     * where their items now are. */
    struct panel_items moved;
    panel_items_read(&moved, "apps", "windows", "tray keyboard network power battery clock desktop",
                     "bell volume");
    panel_items_use(&moved);
    desktop.choices.dark = 1;
    shell_look_refresh();
    static const struct { const char *name, *part; uint64_t expected; } items_shots[] = {
        { "shell-items", NULL, 0xcac2f00b7db722d8ull },
        { "shell-items-calendar", "clock", 0x1f1674b2c2ed2363ull },
        { "shell-items-windows", "windows", 0x391ebe9ae3eb6cd0ull },
    };
    for (size_t i = 0; i < sizeof items_shots / sizeof items_shots[0]; i++) {
        popup_close();
        if (items_shots[i].part != NULL)
            panel_open_part(items_shots[i].part);
        gfx_reset_clip(&screen);
        compose_scene(&screen);
        if (golden_check("desktop", items_shots[i].name, &screen, items_shots[i].expected) < 0)
            failures++;
    }
    /* Shell stage 3: the panel's shape - each edge, a thick and a wide
     * panel, the gap at 0, and an auto-hiding one hidden - with the
     * usual items, and the drop-downs opening beside it. */
    struct panel_items usual;
    panel_items_default(&usual);
    panel_items_use(&usual);
    static const struct {
        const char *name, *part, *edge;
        int32_t size;
        bool autohide;
        int32_t gap;
        uint64_t expected;
    } shape_shots[] = {
        { "shell-bottom", "apps", "bottom", 28, false, 4, 0x98fb228f3cc1e503ull },
        { "shell-left", "apps", "left", 56, false, 4, 0x32e2af484c24720dull },
        { "shell-left-calendar", "clock", "left", 56, false, 4, 0x2d7163682b60bdc1ull },
        { "shell-right", "windows", "right", 56, false, 4, 0xf8ac4114192534f4ull },
        { "shell-right-wide", "windows", "right", 200, false, 4, 0xc0ae7f5620f5a223ull },
        { "shell-top-thick", "power", "top", 48, false, 4, 0x72494bdf07dd5209ull },
        { "shell-gap0", "apps", "top", 28, false, 0, 0xf6dc916fbe07aa22ull },
        { "shell-autohide", NULL, "top", 28, true, 4, 0x4744ba7c5cbed732ull },
    };
    for (size_t i = 0; i < sizeof shape_shots / sizeof shape_shots[0]; i++) {
        popup_close();
        struct panel_shape sh;
        bool side = strcmp(shape_shots[i].edge, "left") == 0 ||
                    strcmp(shape_shots[i].edge, "right") == 0;
        panel_shape_read(&sh, shape_shots[i].edge, side ? 28 : shape_shots[i].size,
                         side ? shape_shots[i].size : 56, true, shape_shots[i].autohide,
                         shape_shots[i].gap);
        panel_shape_use(&sh);
        desktop.work = panel_work_area();
        if (shape_shots[i].part != NULL)
            panel_open_part(shape_shots[i].part);
        gfx_reset_clip(&screen);
        compose_scene(&screen);
        if (golden_check("desktop", shape_shots[i].name, &screen, shape_shots[i].expected) < 0)
            failures++;
    }
    popup_close();
    printf("desktop shell scene: %s\n", failures == 0 ? "all pictures as expected" : "FAILED");
    return failures > 100 ? 100 : failures;
}
