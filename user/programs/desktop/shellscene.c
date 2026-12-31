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
 * whatever the test machine has; the pictures are taken on QEMU. The
 * sound flyout lists made-up apps (volume_use_fixed), and is drawn folded
 * and scrolled too, with what its speakers, sliders, Apps line, keys,
 * wheel and bar do checked by their names (volume_scene).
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
static const struct window_ops body_ops = { body_draw, body_pointer, body_pointer, body_close,
                                            NULL };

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
    { "shell-panel", 0x60cdc466c8bc383cull, 0xe05cf96bd89accc1ull, 0xbe27f250911698dfull }, { "shell-launcher", 0xa94817469c442d53ull, 0x102ac5832ba1bd27ull, 0x6201133529f96c6aull }, { "shell-windows", 0xa3dfb8d6b06231c5ull, 0xf5eee69d5c985ef9ull, 0x9c4a77d19f942285ull },
    { "shell-calendar", 0x6cf09bb4a341b94full, 0xf3015a4729602abeull, 0x19af1cd6eb5777ffull }, { "shell-power", 0xe35b7661008919bdull, 0x6e6995f6dc131171ull, 0x66fa9501b0ffc025ull }, { "shell-notify", 0x7a73a19bbccf3f3eull, 0x027f4fddf9404777ull, 0x566c3034d5d000caull },
    { "shell-network", 0x96f7adcaf7a3d94cull, 0xf063674f55f81b79ull, 0x6d26a4a2bff10bc0ull }, { "shell-volume", 0x2b4b3575d319c157ull, 0xe4c3e8e1403156b7ull, 0xbfa355d034b9fe95ull }, { "shell-tray", 0xb78b5c79f6565bb8ull, 0xd1e34c1663a386bdull, 0xf44c46de7ca7ad81ull },
};

static const struct audio_program scene_programs[6];
static struct audio_info scene_sound;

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
    else if (strcmp(name, "shell-network") == 0) {
        /* the cards without what a lease or an earlier test left (K1109) */
        net_use_fixed();
        panel_open_part("network");
    }
    else if (strcmp(name, "shell-volume") == 0) {
        /* made-up apps, the same every time (the machine's own master) */
        volume_use_fixed(&scene_sound, scene_programs, 3);
        panel_open_part("volume");
    }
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
        { "shell-look-more", 10, -1, false, true, 0xfba47dd69b8a4949ull },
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


/* ------------------------------------------------ the sound flyout -- */

/* The apps the flyout lists in the pictures, in place of whatever the
 * test machine plays: Music playing at 80 %, Settings paused at full
 * volume, and a program the Applications list doesn't know (its own name
 * and the generic icon) muted at 40 %. The master is the machine's own. */
static const struct audio_program scene_programs[6] = {
    { .pid = 101, .volume = 80, .flags = AUDIO_PROGRAM_PLAYING, .streams = 1, .name = "music" },
    { .pid = 102, .volume = 100, .flags = 0, .streams = 1, .name = "settings" },
    { .pid = 103, .volume = 40, .flags = AUDIO_PROGRAM_MUTED, .streams = 2, .name = "audiotest" },
    /* more than the four in sight: the list scrolls */
    { .pid = 104, .volume = 55, .flags = AUDIO_PROGRAM_PLAYING, .streams = 1, .name = "calc" },
    { .pid = 105, .volume = 70, .flags = 0, .streams = 1, .name = "paint" },
    { .pid = 106, .volume = 25, .flags = AUDIO_PROGRAM_PLAYING, .streams = 1, .name = "notepad" },
};

/* (scene_sound: the machine's sound card, read once by shell_scene) */

static void use_programs(int count)
{
    volume_use_fixed(&scene_sound, scene_programs, count);
}

/* The open flyout's line for the part named `name` (NULL: its first
 * line), copied to `line`; false if there is none. */
static bool flyout_line(const char *name, char *line, size_t size)
{
    static char all[4096];
    volume_flyout_describe(all, sizeof all);
    char want[96];
    snprintf(want, sizeof want, "name=\"%s\"", name != NULL ? name : "Sound");
    for (const char *at = all; *at != '\0';) {
        const char *end = strchr(at, '\n');
        size_t len = end != NULL ? (size_t)(end - at) : strlen(at);
        if (len < size) {
            memcpy(line, at, len);
            line[len] = '\0';
            if (strstr(line, want) != NULL)
                return true;
        }
        if (end == NULL)
            break;
        at = end + 1;
    }
    line[0] = '\0';
    return false;
}

