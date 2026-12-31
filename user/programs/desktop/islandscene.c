/*
 * islandscene.c - the notification islands in `desktop --selftest shell`
 * (K1310; docs/NOTIFICATIONS.md): their pictures, and what they do.
 *
 * On the shell scene's made-up 1280 x 720 session (shellscene.c), with a
 * desktop.conf of its own in `folder`:
 *
 *   PICTURES (golden.h)
 *     shell-islands[-light|-contrast]  the privacy island (microphone and
 *                       camera, two rows) and two notifications under the
 *                       top panel, in the three themes
 *     shell-islands-NAME   one privacy row and one notification at every
 *                       place: the panel at the bottom, left and right
 *                       (follow), each corner and bottom centre chosen, the
 *                       distance at 0 and 48; mid-slide; X under the pointer
 *   WHAT THEY DO (checked by notify_islands_describe and the boxes)
 *     at most 3 up with the privacy island counted, the rest waiting, the
 *     newest nearest the anchor; time running out; the pointer holding the
 *     whole stack; X closing (the bell keeps it); one click doing nothing,
 *     a double-click opening the sender's window; until-closed; pop-ups
 *     off and Do Not Disturb (the bell only, the privacy island still up);
 *     reduce motion (no slide); the Classic taskbar's place; the actions
 *     named for the desktop's own (Transfers, Settings > Power).
 */
#include "desktop.h"
#include "golden.h"
#include "desktop_prefs.h"
#include "islands.h"

#define ICHECK(condition, ...) do {                                             \
        if (!(condition)) {                                                     \
            printf("desktop shell scene: islands: " __VA_ARGS__);               \
            printf("\n");                                                       \
            failures++;                                                         \
        }                                                                       \
    } while (0)

static char said[4096];

static const char *describe(void)
{
    notify_islands_describe(said, sizeof said);
    return said;
}

/* How many lines of the description start with `head`. */
static int lines_with(const char *head)
{
    describe();
    int n = 0;
    size_t len = strlen(head);
    for (const char *at = said; *at != '\0';) {
        if (strncmp(at, head, len) == 0)
            n++;
        const char *end = strchr(at, '\n');
        if (end == NULL)
            break;
        at = end + 1;
    }
    return n;
}

/* The description's line for slot N ("" none). */
static const char *slot_line(int slot)
{
    static char line[512];
    char want[32];
    snprintf(want, sizeof want, "island slot=%d ", slot);
    describe();
    line[0] = '\0';
    const char *at = strstr(said, want);
    if (at != NULL) {
        const char *end = strchr(at, '\n');
        size_t len = end != NULL ? (size_t)(end - at) : strlen(at);
        if (len >= sizeof line)
            len = sizeof line - 1;
        memcpy(line, at, len);
        line[len] = '\0';
    }
    return line;
}

static void pointer(int32_t x, int32_t y, uint32_t buttons, uint32_t changed)
{
    struct input_event e = { .type = INPUT_EVENT_POINTER, .x = x, .y = y, .buttons = buttons,
                             .changed = changed };
    if (!micpill_pointer(&e))
        (void)notify_pointer(&e);
    desktop.pointer_x = x;              /* as the main loop's cursor update */
    desktop.pointer_y = y;
}

static void click(int32_t x, int32_t y)
{
    pointer(x, y, BUTTON_LEFT, BUTTON_LEFT);
    pointer(x, y, 0, BUTTON_LEFT);
}

/* Let `ms` go by (the main loop's ticks, as often as they ask). */
static void pass(uint64_t ms)
{
    uint64_t end = desktop.now + ms;
    while (desktop.now < end) {
        uint64_t next = notify_tick();
        uint64_t step = next < end - desktop.now ? next : end - desktop.now;
        desktop.now += step > 0 ? step : 1;
    }
    (void)notify_tick();
}

static const struct audio_capture_entry mic[1] = {
    { .pid = 201, .streams = 1, .name = "recorder", .subject = "bin:recorder" },
};
static const struct audio_capture_entry camera[1] = {
    { .pid = 202, .streams = 1, .name = "cameraapp", .subject = "bin:cameraapp" },
};

static void set(const char *key, const char *value)
{
    settings_set_string(desktop.settings, "notifications", key, value);
    notify_settings_changed();
}

static void set_int(const char *key, int64_t value)
{
    settings_set_int(desktop.settings, "notifications", key, value);
    notify_settings_changed();
}

static int shot(struct gfx_surface *screen, const char *name, uint64_t expected)
{
    gfx_reset_clip(screen);
    compose_scene(screen);
    return golden_check("desktop", name, screen, expected) < 0 ? 1 : 0;
}

