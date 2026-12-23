/*
 * shellscene.c - `desktop --selftest shell`: the Pantheon screen drawn
 * without a screen, as reference pictures (golden.h).
 *
 * A made-up session on a 1280 x 720 screen: a plain wallpaper, three
 * windows of the desktop's own (Notes active over Files, Music
 * minimized), the panel along the top, and then each of the panel's
 * drop-downs open in turn - Applications, the open apps, the calendar,
 * the power menu, the notifications, the network, the sound and the
 * tray - each a whole-screen picture, in the dark theme, the light one
 * and high contrast (TK9). The clock is fixed (Wednesday 23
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
#include "kui/kui.h"
#include "kui/internal.h"       /* the runner's side of Kovalen Look, by hand */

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
    uint64_t contrast;                  /* high contrast's (TK9)             */
};
static const struct shot shots[] = {
    { "shell-panel", 0x60cdc466c8bc383cull, 0xe05cf96bd89accc1ull, 0xbe27f250911698dfull }, { "shell-launcher", 0x66bb0be90c939b9eull, 0x3e3c56ba9e3b7c40ull, 0x8d1ed77781033869ull }, { "shell-windows", 0xa3dfb8d6b06231c5ull, 0xf5eee69d5c985ef9ull, 0x9c4a77d19f942285ull },
    { "shell-calendar", 0x6cf09bb4a341b94full, 0xf3015a4729602abeull, 0x19af1cd6eb5777ffull }, { "shell-power", 0xe35b7661008919bdull, 0x6e6995f6dc131171ull, 0x66fa9501b0ffc025ull }, { "shell-notify", 0x7a73a19bbccf3f3eull, 0x027f4fddf9404777ull, 0x566c3034d5d000caull },
    { "shell-network", 0x96f7adcaf7a3d94cull, 0xf063674f55f81b79ull, 0x6d26a4a2bff10bc0ull }, { "shell-volume", 0xe64caba9e80f51e5ull, 0x1b3f8c1febfab82aull, 0x4136a27da31f14e7ull }, { "shell-tray", 0xb78b5c79f6565bb8ull, 0xd1e34c1663a386bdull, 0xf44c46de7ca7ad81ull },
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

/* ------------------------------------------- Kovalen Look (K570) -- */

/* A stand-in app for the look's pictures: a real kui menu bar and menu
 * (as Notepad's), in a window of the desktop's own, with the kui
 * runner's part of the protocol done by hand (what WM_EV_MENUBAR and
 * WM_EV_MENU_OPEN do in run/kovalen.c). So the pictures show the real
 * thing: the bar gone from the window, its titles in the panel, and the
 * app's own menu hanging from the window's top under its title. */
enum { LOOK_MSG_TITLE = 1, LOOK_MSG_CLOSE, LOOK_MSG_ITEM };
struct look_app { int titles; int open; uint32_t generation; };

static const char *const look_short[] = { "&File", "&Edit", "F&ormat", "&View", "&Help" };
/* (long enough that ten overflow even with the middle of the panel free) */
static const char *const look_long[] = { "&File and folders", "&Edit and select",
                                         "&Selection tools", "&View options", "&Navigate to",
                                         "&Refactor code", "&Build project", "R&un and debug",
                                         "&Terminal panes", "&Help and feedback" };

static const char *look_title(const struct look_app *a, int i)
{
    return a->titles == 5 ? look_short[i] : look_long[i];
}

static kui_id look_title_id(int i)
{
    kui_id page = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("page"));
    return kui_child_id(kui_child_id(page, kui_key("bar")), kui_key_n("t", (uint64_t)i));
}

static void look_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct look_app *a = state;
    kui_column(ui, KUI_KEY("page"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        if (a->titles > 0) {            /* none: an app without a menu bar */
            kui_menubar(ui, KUI_KEY("bar")) {
                for (int i = 0; i < a->titles; i++)
                    kui_menu_title(ui, look_title(a, i), .key = kui_key_n("t", (uint64_t)i),
                                   .checked = a->open == i, .msg = LOOK_MSG_TITLE);
            }
        }
        kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW,
                   .pad = KUI_EDGES(16), .gap = 6, .background = KUI_TOKEN(KUI_C_FIELD)) {
            kui_text(ui, "Shopping, Saturday", KUI_KEY("l1"));
            kui_text(ui, "- bread, butter, two lemons", KUI_KEY("l2"));
            kui_text(ui, "- the long cable for the printer", KUI_KEY("l3"));
        }
    }
    if (a->open >= 0)
        kui_menu(ui, .key = kui_key_n("menu", a->generation), .anchor = look_title_id(a->open),
                 .msg = LOOK_MSG_CLOSE, .name = "menu") {
            kui_menu_item(ui, "&New", KUI_KEY_N("i", 0), .detail = "Ctrl+N",
                          .msg = LOOK_MSG_ITEM);
            kui_menu_item(ui, "&Open\xE2\x80\xA6", KUI_KEY_N("i", 1), .detail = "Ctrl+O",
                          .msg = LOOK_MSG_ITEM);
            kui_menu_item(ui, "&Save", KUI_KEY_N("i", 2), .detail = "Ctrl+S",
                          .msg = LOOK_MSG_ITEM);
            kui_menu_separator(ui);
            kui_menu_item(ui, "E&xit", KUI_KEY_N("i", 3), .detail = "Ctrl+Q",
                          .msg = LOOK_MSG_ITEM);
        }
}