/* Does the part's line hold `what`? */
static bool flyout_has(const char *name, const char *what)
{
    char line[256];
    return flyout_line(name, line, sizeof line) && strstr(line, what) != NULL;
}

static void flyout_key(uint16_t key, uint16_t modifiers)
{
    struct input_event e = { .type = INPUT_EVENT_KEY, .key = key, .action = KEY_ACTION_PRESS,
                             .modifiers = modifiers };
    if (popup.key != NULL)
        popup.key(&e);
}

static void flyout_pointer(int32_t x, int32_t y, uint32_t buttons, uint32_t changed, int wheel)
{
    struct input_event e = { .type = INPUT_EVENT_POINTER, .x = x, .y = y, .buttons = buttons,
                             .changed = changed, .wheel = wheel };
    if (popup.pointer != NULL)
        popup.pointer(&e);
}

static void flyout_click(int32_t x, int32_t y)
{
    flyout_pointer(x, y, BUTTON_LEFT, BUTTON_LEFT, 0);
    flyout_pointer(x, y, 0, BUTTON_LEFT, 0);
}

#define VCHECK(condition, ...) do {                                             \
        if (!(condition)) {                                                     \
            printf("desktop shell scene: sound flyout: " __VA_ARGS__);          \
            printf("\n");                                                       \
            failures++;                                                         \
        }                                                                       \
    } while (0)

/* The desktop's right-click menus (the owner's design, 25 December 2026):
 * the empty desktop's menu, its Open > and Sort by > submenus opened by a
 * click and by the keyboard, and a menu with the tool row and icons, each
 * snug to its longest line, in the dark, light and high-contrast looks. */
#define MCHECK(condition, ...) do {                                             \
        if (!(condition)) {                                                     \
            printf("desktop shell scene: menus: " __VA_ARGS__);                 \
            printf("\n");                                                       \
            failures++;                                                         \
        }                                                                       \
    } while (0)

static bool scene_menu_key(uint16_t key)
{
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_EVENT_KEY;
    e.key = key;
    e.action = KEY_ACTION_PRESS;
    return menu_layer_key(&e);
}

static int scene_tools_chosen;
static void scene_tools_pick(int id, void *context)
{
    (void)context;
    scene_tools_chosen = id;
}

static void scene_tool_menu(void)
{
    static const struct menu_tool tools[] = {
        { KUI_MARK_CUT, "Cut", false, 1 }, { KUI_MARK_COPY, "Copy", false, 2 },
        { KUI_MARK_RENAME, "Rename", true, 3 }, { KUI_MARK_TRASH, "Move to Trash", false, 4 },
    };
    static const struct menu_item with[] = {
        { .label = "Notepad", .icon = "notepad", .id = 20 },
        { .label = "Paint", .icon = "paint", .id = 21 },
    };
    const struct menu_item items[] = {
        { .label = "Open", .bold = true, .mark = KUI_MARK_OPEN, .keys = "Enter", .id = 10 },
        { .label = "Open with", .mark = KUI_MARK_LIST, .sub = with, .sub_count = 2 },
        { .label = "Compress...", .mark = KUI_MARK_ARCHIVE, .id = 11 },
        { .label = "Copy path", .mark = KUI_MARK_PATH, .id = 12 },
        { .label = "Properties", .mark = KUI_MARK_PROPERTIES, .keys = "Alt+Enter", .id = 13 },
        { .label = NULL },
        { .label = "Create shortcut", .mark = KUI_MARK_SHORTCUT, .id = 14 },
    };
    menu_open_tools(360, 180, false, tools, 4, items, 7, scene_tools_pick, NULL);
}

