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
    uint64_t expected;
};
static const struct shot shots[] = {
    { "shell-panel", 0x60cdc466c8bc383cull }, { "shell-launcher", 0x66bb0be90c939b9eull }, { "shell-windows", 0xa3dfb8d6b06231c5ull },
    { "shell-calendar", 0x44fa4ad8dc307bbaull }, { "shell-power", 0xe35b7661008919bdull }, { "shell-notify", 0x7a73a19bbccf3f3eull },
    { "shell-network", 0x96f7adcaf7a3d94cull }, { "shell-volume", 0xe64caba9e80f51e5ull }, { "shell-tray", 0xb78b5c79f6565bb8ull },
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
    for (size_t i = 0; i < sizeof shots / sizeof shots[0]; i++) {
        popup_close();
        open_for(shots[i].name);
        gfx_reset_clip(&screen);
        compose_scene(&screen);
        if (golden_check("desktop", shots[i].name, &screen, shots[i].expected) < 0)
            failures++;
    }
    popup_close();
    printf("desktop shell scene: %s\n", failures == 0 ? "all pictures as expected" : "FAILED");
    return failures > 100 ? 100 : failures;
}