static void look_update_app(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app;
    (void)user;
    struct look_app *a = state;
    if (m->msg == LOOK_MSG_TITLE) {
        for (int i = 0; i < a->titles; i++)
            if (m->element == look_title_id(i))
                a->open = m->value != 0 ? i : -1;
        a->generation++;
    } else {
        a->open = -1;
    }
}

/* The look's window: the stand-in drawn into it at its contents' size. */
static void look_paint(struct window *w, kui_app *app)
{
    struct gfx_rect c = window_content(w);
    if (w->shown.width != c.w || w->shown.height != c.h) {
        gfx_surface_free(&w->shown);
        if (gfx_surface_alloc(&w->shown, c.w, c.h) < 0)
            return;
    }
    /* the runner's part: the panel's places, as WM_EV_MENUBAR gives them */
    kui__app_menubar_host(app, 0, w->look_sent, w->look_x, w->look_top);
    (void)kui_app_frame(app, c.w, c.h);
    kui_paint(kui_app_ui(app), &w->shown, true);
}

/* Publish the stand-in's titles as its runner would (WM_MENUBAR). */
static void look_publish(struct window *w, kui_app *app)
{
    struct kui__bar_title t[KUI__BAR_MAX];
    uint32_t n = kui__menubar(kui_app_ui(app), t);
    struct wm_menubar m;
    memset(&m, 0, sizeof m);
    m.count = n;
    for (uint32_t i = 0; i < n; i++) {
        size_t len = t[i].len < WM_MENU_TEXT_MAX - 1 ? t[i].len : WM_MENU_TEXT_MAX - 1;
        memcpy(m.titles[i].text, t[i].text, len);
        m.titles[i].flags = (uint8_t)((t[i].enabled ? WM_MENU_ENABLED : 0) |
                                      (t[i].open ? WM_MENU_OPEN : 0) |
                                      (t[i].focused ? WM_MENU_FOCUSED : 0));
        m.titles[i].access_at = t[i].access_at < len ? (uint8_t)t[i].access_at
                                                     : WM_MENU_NO_ACCESS;
    }
    klook_menubar(w, &m);
}