static int menu_scene(struct gfx_surface *screen)
{
    int failures = 0;
    icons_scene(true);
    static const struct { const char *name; uint64_t dark, light, contrast; } pics[] = {
        { "shell-menu", 0xf134397e1629c8cbull, 0xec1d2635dfd84b5cull, 0xc951ac7c20dc2926ull },
        { "shell-menu-open", 0xefe4be2352dea268ull, 0xa1d07979c825046eull, 0x19633b71791ea3dfull },
        { "shell-menu-sort", 0x240102961044a159ull, 0x1c7c44767efd5efdull, 0x67340a9840a47a1aull },
        { "shell-menu-tools", 0xf186e311c3a23a4bull, 0xbf9c5db6cc0d510bull, 0x9b7573afe65da91aull },
    };
    static const char *const suffix[] = { "", "-light", "-contrast" };
    for (int look_i = 0; look_i <= 2; look_i++) {
        desktop.choices.dark = look_i != 1;
        desktop.choices.high_contrast = look_i == 2;
        shell_look_refresh();
        for (size_t i = 0; i < sizeof pics / sizeof pics[0]; i++) {
            popup_close();
            menu_close();
            struct gfx_rect r[MENU_LEVELS];
            if (i == 3) {
                scene_tool_menu();
                MCHECK(menu_levels(r, MENU_LEVELS) == 1, "the tool menu opens");
            } else {
                desktop_menu_open(300, 200);
                MCHECK(menu_levels(r, MENU_LEVELS) == 1, "the desktop menu opens");
                MCHECK(r[0].w < 320, "snug: %d px wide", r[0].w);
                if (i == 1)
                    MCHECK(menu_press(0, 7) && menu_levels(r, MENU_LEVELS) == 2,
                           "a click on Open opens its categories");
                if (i == 2) {
                    /* the keyboard: Down to Sort by, Right opens it */
                    scene_menu_key(KEY_DOWN);
                    scene_menu_key(KEY_DOWN);
                    scene_menu_key(KEY_RIGHT);
                    MCHECK(menu_levels(r, MENU_LEVELS) == 2, "Right opens Sort by");
                }
            }
            gfx_reset_clip(screen);
            compose_scene(screen);
            char name[64];
            snprintf(name, sizeof name, "%s%s", pics[i].name, suffix[look_i]);
            uint64_t want = look_i == 0 ? pics[i].dark : look_i == 1 ? pics[i].light
                                                                     : pics[i].contrast;
            if (golden_check("desktop", name, screen, want) < 0)
                failures++;
        }
    }
    /* The engine: Left/Esc close one level; Up from the first item
     * reaches the tool row; a disabled tool can't be chosen; a tool's
     * choice reaches `chosen` with its id. */
    struct gfx_rect r[MENU_LEVELS];
    menu_close();
    desktop_menu_open(300, 200);
    menu_press(0, 7);
    scene_menu_key(KEY_LEFT);
    MCHECK(menu_levels(r, MENU_LEVELS) == 1, "Left closes the submenu only");
    scene_menu_key(KEY_ESCAPE);
    MCHECK(menu_levels(r, MENU_LEVELS) < 0 && !menu_is_open(), "Esc closes the menu");
    scene_tool_menu();
    MCHECK(!menu_press(0, -3), "the dimmed Rename can't be chosen");
    scene_tools_chosen = 0;
    MCHECK(menu_press(0, -2) && scene_tools_chosen == 2 && !menu_is_open(),
           "Copy in the tool row is chosen: %d", scene_tools_chosen);
    scene_tool_menu();
    scene_tools_chosen = 0;
    MCHECK(menu_press(0, 1) && menu_levels(r, MENU_LEVELS) == 2 && menu_press(1, 1) &&
           scene_tools_chosen == 21, "Open with > Paint gives its id: %d", scene_tools_chosen);
    menu_close();
    icons_scene(false);
    desktop.choices.dark = 1;
    desktop.choices.high_contrast = 0;
    shell_look_refresh();
    return failures;
}

/* The flyout's pictures (folded, and scrolled with the keys' ring on the
 * last app's speaker, in each theme) and what it does: speakers mute
 * one app alone, the master stays, the list folds and that is kept, the
 * keys reach every part, the wheel and the bar scroll. */