/* The two notifications of most pictures. */
static void two_notes(void)
{
    notify_scene_from("bin:notepad", 0, "Olek \xC2\xB7 Notes",
                      "Are we still on for tomorrow? I can bring the prints and the long cable",
                      "notepad");
    notify_open("Transfers done", "3 files copied to STICK", "transfers", NOTIFY_OPEN_TRANSFERS,
                NULL);
}

static int pictures(struct gfx_surface *screen)
{
    int failures = 0;
    static const struct { uint64_t dark, light, contrast; } main_shot = {
        0x061c3495730d61b9ull, 0x60eb5e05593c4e3eull, 0x38479110416ec690ull,
    };
    for (int theme = 0; theme <= 2; theme++) {
        desktop.choices.dark = theme != 1;
        desktop.choices.high_contrast = theme == 2;
        shell_look_refresh();
        notify_scene_reset();
        micpill_scene(mic, 1, camera, 1);
        two_notes();
        pass(1000);                     /* settled */
        static const char *const names[] = { "shell-islands", "shell-islands-light",
                                             "shell-islands-contrast" };
        failures += shot(screen, names[theme], theme == 0 ? main_shot.dark
                                             : theme == 1 ? main_shot.light : main_shot.contrast);
    }
    desktop.choices.dark = 1;
    desktop.choices.high_contrast = 0;
    shell_look_refresh();

    /* every place: one privacy row and one notification */
    static const struct {
        const char *name, *panel, *position;
        int32_t distance;
        uint64_t expected;
    } places[] = {
        { "shell-islands-panel-bottom", "bottom", "taskbar", 10, 0x58c98ce9638bc683ull },
        { "shell-islands-panel-left", "left", "taskbar", 10, 0xb030a0a8d922811bull },
        { "shell-islands-panel-right", "right", "taskbar", 10, 0xc841bccf94723858ull },
        { "shell-islands-top-left", "top", "top-left", 10, 0x3eb89f70e2110222ull },
        { "shell-islands-top-right", "top", "top-right", 10, 0x5080a26a49ce6ac9ull },
        { "shell-islands-bottom-center", "top", "bottom-center", 10, 0xab26c263c121a4eeull },
        { "shell-islands-bottom-left", "top", "bottom-left", 10, 0xb5eab0b0b05abbb0ull },
        { "shell-islands-bottom-right", "top", "bottom-right", 10, 0xcff362d7132abefcull },
        { "shell-islands-distance-0", "top", "taskbar", 0, 0xcf59a01a5b096429ull },
        { "shell-islands-distance-48", "top", "taskbar", 48, 0xe2d46a06de093338ull },
    };
    for (size_t i = 0; i < sizeof places / sizeof places[0]; i++) {
        struct panel_shape sh;
        panel_shape_read(&sh, places[i].panel, 28, 56, true, false, 4);
        panel_shape_use(&sh);
        desktop.work = panel_work_area();
        set("popup_position", places[i].position);
        set_int("popup_distance", places[i].distance);
        notify_scene_reset();
        micpill_scene(mic, 1, NULL, 0);
        notify_open("Transfers done", "3 files copied to STICK", "transfers",
                    NOTIFY_OPEN_TRANSFERS, NULL);
        pass(1000);
        failures += shot(screen, places[i].name, places[i].expected);
        /* the first island exactly `distance` from its anchor edge */
        struct gfx_rect p = notify_privacy_rect();
        struct gfx_rect w = desktop.work;
        int32_t d = places[i].distance;
        bool at_edge = false;
        enum prefs_popup_position pos = prefs_popup_position(places[i].position);
        if (pos == PREFS_POPUP_FOLLOW && strcmp(places[i].panel, "left") == 0)
            at_edge = p.x == w.x + d && p.y == w.y + ISLAND_MARGIN;
        else if (pos == PREFS_POPUP_FOLLOW && strcmp(places[i].panel, "right") == 0)
            at_edge = p.x + p.w == w.x + w.w - d && p.y == w.y + ISLAND_MARGIN;
        else if ((pos == PREFS_POPUP_FOLLOW && strcmp(places[i].panel, "bottom") == 0) ||
                 pos >= PREFS_POPUP_BOTTOM_CENTER)
            at_edge = p.y + p.h == w.y + w.h - d;
        else
            at_edge = p.y == w.y + d;
        ICHECK(at_edge, "%s: the privacy island at %d,%d %dx%d in %d,%d %dx%d", places[i].name,
               p.x, p.y, p.w, p.h, w.x, w.y, w.w, w.h);
        if (pos == PREFS_POPUP_TOP_LEFT || pos == PREFS_POPUP_BOTTOM_LEFT)
            ICHECK(p.x == w.x + ISLAND_MARGIN, "%s: not at the left", places[i].name);
        if (pos == PREFS_POPUP_TOP_RIGHT || pos == PREFS_POPUP_BOTTOM_RIGHT)
            ICHECK(p.x + p.w == w.x + w.w - ISLAND_MARGIN, "%s: not at the right",
                   places[i].name);
    }
    struct panel_shape top;
    panel_shape_read(&top, "top", 28, 56, true, false, 4);
    panel_shape_use(&top);
    desktop.work = panel_work_area();
    set("popup_position", "taskbar");
    set_int("popup_distance", 10);

    /* mid-slide (100 of 250 ms: coming out from under the panel), then
     * the same at once with reduce motion */
    notify_scene_reset();
    micpill_scene(NULL, 0, NULL, 0);
    notify_open("Transfers done", "3 files copied to STICK", "transfers", NOTIFY_OPEN_TRANSFERS,
                NULL);
    pass(100);
    failures += shot(screen, "shell-islands-sliding", 0x126f7ced0dfd3caeull);
    pass(1000);
    gfx_reset_clip(screen);
    compose_scene(screen);
    uint64_t settled = golden_hash(screen);
    desktop.choices.reduce_motion = 1;
    shell_look_refresh();
    ICHECK(look.motion_long == 0, "reduce motion left a slide of %u ms", look.motion_long);
    notify_scene_reset();
    notify_open("Transfers done", "3 files copied to STICK", "transfers", NOTIFY_OPEN_TRANSFERS,
                NULL);
    (void)notify_tick();                /* no time passes */
    gfx_reset_clip(screen);
    compose_scene(screen);
    ICHECK(golden_hash(screen) == settled, "with reduce motion the island still slides in");
    desktop.choices.reduce_motion = 0;
    shell_look_refresh();
    ICHECK(look.motion_long > 0, "no slide without reduce motion");

    /* X under the pointer */
    notify_scene_reset();
    two_notes();
    pass(1000);
    /* the newest (Transfers done) is nearest: slot 1, laid at the top */
    int32_t cx = desktop.work.x + desktop.work.w / 2;
    int32_t y0 = desktop.work.y + 10;   /* the first island's top */
    int32_t x_x = 0;
    for (int32_t x = desktop.work.x + desktop.work.w - 1; x > cx; x--) {
        /* find the island's right end at its middle row, then X inside it */
        struct input_event probe = { .type = INPUT_EVENT_POINTER, .x = x, .y = y0 + 30 };
        if (notify_pointer(&probe)) {
            x_x = x - 14 - 14;          /* ISLAND_PAD + half of ISLAND_X */
            break;
        }
    }
    ICHECK(x_x > 0, "no island at the top");
    pointer(x_x, y0 + 30, 0, 0);
    pass(16);
    failures += shot(screen, "shell-islands-x-hover", 0x89ef3009f964b7f6ull);
    pointer(-100, -100, 0, 0);
    return failures;
}