static int look_shots(struct gfx_surface *screen, struct window *win)
{
    static const struct {
        const char *name;
        int titles, open;               /* open: a title clicked in the panel, or -1 */
        bool light, more;               /* more: "..." clicked                       */
        uint64_t expected;
    } shots[] = {
        { "shell-look", 5, -1, false, false, 0xc262ebea1841e0bdull },
        { "shell-look-file", 5, 0, false, false, 0xe2540981b56d4887ull },
        { "shell-look-view", 5, 3, true, false, 0x806a95604c383365ull },
        { "shell-look-more", 10, -1, false, true, 0xf24d0b65b24f5d5dull },
        /* an app without a menu bar merges too (the owner, 23 December
         * 2026): its name and buttons in the panel, the clock kept */
        { "shell-look-none", 0, -1, false, false, 0x90a3bb5165cb8320ull },
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof shots / sizeof shots[0]; i++) {
        struct look_app state = { shots[i].titles, -1, 0 };
        struct kui_app_def def = { .size = sizeof def, .title = "Notes", .resizable = true,
                                   .state = &state, .state_size = 0, .view = look_view,
                                   .update = look_update_app };
        kui_app *app = NULL;
        if (kui_app_create(&def, &app) < 0) {
            printf("desktop shell scene: the look's stand-in app could not start\n");
            return 1;
        }
        desktop.choices.dark = !shots[i].light;
        shell_look_refresh();
        struct kui_choices k = { .size = sizeof k, .dark = !shots[i].light, .scale = 100,
                                 .text_size = 100, .week_start = 1 };
        (void)kui_app_follow(app, &k, kui_system_theme(k.dark));
        popup_close();
        menu_close();
        /* the first frame (its own bar), then the look takes the window */
        (void)kui_app_frame(app, 640, 400);
        look_publish(win, app);
        klook_update();
        look_paint(win, app);
        if (shots[i].open >= 0) {
            (void)kui__app_menu_open(app, 0, shots[i].open);    /* the panel's click */
            look_paint(win, app);
            look_publish(win, app);
        }
        if (shots[i].more) {
            /* the panel's "..." button, pressed where it is drawn */
            struct gfx_rect r = klook_more_rect();
            struct input_event e = { .type = INPUT_EVENT_POINTER, .x = r.x + r.w / 2,
                                     .y = r.y + r.h / 2, .buttons = BUTTON_LEFT,
                                     .changed = BUTTON_LEFT };
            if (gfx_rect_empty(r) || !klook_pointer(&e, false))
                failures++;             /* ten titles must overflow at 1280 px */
        }
        klook_update();
        look_paint(win, app);
        if (!klook_hides_title(win)) {  /* with titles or none, it merges */
            printf("desktop shell scene: %s: the maximized app is not in the look\n",
                   shots[i].name);
            failures++;
        }
        gfx_reset_clip(screen);
        compose_scene(screen);
        if (golden_check("desktop", shots[i].name, screen, shots[i].expected) < 0)
            failures++;
        kui_app_destroy(app);
    }
    return failures;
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
    /* dark, light, then high contrast (TK9: over the dark theme, as the
     * person who turns it on may have either) */
    for (int light = 0; light <= 2; light++) {
        desktop.choices.dark = light != 1;
        desktop.choices.high_contrast = light == 2;
        shell_look_refresh();
        for (size_t i = 0; i < sizeof shots / sizeof shots[0]; i++) {
            popup_close();
            open_for(shots[i].name);
            gfx_reset_clip(&screen);
            compose_scene(&screen);
            char name[48];
            static const char *const suffix[] = { "", "-light", "-contrast" };
            snprintf(name, sizeof name, "%s%s", shots[i].name, suffix[light]);
            uint64_t want = light == 0 ? shots[i].expected
                          : light == 1 ? shots[i].light : shots[i].contrast;
            if (golden_check("desktop", name, &screen, want) < 0)
                failures++;
        }
    }
    /* TK9 review: the calendar's states in high contrast, each its own -
     * today a cyan ring, the chosen day (the 24th, by the Right key) cyan
     * with black digits and the yellow focus ring, the 26th under the
     * pointer the hover face (where the scene's fixed layout draws it) */
    popup_close();
    open_for("shell-calendar");
    if (popup.kind == POPUP_CALENDAR && popup.pointer != NULL && popup.key != NULL) {
        struct input_event over = { .type = INPUT_EVENT_POINTER, .x = 725, .y = 268 };
        struct input_event right = { .type = INPUT_EVENT_KEY, .key = KEY_RIGHT,
                                     .action = KEY_ACTION_PRESS };
        popup.key(&right);
        popup.pointer(&over);
        gfx_reset_clip(&screen);
        compose_scene(&screen);
        if (golden_check("desktop", "shell-calendar-chosen-contrast", &screen,
                         0xa24ea12e6a96f862ull) < 0)
            failures++;
    } else {
        printf("desktop shell scene: the calendar didn't open\n");
        failures++;
    }
    popup_close();
    desktop.choices.high_contrast = 0;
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
        { "shell-left", "apps", "left", 56, false, 4, 0xa7a711afa08ef884ull },
        { "shell-left-calendar", "clock", "left", 56, false, 4, 0xd962c62ce4e48a0bull },
        { "shell-right", "windows", "right", 56, false, 4, 0x5cf2d2978f1c5515ull },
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
    /* K570: Kovalen Look, the panel at the top with the usual items and a
     * maximized app on top */
    struct panel_shape look_shape;
    panel_shape_read(&look_shape, "top", 28, 56, true, false, 4);
    look_shape.kovalen_look = true;
    panel_shape_use(&look_shape);
    desktop.work = panel_work_area();
    struct window *notes = scene_window("Notes", "notepad", 200, 120, 640, 400);
    if (notes == NULL) {
        failures++;
    } else {
        notes->restore = notes->frame;
        notes->maximized = true;
        notes->scene_program = true;    /* the look takes only a program's */
        window_set_frame(notes, desktop.work);
        window_activate(notes);
        failures += look_shots(&screen, notes);
        /* one of the desktop's own windows never enters the look */
        notes->scene_program = false;
        klook_update();
        if (klook_window() != NULL) {
            printf("desktop shell scene: a desktop window went into the look\n");
            failures++;
        }
        notes->scene_program = true;
        klook_update();
    }
    popup_close();
    menu_close();
    printf("desktop shell scene: %s\n", failures == 0 ? "all pictures as expected" : "FAILED");
    return failures > 100 ? 100 : failures;
}