static int volume_scene(struct gfx_surface *screen, const char *folder)
{
    int failures = 0;
    struct settings *saved = desktop.settings;
    desktop.settings = settings_open_in(folder, "desktop");
    VCHECK(desktop.settings != NULL, "a settings file in %s", folder);

    static const struct { const char *name; uint64_t dark, light, contrast; } pics[] = {
        { "shell-volume-folded", 0xdc8fb531eef87484ull, 0xe83661545db347f6ull, 0xf89a6222de9e488full },
        { "shell-volume-scrolled", 0x1c50769e2cb14133ull, 0x770218b10e5c994cull, 0x34a0b85e51fe3922ull },
    };
    static const char *const suffix[] = { "", "-light", "-contrast" };
    for (int look_i = 0; look_i <= 2; look_i++) {
        desktop.choices.dark = look_i != 1;
        desktop.choices.high_contrast = look_i == 2;
        shell_look_refresh();
        for (size_t i = 0; i < sizeof pics / sizeof pics[0]; i++) {
            popup_close();
            bool folded = i == 0;
            use_programs(folded ? 3 : 6);
            panel_open_part("volume");
            VCHECK(popup.kind == POPUP_VOLUME, "it opens");
            if (popup.kind != POPUP_VOLUME)
                continue;
            if (folded) {
                flyout_key(KEY_TAB, 0);         /* master speaker, slider, Apps */
                flyout_key(KEY_TAB, 0);
                flyout_key(KEY_TAB, 0);
                flyout_key(KEY_SPACE, 0);       /* folds it; the ring stays on it */
            } else {
                flyout_key(KEY_TAB, MOD_LEFT_SHIFT);    /* backwards: the last part */
                flyout_key(KEY_TAB, MOD_LEFT_SHIFT);    /* the last app's speaker   */
            }
            gfx_reset_clip(screen);
            compose_scene(screen);
            char name[64];
            snprintf(name, sizeof name, "%s%s", pics[i].name, suffix[look_i]);
            uint64_t want = look_i == 0 ? pics[i].dark : look_i == 1 ? pics[i].light
                                                                     : pics[i].contrast;
            if (golden_check("desktop", name, screen, want) < 0)
                failures++;
            if (folded) {
                VCHECK(flyout_has("Apps", "state=folded focused"), "Space folds the list");
                flyout_key(KEY_ENTER, 0);       /* and Enter opens it again */
                VCHECK(flyout_has("Apps", "state=open"), "Enter unfolds it");
            } else {
                VCHECK(flyout_has("Mute Notepad", "focused") &&
                       !flyout_has("Mute Notepad", "hidden") &&
                       flyout_has("Mute Music", "hidden"),
                       "Shift+Tab reaches the last app and scrolls it into sight");
            }
        }
    }
    desktop.choices.dark = 1;
    desktop.choices.high_contrast = 0;
    shell_look_refresh();

    /* What it does, in the dark theme with three apps. */
    popup_close();
    use_programs(3);
    panel_open_part("volume");
    if (popup.kind != POPUP_VOLUME) {
        VCHECK(false, "it opens for the checks");
        goto out;
    }
    char first[256];
    flyout_line(NULL, first, sizeof first);
    VCHECK(strstr(first, "apps=open") && strstr(first, "rows=3") &&
           strstr(first, "status=\"1 playing\""), "three apps, one playing: %s", first);
    VCHECK(flyout_has("Mute Music", "state=sounding") &&
           flyout_has("Settings volume", "value=100") &&
           flyout_has("Unmute audiotest", "state=muted"),
           "each app by the name the person knows, with its state");
    unsigned master_before = scene_sound.volume;
    char master_line[256];
    flyout_line("Master volume", master_line, sizeof master_line);

    /* A click on Music's speaker mutes Music alone. Its row is the first:
     * the speaker at the flyout's left, 32 below the row's top. */
    struct gfx_rect p = popup.rect;
    int32_t music_speaker_x = p.x + 28, music_speaker_y = p.y + 118 + 35;
    flyout_click(music_speaker_x, music_speaker_y);
    VCHECK(flyout_has("Unmute Music", "state=muted"), "a click on its speaker mutes Music");
    VCHECK(flyout_has("Mute Settings", "state=sounding") && flyout_has("Master volume", "value="),
           "the other apps play on");
    char master_now[256];
    flyout_line("Master volume", master_now, sizeof master_now);
    VCHECK(strcmp(master_line, master_now) == 0 && flyout_has("Mute all sound", "sounding") ==
           (strstr(master_line, "muted") == NULL), "the master stays: %s", master_now);
    flyout_click(music_speaker_x, music_speaker_y);
    VCHECK(flyout_has("Mute Music", "state=sounding"), "a second click unmutes it");

    /* The keys: Tab to Music's slider (master speaker, master slider,
     * Apps, Music's speaker, Music's slider), End, Left, Home. */
    for (int i = 0; i < 5; i++)
        flyout_key(KEY_TAB, 0);
    VCHECK(flyout_has("Music volume", "focused"), "five Tabs reach Music's slider");
    flyout_key(KEY_END, 0);
    VCHECK(flyout_has("Music volume", "value=100"), "End: 100 %%");
    flyout_key(KEY_LEFT, 0);
    VCHECK(flyout_has("Music volume", "value=95"), "Left: 5 %% less");
    flyout_key(KEY_HOME, 0);
    VCHECK(flyout_has("Music volume", "value=0"), "Home: 0 %%");
    flyout_key(KEY_TAB, MOD_LEFT_SHIFT);
    flyout_key(KEY_SPACE, 0);
    VCHECK(flyout_has("Unmute Music", "muted"), "Space on its speaker mutes it");
    flyout_key(KEY_SPACE, 0);
    VCHECK(flyout_has("Mute Music", "state=sounding") && flyout_has("Music volume", "value=30"),
           "and unmutes it, at 30 %% when it was at 0");
    flyout_line("Master volume", master_now, sizeof master_now);
    VCHECK(scene_sound.volume == master_before && strcmp(master_line, master_now) == 0,
           "the keys on an app leave the master alone: %s", master_now);

    /* The Apps line folds the list; it is kept (the settings file), and
     * a new desktop (the setting read again) finds it folded. */
    flyout_click(p.x + p.w / 2, p.y + 86 + 14);
    VCHECK(flyout_has("Apps", "state=folded") && !flyout_has("Music volume", "value"),
           "a click on Apps folds the list");
    VCHECK(popup.rect.h == 118 + 36, "folded, the flyout is shorter: %d", popup.rect.h);
    if (desktop.settings != NULL) {
        /* Saved once the burst is over (saving.c, audit 15 r4 X5). */
        uint64_t scene_now = desktop.now;   /* the scenes after draw at their own time */
        desktop.now += 3000;
        (void)desk_save_tick();
        desktop.now = scene_now;
        struct settings *again = settings_open_in(folder, "desktop");
        VCHECK(again != NULL && !settings_get_bool(again, "sound", "apps_open", true),
               "the folded list is kept");
        if (again != NULL)
            settings_close(again);
    }
    popup_close();
    use_programs(3);                    /* reads the setting again */
    panel_open_part("volume");
    VCHECK(flyout_has("Apps", "state=folded"), "and found folded next time");
    flyout_click(popup.rect.x + popup.rect.w / 2, popup.rect.y + 86 + 14);
    VCHECK(flyout_has("Apps", "state=open"), "a click opens it again");

    /* Six apps: four in sight; the wheel over the list scrolls, the
     * wheel over a slider moves that slider, the bar drags. */
    popup_close();
    use_programs(6);
    panel_open_part("volume");
    p = popup.rect;
    VCHECK(p.h == 118 + 4 * 52 + 36, "four rows in sight: %d", p.h);
    VCHECK(flyout_has("Mute Calculator", "sounding") && !flyout_has("Mute Calculator", "hidden") &&
           flyout_has("Mute Paint", "hidden"), "the fifth and sixth out of sight");
    int32_t name_y = p.y + 118 + 10;    /* over Music's name: no slider there */
    flyout_pointer(p.x + 150, name_y, 0, 0, -1);
    VCHECK(strstr((flyout_line(NULL, first, sizeof first), first), "first=1") != NULL,
           "the wheel scrolls the list: %s", first);
    flyout_pointer(p.x + 150, name_y, 0, 0, -5);
    flyout_line(NULL, first, sizeof first);
    VCHECK(strstr(first, "first=2") != NULL, "no further than the end: %s", first);
    VCHECK(!flyout_has("Mute Notepad", "hidden"), "the last app in sight");
    flyout_pointer(p.x + 150, name_y, 0, 0, 5);
    flyout_line(NULL, first, sizeof first);
    VCHECK(strstr(first, "first=0") != NULL, "and back to the top: %s", first);
    /* the wheel over Settings' slider (the second row's) */
    int32_t settings_slider_y = p.y + 118 + 52 + 35;
    flyout_pointer(p.x + 150, settings_slider_y, 0, 0, -2);
    VCHECK(flyout_has("Settings volume", "value=90"), "the wheel over a slider moves it");
    flyout_line(NULL, first, sizeof first);
    VCHECK(strstr(first, "first=0") != NULL, "and doesn't scroll the list");
    /* the bar: its thumb at the top, dragged to the bottom */
    int32_t bar_x = p.x + p.w - 8, bar_top = p.y + 118 + 6;
    flyout_pointer(bar_x, bar_top, BUTTON_LEFT, BUTTON_LEFT, 0);
    VCHECK(popup.grabbed, "the bar's thumb is held");
    flyout_pointer(bar_x, bar_top + 400, BUTTON_LEFT, 0, 0);
    flyout_pointer(bar_x, bar_top + 400, 0, BUTTON_LEFT, 0);
    flyout_line(NULL, first, sizeof first);
    VCHECK(strstr(first, "first=2") != NULL && !popup.grabbed,
           "dragged to the end, let go: %s", first);
    /* a click on the bar's track above the thumb: a page back */
    flyout_click(bar_x, bar_top);
    flyout_line(NULL, first, sizeof first);
    VCHECK(strstr(first, "first=0") != NULL, "the track pages back: %s", first);

    /* None making sound: the flyout says so. */
    popup_close();
    use_programs(0);
    panel_open_part("volume");
    flyout_line(NULL, first, sizeof first);
    VCHECK(strstr(first, "rows=0") && strstr(first, "status=\"none\""), "no apps: %s", first);
    VCHECK(popup.rect.h == 118 + 30 + 36, "a line saying so: %d", popup.rect.h);

    /* The keyboard's media keys (K541): Volume Up and Down move the
     * master 5 % a press and as they repeat, Mute mutes and unmutes it
     * (a held Mute doesn't flicker), and the track keys are not the
     * volume's (no app gets them yet: false). */
    char before[256], after[256];
    unsigned start_volume = 50;
    struct input_event mk = { .type = INPUT_EVENT_KEY, .key = KEY_VOLUME_DOWN,
                              .action = KEY_ACTION_PRESS };
    for (int i = 0; i < 25; i++)            /* down to 0, whatever it was */
        volume_media_key(&mk);
    for (unsigned v = 0; v < start_volume; v += 5) {
        mk.key = KEY_VOLUME_UP;
        mk.action = v == 0 ? KEY_ACTION_PRESS : KEY_ACTION_REPEAT;
        VCHECK(volume_media_key(&mk), "Volume Up is the desktop's");
    }
    VCHECK(flyout_has("Master volume", "value=50"), "Volume Up ten times: 50 %%");
    mk.key = KEY_VOLUME_DOWN;
    mk.action = KEY_ACTION_PRESS;
    volume_media_key(&mk);
    VCHECK(flyout_has("Master volume", "value=45"), "Volume Down: 45 %%");
    mk.action = KEY_ACTION_RELEASE;
    volume_media_key(&mk);
    VCHECK(flyout_has("Master volume", "value=45"), "a release changes nothing");
    flyout_line("Master volume", before, sizeof before);
    mk.key = KEY_VOLUME_MUTE;
    mk.action = KEY_ACTION_PRESS;
    VCHECK(volume_media_key(&mk), "Mute is the desktop's");
    VCHECK(flyout_has("Unmute all sound", "state=muted"), "Mute mutes the master");
    mk.action = KEY_ACTION_REPEAT;
    volume_media_key(&mk);
    VCHECK(flyout_has("Unmute all sound", "state=muted"), "held, it stays muted");
    mk.action = KEY_ACTION_PRESS;
    volume_media_key(&mk);
    flyout_line("Master volume", after, sizeof after);
    VCHECK(flyout_has("Mute all sound", "state=sounding") && strcmp(before, after) == 0,
           "Mute again: back at 45 %%: %s", after);
    static const uint16_t track[] = { KEY_MEDIA_PLAY_PAUSE, KEY_MEDIA_NEXT, KEY_MEDIA_PREVIOUS,
                                      KEY_MEDIA_STOP };
    for (size_t i = 0; i < sizeof track / sizeof track[0]; i++) {
        mk.key = track[i];
        VCHECK(!volume_media_key(&mk), "a track key is not the volume's");
    }
out:
    popup_close();
    use_programs(3);                    /* back as the main pictures had it */
    if (desktop.settings != NULL)
        settings_close(desktop.settings);
    desktop.settings = saved;
    use_programs(3);                    /* (the setting: open, as by default) */
    return failures;
}