static int behaviour(void)
{
    int failures = 0;
    struct panel_shape top;
    panel_shape_read(&top, "top", 28, 56, true, false, 4);
    panel_shape_use(&top);
    desktop.work = panel_work_area();
    pointer(-100, -100, 0, 0);
    set("popup_position", "taskbar");
    set_int("popup_distance", 10);

    /* the limit: three up, the privacy island counted; the newest first */
    notify_scene_reset();
    micpill_scene(NULL, 0, NULL, 0);
    notify_open("One", "1", "info", NOTIFY_OPEN_NONE, NULL);
    notify_open("Two", "2", "info", NOTIFY_OPEN_NONE, NULL);
    notify_open("Three", "3", "info", NOTIFY_OPEN_NONE, NULL);
    notify_open("Four", "4", "info", NOTIFY_OPEN_NONE, NULL);
    pass(10);
    ICHECK(lines_with("island slot=") == 3 && lines_with("waiting") == 1,
           "four without the privacy island: %s", said);
    ICHECK(strstr(slot_line(1), "title=\"Four\"") != NULL, "the newest isn't nearest: %s", said);
    ICHECK(strstr(slot_line(3), "title=\"Two\"") != NULL, "slot 3: %s", said);
    micpill_scene(mic, 1, camera, 1);
    pass(10);
    ICHECK(lines_with("island slot=") == 3 && lines_with("waiting") == 2 &&
           strstr(slot_line(1), "kind=privacy") != NULL &&
           strstr(slot_line(2), "title=\"Four\"") != NULL,
           "with the privacy island: %s", said);
    ICHECK(strstr(slot_line(1), "microphone=1 camera=1") != NULL, "privacy line: %s", said);
    /* the privacy island goes: the waiting one comes back with its time */
    micpill_scene(NULL, 0, NULL, 0);
    pass(10);
    ICHECK(lines_with("island slot=") == 3 && strstr(slot_line(3), "title=\"Two\"") != NULL,
           "after the privacy island: %s", said);

    /* time: 6 s by default, then gone (the bell keeps all four) */
    int bell = notify_bell_count();
    pass(6100);
    ICHECK(lines_with("island slot=") == 1 && strstr(slot_line(1), "title=\"One\"") != NULL,
           "after 6 s the three went, One (waiting until then) came: %s", said);
    pass(6100);
    ICHECK(lines_with("island") == 0 && lines_with("waiting") == 0, "after 12 s: %s", said);
    ICHECK(notify_bell_count() == bell && bell == 4, "the bell lost some: %d", bell);

    /* the pointer over an island holds the whole stack */
    notify_scene_reset();
    notify_open("Held", "the pointer is on it", "info", NOTIFY_OPEN_NONE, NULL);
    notify_open("Also held", "below the pointer", "info", NOTIFY_OPEN_NONE, NULL);
    pass(1000);
    int32_t cx = desktop.work.x + desktop.work.w / 2, cy = desktop.work.y + 10 + 30;
    pointer(cx, cy, 0, 0);
    pass(20000);
    ICHECK(lines_with("island slot=") == 2 && strstr(said, "paused") != NULL,
           "the pointer didn't hold them: %s", said);
    notify_open("Late", "arrived under the pointer", "info", NOTIFY_OPEN_NONE, NULL);
    pass(10);
    ICHECK(lines_with("island slot=") == 2 && lines_with("waiting") == 1,
           "an arrival moved the stack under the pointer: %s", said);
    pointer(-100, -100, 0, 0);
    pass(10);
    ICHECK(strstr(slot_line(1), "title=\"Late\"") != NULL, "Late didn't come: %s", said);
    pass(7000);
    ICHECK(lines_with("island") == 0, "the held ones didn't go after: %s", said);

    /* X closes; one click does nothing; a double-click opens the sender's
     * window (a window of the sender's app, Notes, brought forward) */
    notify_scene_reset();
    notify_open("Close me", "with X", "info", NOTIFY_OPEN_NONE, NULL);
    pass(1000);
    int32_t right = 0;
    for (int32_t x = desktop.work.x + desktop.work.w - 1; x > cx; x--) {
        struct input_event probe = { .type = INPUT_EVENT_POINTER, .x = x, .y = cy };
        if (notify_pointer(&probe)) {
            right = x;
            break;
        }
    }
    ICHECK(right > 0, "no island to close");
    click(right - 28, cy);
    pass(10);
    ICHECK(lines_with("island") == 0 && notify_bell_count() == 1, "X: %s", said);
    pointer(-100, -100, 0, 0);

    struct window *notes = NULL, *other = NULL;
    int notepad = app_index_of("notepad");
    for (int k = 0; k < stack_count; k++)
        if (strcmp(stack[k]->title, "Notes") == 0)
            notes = stack[k];
    for (int k = 0; k < stack_count && other == NULL; k++)
        if (stack[k] != notes && !stack[k]->minimized)
            other = stack[k];
    ICHECK(notes != NULL && other != NULL && notepad >= 0, "the scene's windows");
    if (notes != NULL && other != NULL && notepad >= 0) {
        int was_app = notes->app;
        notes->app = notepad;
        window_activate(other);
        notify_scene_from("bin:notepad", 0, "From Notes", "double-click opens it", "notepad");
        pass(1000);
        ICHECK(strstr(slot_line(1), "actions=\"Close, Open ") != NULL,
               "the sender isn't named as opened: %s", said);
        click(cx - 100, cy);
        pass(10);
        ICHECK(lines_with("island slot=") == 1 && stack[stack_count - 1] == other,
               "one click did more than nothing");
        desktop.now += 600;             /* too slow for a double-click */
        click(cx - 100, cy);
        pass(10);
        ICHECK(lines_with("island slot=") == 1 && stack[stack_count - 1] == other,
               "two slow clicks opened it");
        desktop.now += 100;
        click(cx - 100, cy);
        pass(10);
        ICHECK(lines_with("island") == 0 && stack[stack_count - 1] == notes,
               "a double-click didn't bring Notes forward: %s", said);
        notes->app = was_app;
        pointer(-100, -100, 0, 0);
    }
    /* a path's notification has nothing to open: a double-click leaves it */
    notify_scene_reset();
    notify_scene_from("path:/tmp/tool", 999999, "From a tool", "nothing to open", "info");
    pass(1000);
    ICHECK(strstr(slot_line(1), "actions=\"Close\"") != NULL, "a path names an app: %s", said);
    click(cx - 100, cy);
    desktop.now += 100;
    click(cx - 100, cy);
    pass(10);
    ICHECK(lines_with("island slot=") == 1, "a double-click with nothing to open closed it");
    pointer(-100, -100, 0, 0);

    /* the desktop's own name what they open */
    notify_scene_reset();
    notify_open("Battery low", "20 %", "battery", NOTIFY_OPEN_COMMAND, "settings power");
    notify_open("Transfers done", "3 files", "transfers", NOTIFY_OPEN_TRANSFERS, NULL);
    notify_open("Nothing", "x", "info", NOTIFY_OPEN_COMMAND, "");
    pass(10);
    ICHECK(strstr(slot_line(3), "Open settings power") != NULL &&
           strstr(slot_line(2), "Open Transfers") != NULL &&
           strstr(slot_line(1), "actions=\"Close\"") != NULL, "the desktop's own: %s", said);

    /* until closed */
    settings_set_bool(desktop.settings, "notifications", "toast_until_closed", true);
    notify_scene_reset();
    notify_open("Stays", "until closed", "info", NOTIFY_OPEN_NONE, NULL);
    pass(3600 * 1000ull);
    ICHECK(lines_with("island slot=") == 1 && strstr(said, "time_left=until-closed") != NULL,
           "until closed went: %s", said);
    settings_remove(desktop.settings, "notifications", "toast_until_closed");

    /* pop-ups off; Do Not Disturb: the bell only, the privacy island up */
    settings_set_bool(desktop.settings, "notifications", "popups", false);
    notify_settings_changed();
    ICHECK(lines_with("island") == 0, "pop-ups off left islands up: %s", said);
    micpill_scene(mic, 1, NULL, 0);
    int before = notify_bell_count();
    notify_open("Quiet", "bell only", "info", NOTIFY_OPEN_NONE, NULL);
    pass(10);
    ICHECK(lines_with("island slot=") == 1 && strstr(slot_line(1), "kind=privacy") != NULL &&
           notify_bell_count() == before + 1, "pop-ups off: %s", said);
    settings_remove(desktop.settings, "notifications", "popups");
    settings_set_bool(desktop.settings, "notifications", "do_not_disturb", true);
    notify_settings_changed();
    notify_open("Quiet too", "bell only", "info", NOTIFY_OPEN_NONE, NULL);
    pass(10);
    ICHECK(lines_with("island slot=") == 1 && strstr(slot_line(1), "kind=privacy") != NULL &&
           notify_bell_count() == before + 2, "Do Not Disturb: %s", said);
    settings_remove(desktop.settings, "notifications", "do_not_disturb");
    notify_settings_changed();

    /* the Classic taskbar: rising above it */
    enum desktop_layout was = desktop.layout;
    struct gfx_rect was_work = desktop.work;
    desktop.layout = LAYOUT_CLASSIC;
    desktop.work = gfx_rect_make(0, 0, 1280, 680);
    notify_islands_changed();
    struct gfx_rect p = notify_privacy_rect();
    ICHECK(p.y + p.h == 680 - 10 && p.x == (1280 - p.w) / 2,
           "Classic: the privacy island at %d,%d %dx%d", p.x, p.y, p.w, p.h);
    desktop.layout = was;
    desktop.work = was_work;
    micpill_scene(NULL, 0, NULL, 0);
    notify_scene_reset();
    return failures;
}

int islands_scene(struct gfx_surface *screen, const char *folder)
{
    int failures = 0;
    struct settings *saved = desktop.settings;
    desktop.settings = settings_open_in(folder, "desktop");
    ICHECK(desktop.settings != NULL, "a settings file in %s", folder);
    uint64_t was_now = desktop.now;
    failures += pictures(screen);
    failures += behaviour();
    micpill_scene(NULL, 0, NULL, 0);
    notify_scene_reset();
    if (desktop.settings != NULL)
        settings_close(desktop.settings);
    desktop.settings = saved;
    notify_settings_changed();
    desktop.now = was_now;
    return failures;
}