/* K1023: the icons' layouts on the wallpaper (every window minimized):
 * large icons from the top right with margins and gaps; small ones from
 * the bottom left with the panel at the left; medium ones placed freely,
 * one at a pixel off the grid. A folder of the scene's own with eight
 * kinds of item, and a desktop.conf of its own. */
static int icons_layout_scene(struct gfx_surface *screen, const char *folder)
{
    int failures = 0;
    char desk[FILE_PATH_MAX], path[FILE_PATH_MAX];
    snprintf(desk, sizeof desk, "%s/Desk", folder);
    (void)dir_create(desk);
    static const char *const items[] = { "Holiday photos", "Projects", "budget.csv",
                                         "notes.txt", "photo.png", "Report.pdf", "song.mp3",
                                         "trip.mp4" };
    for (size_t i = 0; i < sizeof items / sizeof items[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", desk, items[i]);
        if (i < 2) {
            (void)dir_create(path);
            continue;
        }
        int h = file_open(path, FILE_WRITE | FILE_CREATE);
        if (h >= 0)
            handle_close(h);
    }
    struct settings *saved = desktop.settings;
    desktop.settings = settings_open_in(folder, "desktop");
    /* every window out of sight (the scene's are the desktop's own,
     * with no minimize button: set by hand, as for Music above) */
    for (int n = 0; n < 32; n++) {
        struct window *w = NULL;
        for (int32_t y = 40; y < desktop.height && w == NULL; y += 40)
            for (int32_t x = 20; x < desktop.width && w == NULL; x += 40)
                w = window_at(x, y);
        if (w == NULL)
            break;
        w->minimized = true;
        winlist_changed(w, WM_CHANGE_MINIMIZED);
    }
    static const struct {
        const char *name, *size, *start, *edge;
        int32_t mx, my, gx, gy;
        bool snap;
        uint64_t expected;
    } shots[] = {
        { "shell-icons-large-right", "large", "top-right", "top", 40, 30, 12, 8, true,
          0x63d52173101d2708ull },
        { "shell-icons-small-bottom", "small", "bottom-left", "left", 0, 20, 4, 4, true,
          0xf4fae3dffc9d718cull },
        { "shell-icons-free", "medium", "top-left", "top", 10, 10, 0, 0, false,
          0xb0f6642394ed7369ull },
    };
    for (size_t i = 0; i < sizeof shots / sizeof shots[0]; i++) {
        struct panel_shape sh;
        panel_shape_read(&sh, shots[i].edge, 28, 56, true, false, 4);
        panel_shape_use(&sh);
        desktop.work = panel_work_area();
        struct desk_icon_prefs p;
        desk_icon_prefs_read(&p, shots[i].size, shots[i].start, shots[i].mx, shots[i].my,
                             shots[i].gx, shots[i].gy, "free", shots[i].snap);
        settings_remove_all(desktop.settings);
        (void)desk_icon_prefs_write(desktop.settings, &p);
        if (!shots[i].snap) {
            /* notes.txt at a pixel: 300 px in, 140 down */
            const char *names[] = { "notes.txt" };
            struct icon_cell at[1] = { { .column = 3, .row = 1, .free = true, .x = 300,
                                         .y = 140 } };
            (void)places_store(desktop.settings, names, at, 1, true);
        }
        icons_scene_at(desk);
        gfx_reset_clip(screen);
        compose_scene(screen);
        if (golden_check("desktop", shots[i].name, screen, shots[i].expected) < 0)
            failures++;
    }
    icons_scene_at(NULL);
    struct panel_shape top;
    panel_shape_read(&top, "top", 28, 56, true, false, 4);
    panel_shape_use(&top);
    desktop.work = panel_work_area();
    settings_remove_all(desktop.settings);
    (void)settings_save(desktop.settings);
    settings_close(desktop.settings);
    desktop.settings = saved;
    struct op_report r;
    report_init(&r);
    delete_tree(desk, &r, NULL);
    snprintf(path, sizeof path, "%s/desktop.conf", folder);
    file_delete(path);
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
    /* The sound card's master, for the sound flyout's made-up apps. */
    if (audio_info(&scene_sound) != 0) {
        printf("desktop shell scene: no sound card to draw the sound flyout with\n");
        failures++;
    }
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
    /* The sound flyout's apps (24 December 2026): folded, scrolled, and
     * what its parts do; its settings in a folder of its own. */
    char folder[64];
    snprintf(folder, sizeof folder, "/tmp/desktop-shell-%lld", (long long)getpid());
    if (dir_create(folder) == 0) {
        failures += volume_scene(&screen, folder);
        failures += launcher_scene(&screen, folder);    /* K1030-K1033 */
        failures += islands_scene(&screen, folder);     /* K1310 */
        struct op_report r;
        report_init(&r);
        delete_tree(folder, &r, NULL);
    } else {
        printf("desktop shell scene: couldn't make %s\n", folder);
        failures++;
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
    /* TR3: the Transfers item, only while jobs are active - two
     * running (the badge in the accent), then three with one waiting
     * for the person (amber) - before the bell. */
    desktop.choices.dark = 1;
    shell_look_refresh();
    static const struct { const char *name; uint32_t active; bool waiting; uint64_t expected; }
        transfer_shots[] = {
        { "shell-transfers", 2, false, 0x0c9278b123581916ull },
        { "shell-transfers-waiting", 3, true, 0xe3d2fbdda3d0f1ddull },
    };
    for (size_t i = 0; i < sizeof transfer_shots / sizeof transfer_shots[0]; i++) {
        popup_close();
        transfers_scene(transfer_shots[i].active, transfer_shots[i].waiting);
        if (transfers_active() != transfer_shots[i].active ||
            transfers_waiting() != transfer_shots[i].waiting) {
            printf("desktop shell scene: the Transfers item miscounts its jobs\n");
            failures++;
        }
        gfx_reset_clip(&screen);
        compose_scene(&screen);
        if (golden_check("desktop", transfer_shots[i].name, &screen,
                         transfer_shots[i].expected) < 0)
            failures++;
    }
    transfers_scene(0, false);
    static const struct {
        const char *name, *part, *edge;
        int32_t size;
        bool autohide;
        int32_t gap;
        uint64_t expected;
    } shape_shots[] = {
        { "shell-bottom", "apps", "bottom", 28, false, 4, 0x0fb0ad7c552a1a71ull },
        { "shell-left", "apps", "left", 56, false, 4, 0xb5d1440751396c2cull },
        { "shell-left-calendar", "clock", "left", 56, false, 4, 0xd962c62ce4e48a0bull },
        { "shell-right", "windows", "right", 56, false, 4, 0x5cf2d2978f1c5515ull },
        { "shell-right-wide", "windows", "right", 200, false, 4, 0xc0ae7f5620f5a223ull },
        { "shell-top-thick", "power", "top", 48, false, 4, 0x72494bdf07dd5209ull },
        { "shell-gap0", "apps", "top", 28, false, 0, 0x987e67890ceb2cfeull },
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
        /* nor a system window (a file chooser, a question): its frame's
         * System mark would go into the panel's menu bar (audit 15) */
        notes->system = true;
        klook_update();
        if (klook_window() != NULL || klook_hides_title(notes)) {
            printf("desktop shell scene: a system window went into the look\n");
            failures++;
        }
        notes->system = false;
        klook_update();
    }
    popup_close();
    menu_close();
    /* K784: the docked keyboard stays above every window - one raised over
     * it, or one opened after it, goes under it. */
    struct window *dock = scene_window("Keyboard", "vkeyboard", 0, 500, 1280, 300);
    struct window *over = scene_window("Over", "notepad", 100, 400, 640, 300);
    if (dock == NULL || over == NULL) {
        failures++;
    } else {
        dock->docked = true;
        window_activate(dock);
        window_activate(over);
        if (window_at(300, 600) != dock) {
            printf("desktop shell scene: a raised window covered the dock\n");
            failures++;
        }
        struct window *later = scene_window("Later", "notepad", 120, 420, 640, 300);
        if (later == NULL || window_at(300, 600) != dock || window_at(300, 450) != later) {
            printf("desktop shell scene: a new window covered the dock\n");
            failures++;
        }
        if (later != NULL)
            window_destroy(later);
    }
    if (over != NULL)
        window_destroy(over);
    if (dock != NULL) {
        dock->docked = false;
        window_destroy(dock);
    }
    failures += menu_scene(&screen);
    /* K1023: the icons' layouts, in a folder of their own */
    char icons_folder_path[64];
    snprintf(icons_folder_path, sizeof icons_folder_path, "/tmp/desktop-icons-%lld",
             (long long)getpid());
    if (dir_create(icons_folder_path) == 0) {
        failures += icons_layout_scene(&screen, icons_folder_path);
        struct op_report r;
        report_init(&r);
        delete_tree(icons_folder_path, &r, NULL);
    } else {
        printf("desktop shell scene: couldn't make %s\n", icons_folder_path);
        failures++;
    }
    printf("desktop shell scene: %s\n", failures == 0 ? "all pictures as expected" : "FAILED");
    return failures > 100 ? 100 : failures;
}
