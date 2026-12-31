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
 *   THE DAMAGE (K1390): frames drawn only where damage was noted equal a
 *     whole repaint after every tick - an island shown, gone at its time,
 *     three and X, the privacy island coming and going, pop-ups off, and
 *     the bottom right.
 *   LIVE ISLANDS (K1310 step 2; wm/protocol.h "LIVE ISLANDS")
 *     shell-islands-live[-light|-contrast]   a Transfers copy (64 %, three
 *                       minutes left, Stop), a program's busy ring, and a
 *                       Calendar reminder (Snooze 10 min, Dismiss)
 *     shell-islands-live-updated  the copy at 80 % (changed in place)
 *     shell-islands-live-agent    an agent's program's island, labelled
 *     what they do: every refusal of a program's message (size, id, text,
 *     limit) coming back as WM_ISLAND_EV_REFUSED with its rule; changed in
 *     place (the same box, one bell entry, the redraw at most 4 a second,
 *     the newest state drawn); the buttons (a progress island stays, a
 *     reminder ends after BUTTON); X per kind (hides an ongoing progress
 *     island, whose end pops up again; closes the rest); the program gone
 *     (its islands with it, the bell keeps them); urgent first, after the
 *     privacy island, never through Do Not Disturb; opening the bell and
 *     Clear all sparing ongoing ones; the busy ring still with reduce
 *     motion; Transfers (no island for a job over within 1 s, the quiet
 *     job's after it, Stop, Done and Failed) and Calendar (Snooze shows it
 *     again after 10 minutes, not for an event gone; Dismiss ends it).
 *   THE MEDIA ISLAND (K1310 step 3): mediascene.c.
 */
#include "desktop.h"
#include "golden.h"
#include "desktop_prefs.h"
#include "islands.h"
#include "calendar.h"
#include "transfer/protocol.h"
#include "notify_rules.h"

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
        0x35e6af471b882657ull, 0x2a7332edb6f39d8bull, 0x9fd8633d31e82efbull,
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
    failures += shot(screen, "shell-islands-x-hover", 0xea70b708740084e2ull);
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

/* --------------------------------------------------------- the damage -- */

/*
 * K1390: what the islands damage is what changed. A second picture is
 * drawn as the desktop's frames draw: only where damage was noted, frame
 * after frame (each tick of the main loop one frame), and after every
 * frame it must equal a whole repaint. A rect short of the island and
 * its shadow (the bottom cut off), or an island gone without its area
 * damaged (left on the screen till the pointer passes), shows here as
 * pixels that differ.
 */
static struct gfx_surface inc;          /* the frames' picture */

/* One frame: draw the damage into `inc`, forget it, then compare with a
 * whole repaint. 0 or 1 (a failure, said with `step`). */
static int frame_check(struct gfx_surface *screen, const char *step)
{
    struct gfx_damage *d = &desktop.display.damage;
    for (uint32_t k = 0; k < d->count; k++) {
        gfx_set_clip(&inc, d->rects[k]);
        compose_scene(&inc);
    }
    gfx_damage_clear(d);
    gfx_reset_clip(&inc);
    gfx_reset_clip(screen);
    compose_scene(screen);
    uint64_t differ = 0;
    int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = -1, y1 = -1;
    for (int32_t y = 0; y < screen->height; y++)
        for (int32_t x = 0; x < screen->width; x++)
            if (inc.pixels[y * inc.stride + x] != screen->pixels[y * screen->stride + x]) {
                differ++;
                x0 = x < x0 ? x : x0;
                y0 = y < y0 ? y : y0;
                x1 = x > x1 ? x : x1;
                y1 = y > y1 ? y : y1;
            }
    if (differ == 0)
        return 0;
    printf("desktop shell scene: islands: damage: after \"%s\" %llu pixels differ from a whole "
           "repaint, in %d,%d..%d,%d\n", step, (unsigned long long)differ, x0, y0, x1, y1);
    /* start again from the truth, so one miss is said once */
    memcpy(inc.pixels, screen->pixels, (size_t)screen->stride * (size_t)screen->height * 4);
    return 1;
}

/* `ms` go by, a frame after each tick (as the main loop draws them). */
static int frames(struct gfx_surface *screen, uint64_t ms, const char *step)
{
    int failures = frame_check(screen, step);
    uint64_t end = desktop.now + ms;
    while (desktop.now < end) {
        uint64_t next = notify_tick();
        uint64_t step_ms = next < end - desktop.now ? next : end - desktop.now;
        desktop.now += step_ms > 0 ? step_ms : 1;
        failures += frame_check(screen, step);
    }
    return failures;
}

/* The pointer moved (the main loop damages the cursor's old and new
 * places; the islands' own damage is what is checked). */
static void pointer_damaged(int32_t x, int32_t y, uint32_t buttons, uint32_t changed)
{
    damage(gfx_rect_make(desktop.pointer_x - 32, desktop.pointer_y - 32, 96, 96));
    pointer(x, y, buttons, changed);
    damage(gfx_rect_make(x - 32, y - 32, 96, 96));
}

static void media_heard(struct client *c, const struct wm_ev_media *e)
{
    (void)c;
    (void)e;                            /* (only the pictures matter here) */
}

static void media_island_heard(const struct wm_ev_island *e)
{
    (void)e;
}

static int media_damage(struct gfx_surface *screen)
{
    int failures = 0;
    struct client player = { .used = true, .pid = 451, .program = "bin:music" };
    media_scene_events(media_heard);
    notify_scene_events(media_island_heard, NULL);  /* (no switches: all on) */
    for (int contrast = 0; contrast <= 1; contrast++) {
        desktop.choices.high_contrast = contrast;
        shell_look_refresh();
        damage(gfx_surface_rect(screen));   /* (a new look repaints all, as the desktop does) */
        notify_islands_changed();
        failures += frames(screen, 100, contrast ? "high contrast" : "the theme");
        struct wm_media_set m;
        memset(&m, 0, sizeof m);
        m.header.type = WM_MEDIA_SET;
        m.state = WM_MEDIA_PLAYING;
        m.controls = WM_MEDIA_CAN_PREVIOUS | WM_MEDIA_CAN_PLAY_PAUSE | WM_MEDIA_CAN_NEXT |
                     WM_MEDIA_CAN_SEEK;
        m.track = 1;
        m.position_ms = 1000;
        m.length_ms = 200000;
        strlcpy(m.title, "Northern Lights", sizeof m.title);
        strlcpy(m.artist, "The Quiet Hours", sizeof m.artist);
        media_scene_message(&player, player.program, NULL, &m, sizeof m, -1);
        failures += frames(screen, 1000, "the media island came");
        struct gfx_rect r = media_scene_part(0);
        ICHECK(!gfx_rect_empty(r), "no media island");
        if (gfx_rect_empty(r))
            break;
        pointer_damaged(r.x + 20, r.y + r.h / 2, 0, 0);
        failures += frames(screen, 1000, "the media island opened");
        failures += frames(screen, 2100, "its clock's seconds");
        struct gfx_rect line = media_scene_part(5);
        int32_t y = line.y + line.h / 2;
        pointer_damaged(line.x + line.w / 2, y, BUTTON_LEFT, BUTTON_LEFT);
        failures += frames(screen, 20, "a seek pressed");
        static const int32_t past[] = { -40, -8, 0, 4, 30, 200, 600, 300, 2 };
        for (size_t k = 0; k < sizeof past / sizeof past[0]; k++) {
            int32_t x = past[k] == 600 ? line.x + line.w + 40 : line.x + past[k];
            pointer_damaged(x, y, BUTTON_LEFT, 0);
            failures += frames(screen, 20, "a seek dragged");
        }
        pointer_damaged(line.x + 2, y, 0, BUTTON_LEFT);
        failures += frames(screen, 300, "a seek let go");
        struct gfx_rect x = media_scene_part(1);
        pointer_damaged(x.x + x.w / 2, x.y + x.h / 2, 0, 0);
        pointer_damaged(x.x + x.w / 2, x.y + x.h / 2, BUTTON_LEFT, BUTTON_LEFT);
        pointer_damaged(x.x + x.w / 2, x.y + x.h / 2, 0, BUTTON_LEFT);
        pointer_damaged(-100, -100, 0, 0);
        failures += frames(screen, 1000, "the media island closed");
        m.track = 2;                    /* back for the next track */
        media_scene_message(&player, player.program, NULL, &m, sizeof m, -1);
        failures += frames(screen, 1000, "the next track");
        media_client_gone(&player);
        failures += frames(screen, 1000, "its program gone");
        memset(&player, 0, sizeof player);
        player = (struct client){ .used = true, .pid = 451, .program = "bin:music" };
    }
    desktop.choices.high_contrast = 0;
    shell_look_refresh();
    damage(gfx_surface_rect(screen));
    notify_islands_changed();
    failures += frames(screen, 100, "the theme back");
    media_scene_reset();
    media_scene_events(NULL);
    notify_scene_events(NULL, NULL);
    return failures;
}

static int damage_scene(struct gfx_surface *screen)
{
    int failures = 0;
    struct panel_shape top;
    panel_shape_read(&top, "top", 28, 56, true, false, 4);
    panel_shape_use(&top);
    desktop.work = panel_work_area();
    set("popup_position", "taskbar");
    set_int("popup_distance", 10);
    pointer(-100, -100, 0, 0);
    notify_scene_reset();
    micpill_scene(NULL, 0, NULL, 0);
    pass(10);

    inc = *screen;
    inc.pixels = malloc((size_t)screen->stride * (size_t)screen->height * 4);
    ICHECK(inc.pixels != NULL, "no memory for the damage picture");
    if (inc.pixels == NULL)
        return failures;
    struct gfx_damage saved = desktop.display.damage;
    gfx_damage_init(&desktop.display.damage, gfx_surface_rect(screen));
    gfx_reset_clip(&inc);
    compose_scene(&inc);

    /* one island: in, settled, out at its time */
    notify_open("Backup finished", "412 files saved", "info", NOTIFY_OPEN_NONE, NULL);
    failures += frames(screen, 1000, "one island shown");
    failures += frames(screen, 7000, "its time ran out");
    ICHECK(lines_with("island") == 0, "the island didn't go: %s", said);

    /* three, then the newest closed with X: the stack moves up */
    notify_open("One", "1", "info", NOTIFY_OPEN_NONE, NULL);
    notify_open("Two", "2", "info", NOTIFY_OPEN_NONE, NULL);
    two_notes();
    failures += frames(screen, 1000, "three shown");
    struct gfx_rect first = notify_scene_island_rect("Transfers done", -1);
    ICHECK(!gfx_rect_empty(first), "no island to close");
    if (!gfx_rect_empty(first)) {
        int32_t x = first.x + first.w - 14 - 14, y = first.y + first.h / 2;  /* its X */
        pointer_damaged(x, y, 0, 0);
        failures += frames(screen, 200, "the pointer on X");
        pointer_damaged(x, y, BUTTON_LEFT, BUTTON_LEFT);
        pointer_damaged(x, y, 0, BUTTON_LEFT);
        pointer_damaged(-100, -100, 0, 0);
        failures += frames(screen, 1000, "X: the stack moved up");
    }
    /* the privacy island comes and goes: the stack moves down and up */
    micpill_scene(mic, 1, NULL, 0);
    failures += frames(screen, 1000, "the privacy island came");
    micpill_scene(NULL, 0, NULL, 0);
    failures += frames(screen, 1000, "the privacy island went");
    /* pop-ups off: all gone at once */
    settings_set_bool(desktop.settings, "notifications", "popups", false);
    notify_settings_changed();
    failures += frames(screen, 500, "pop-ups switched off");
    settings_remove(desktop.settings, "notifications", "popups");
    notify_settings_changed();
    /* from the bottom right: in and out at its time */
    set("popup_position", "bottom-right");
    failures += frames(screen, 100, "the place changed");
    notify_open("Battery at 20 %", "Plug in soon", "info", NOTIFY_OPEN_NONE, NULL);
    failures += frames(screen, 1000, "shown bottom right");
    failures += frames(screen, 7000, "gone bottom right");
    set("popup_position", "taskbar");
    failures += frames(screen, 100, "the place back");

    /* the media island (review 3, L2): in, opened, a seek dragged past
     * both ends of its line and back, its clock's second in high contrast
     * (the knob always drawn), closed with X, its program gone */
    failures += media_damage(screen);

    notify_scene_reset();
    free(inc.pixels);
    inc.pixels = NULL;
    desktop.display.damage = saved;
    return failures;
}

/* ------------------------------------------------------------ live islands -- */

static struct wm_ev_island heard[32];
static int heard_count;

static void hear(const struct wm_ev_island *e)
{
    if (heard_count < (int)(sizeof heard / sizeof heard[0]))
        heard[heard_count++] = *e;
}

/* Was event `what` (for `id`; button, rule as given, or any with -1)
 * heard, and how many events in all? */
static bool heard_one(uint32_t id, uint32_t what, int64_t button, int64_t rule)
{
    for (int k = 0; k < heard_count; k++)
        if (heard[k].id == id && heard[k].what == what &&
            (button < 0 || heard[k].button == (uint32_t)button) &&
            (rule < 0 || heard[k].rule == (uint32_t)rule))
            return true;
    return false;
}

/* A program's SET through the desktop's whole check (the scene names it). */
static void live_send(struct client *c, uint32_t id, uint8_t kind, uint8_t flags,
                      uint16_t progress, uint32_t seconds, const char *title, const char *body,
                      const char *b0, const char *b1)
{
    struct wm_island_set m;
    notify_live_fill(&m, kind, flags, progress, seconds, title, body, "info", b0, b1);
    m.id = id;
    notify_scene_island(c, c->program, NULL, &m, sizeof m);
}

static void press(struct gfx_rect r)
{
    click(r.x + r.w / 2, r.y + r.h / 2);
    pointer(-100, -100, 0, 0);
}

/* A program's limits on new islands start again (the rate's window, the
 * bell-only time after an X): each part of the scene stands alone. */
static void fresh(struct client *c)
{
    c->islands_window_at = 0;
    c->islands_new = 0;
    c->islands_quiet_until = 0;
}

static bool same_rect(struct gfx_rect a, struct gfx_rect b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h && a.w > 0;
}

/* The picture's three: a Transfers copy, a busy ring, a reminder. */
static struct client photos = { .used = true, .pid = 301, .program = "bin:photos" };
static struct cal_event review;
static int64_t review_day, review_now;

static struct tx_progress copy_progress(uint8_t state, uint64_t done)
{
    struct tx_progress p;
    memset(&p, 0, sizeof p);
    p.header.type = TX_EV_PROGRESS;
    p.job = 77;
    p.op = TJ_COPY;
    p.state = state;
    p.items_total = 3;
    p.bytes_total = 3000ull << 20;
    p.bytes_done = done;
    p.bytes_per_s = 6ull << 20;         /* 1080 MiB at 6 MiB/s: three minutes */
    strlcpy(p.title, "3 files to STICK", sizeof p.title);
    return p;
}

static void live_three(void)
{
    notify_scene_reset();
    transfers_scene(0, false);
    struct tx_progress p = copy_progress(TX_RUNNING, 1920ull << 20);
    transfers_scene_progress(&p);
    pass(1100);
    transfers_scene_progress(&p);       /* transferk tells it again: shown now */
    live_send(&photos, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, WM_ISLAND_BUSY, 0,
              "Indexing photos", "Pictures", NULL, NULL);
    cal_event_init(&review, (struct cal_date){ 2026, 12, 31 });
    review.id = 4242;
    review.start = 14 * 60;
    review.end = 15 * 60;
    review.remind = 10;
    strlcpy(review.title, "Design review", sizeof review.title);
    strlcpy(review.place, "Room 2", sizeof review.place);
    review_day = cal_day_number(review.date);
    review_now = cal_start_time(&review, review_day) - 10 * 60;
    calendar_scene_remind(&review, review_day, review_now);
    pass(1000);
}

static int live_pictures(struct gfx_surface *screen)
{
    int failures = 0;
    static const struct { uint64_t dark, light, contrast; } three = {
        0x26eb04ebc106a9cdull, 0xc300d5ac36fe5352ull, 0x39c145f53feaff8dull,
    };
    for (int theme = 0; theme <= 2; theme++) {
        desktop.choices.dark = theme != 1;
        desktop.choices.high_contrast = theme == 2;
        shell_look_refresh();
        live_three();
        static const char *const names[] = { "shell-islands-live", "shell-islands-live-light",
                                             "shell-islands-live-contrast" };
        failures += shot(screen, names[theme], theme == 0 ? three.dark
                                             : theme == 1 ? three.light : three.contrast);
    }
    desktop.choices.dark = 1;
    desktop.choices.high_contrast = 0;
    shell_look_refresh();

    /* in place: the copy at 80 % - the same box, the newest state drawn */
    live_three();
    /* 1080 MiB left at 6 MiB/s: exactly 180 s ("3 min left") */
    ICHECK(strstr(describe(), "progress=640/1000 seconds_left=180") != NULL,
           "the copy's island: %s", said);
    const char *title = "Copying 3 files to STICK";
    struct gfx_rect before = notify_scene_island_rect(title, -1);
    struct tx_progress p = copy_progress(TX_RUNNING, 2400ull << 20);
    transfers_scene_progress(&p);
    pass(300);
    struct gfx_rect after = notify_scene_island_rect(title, -1);
    ICHECK(same_rect(before, after), "the copy's island moved: %d,%d %dx%d -> %d,%d %dx%d",
           before.x, before.y, before.w, before.h, after.x, after.y, after.w, after.h);
    ICHECK(strstr(describe(), "progress=800/1000") != NULL, "not changed in place: %s", said);
    failures += shot(screen, "shell-islands-live-updated", 0xb8354182b1ccbe08ull);

    /* an agent's program: labelled with its agent */
    notify_scene_reset();
    struct client helper = { .used = true, .pid = 302, .program = "bin:helper" };
    struct wm_island_set m;
    notify_live_fill(&m, WM_ISLAND_MESSAGE, 0, 0, 0, "Report ready",
                     "The weekly summary is in Documents", "info", "Open", NULL);
    notify_scene_island(&helper, "bin:helper", "Research", &m, sizeof m);
    pass(1000);
    ICHECK(strstr(slot_line(1), "agent=\"Research\"") != NULL, "no agent named: %s", said);
    failures += shot(screen, "shell-islands-live-agent", 0xe4783763545364b7ull);
    notify_client_gone(&helper);
    calendar_scene_end();
    transfers_scene(0, false);
    notify_scene_reset();
    return failures;
}

/* An owner of the desktop's own (as Transfers and Calendar are) that sets
 * a new island from inside its handler: told only after the change that
 * ended the first is complete (K1310 L7). */
static int again_heard;

static void again_owner(uint64_t id, uint32_t what, uint32_t button)
{
    (void)button;
    if (id != 1 || what != WM_ISLAND_EV_ENDED || again_heard++ != 0)
        return;
    struct wm_island_set m;
    notify_live_fill(&m, WM_ISLAND_MESSAGE, 0, 0, 0, "Again", "set from its handler", "info",
                     NULL, NULL);
    (void)notify_live_set(again_owner, 100, &m, NOTIFY_OPEN_NONE, NULL);
}

/* The limits on programs (K1310 M1, M2, L4-L7, L10, L11). */
static int live_limits(struct gfx_surface *screen, struct settings *switches)
{
    int failures = 0;
    struct client r = { .used = true, .pid = 321, .program = "bin:rate" };
    struct client u = { .used = true, .pid = 322, .program = "bin:urgent" };
    struct client v = { .used = true, .pid = 323, .program = "bin:plain" };

    /* M2: at most 4 new islands in 10 s a program; updates are free */
    notify_scene_reset();
    heard_count = 0;
    for (uint32_t id = 0; id < WM_ISLANDS_PER_PROGRAM; id++)
        live_send(&r, id, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 10, 0, "Rated", "", NULL, NULL);
    live_send(&r, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 20, 0, "Rated", "", NULL, NULL);
    ICHECK(heard_count == 0, "4 new and an update refused: %d heard", heard_count);
    struct wm_island_clear cl = { .header = { WM_ISLAND_CLEAR, 0 }, .id = 3 };
    notify_scene_island(&r, r.program, NULL, &cl, sizeof cl);
    live_send(&r, 3, WM_ISLAND_MESSAGE, 0, 0, 0, "Fifth", "", NULL, NULL);
    ICHECK(heard_count == 1 && heard[0].what == WM_ISLAND_EV_REFUSED &&
           heard[0].rule == WM_ISLAND_RULE_RATE && heard[0].error == -EAGAIN,
           "a fifth new one in 10 s not refused: %d heard", heard_count);
    ICHECK(strstr(describe(), "Fifth") == NULL, "the refused one shown: %s", said);
    pass(WM_ISLAND_NEW_WINDOW_MS);
    heard_count = 0;
    live_send(&r, 3, WM_ISLAND_MESSAGE, 0, 0, 0, "Fifth", "", NULL, NULL);
    ICHECK(heard_count == 0 && strstr(describe(), "Fifth") != NULL,
           "not allowed again after 10 s: %s", said);
    notify_client_gone(&r);

    /* M2: closed with X, a program's new islands go to the bell only for
     * 30 s (an ongoing one hidden, the rest ended at once) */
    notify_scene_reset();
    fresh(&r);
    live_send(&r, 0, WM_ISLAND_MESSAGE, WM_ISLAND_URGENT, 0, 0, "Pester", "", NULL, NULL);
    pass(1000);
    struct gfx_rect px = notify_scene_island_rect("Pester", -1);
    heard_count = 0;
    click(px.x + px.w - 28, px.y + px.h / 2);
    pointer(-100, -100, 0, 0);
    pass(10);
    ICHECK(heard_one(0, WM_ISLAND_EV_CLOSED, -1, -1), "X: %s", said);
    int bell = notify_bell_count();
    heard_count = 0;
    live_send(&r, 0, WM_ISLAND_MESSAGE, WM_ISLAND_URGENT, 0, 0, "Pester", "again", NULL, NULL);
    live_send(&r, 1, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 10, 0, "Sneak", "", NULL, NULL);
    pass(10);
    ICHECK(lines_with("island") == 0 && heard_one(0, WM_ISLAND_EV_ENDED, -1, -1) &&
           lines_with("hidden") == 1 && notify_bell_count() == bell + 2,
           "back straight after X: %s", said);
    pass(WM_ISLAND_QUIET_MS / 2);
    lines_with("island");
    ICHECK(lines_with("hidden") == 1, "the person's hidden one came back by itself: %s", said);
    pass(WM_ISLAND_QUIET_MS / 2 + 10);
    live_send(&r, 2, WM_ISLAND_MESSAGE, 0, 0, 0, "Later", "", NULL, NULL);
    pass(10);
    ICHECK(strstr(slot_line(1), "title=\"Later\"") != NULL, "not shown after 30 s: %s", said);
    notify_client_gone(&r);

    /* M2: one urgent island a program ahead, never before the desktop's
     * own (a reminder); a program's second urgent one queues as usual */
    notify_scene_reset();
    fresh(&r);
    struct cal_event e;
    cal_event_init(&e, (struct cal_date){ 2026, 12, 31 });
    e.id = 91;
    e.start = 9 * 60;
    e.end = 10 * 60;
    e.remind = 10;
    strlcpy(e.title, "Own reminder", sizeof e.title);
    int64_t day = cal_day_number(e.date), at = cal_start_time(&e, day) - 10 * 60;
    calendar_scene_remind(&e, day, at);
    live_send(&u, 0, WM_ISLAND_MESSAGE, WM_ISLAND_URGENT, 0, 0, "Urgent one", "", NULL, NULL);
    live_send(&u, 1, WM_ISLAND_MESSAGE, WM_ISLAND_URGENT, 0, 0, "Urgent two", "", NULL, NULL);
    live_send(&v, 0, WM_ISLAND_MESSAGE, 0, 0, 0, "Plain", "", NULL, NULL);
    pass(10);
    calendar_scene_remind(&e, day, at);     /* (shown again: in place) */
    pass(10);
    ICHECK(strstr(slot_line(1), "title=\"Own reminder\"") != NULL &&
           strstr(slot_line(2), "title=\"Urgent one\"") != NULL &&
           strstr(slot_line(3), "title=\"Plain\"") != NULL &&
           strstr(said, "waiting kind=message live=yes sender=\"bin:urgent\" title=\"Urgent two\"") != NULL,
           "the order: %s", said);
    notify_client_gone(&u);
    notify_client_gone(&v);
    calendar_scene_end();

    /* L6: becoming urgent waits for the redraw limit, then moves it */
    notify_scene_reset();
    fresh(&u);
    fresh(&v);
    live_send(&u, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 100, 0, "Turns", "", NULL, NULL);
    live_send(&v, 0, WM_ISLAND_MESSAGE, 0, 0, 0, "Newer", "", NULL, NULL);
    pass(10);
    uint64_t applied = notify_live_applied();
    ICHECK(strstr(slot_line(2), "title=\"Turns\"") != NULL, "the start: %s", said);
    live_send(&u, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING | WM_ISLAND_URGENT, 110, 0, "Turns",
              "", NULL, NULL);
    live_send(&u, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 120, 0, "Turns", "", NULL, NULL);
    live_send(&u, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING | WM_ISLAND_URGENT, 130, 0, "Turns",
              "", NULL, NULL);
    ICHECK(notify_live_applied() == applied && strstr(slot_line(2), "title=\"Turns\"") != NULL,
           "a change of urgency drawn at once: %s", said);
    pass(300);
    ICHECK(notify_live_applied() == applied + 1 &&
           strstr(slot_line(1), "title=\"Turns\"") != NULL &&
           strstr(slot_line(1), "urgent=yes") != NULL, "not moved ahead: %s", said);
    notify_client_gone(&u);
    notify_client_gone(&v);

    /* M1: a reminder hidden by "pop-ups off" comes back with them, by
     * the main loop's look too (no settings call), and its bell row
     * brings it back when pop-ups are on but it was hidden by the X of a
     * full stack's turn; Dismiss ends it */
    notify_scene_reset();
    settings_set_bool(desktop.settings, "notifications", "popups", false);
    notify_settings_changed();
    calendar_scene_remind(&e, day, at);
    pass(10);
    ICHECK(lines_with("island") == 0 && lines_with("hidden") == 1, "pop-ups off: %s", said);
    settings_remove(desktop.settings, "notifications", "popups");
    notify_settings_changed();
    ICHECK(strstr(slot_line(1), "title=\"Own reminder\"") != NULL, "not back with pop-ups: %s",
           said);
    calendar_scene_end();
    notify_scene_reset();
    settings_set_bool(desktop.settings, "notifications", "do_not_disturb", true);
    notify_settings_changed();
    calendar_scene_remind(&e, day, at);
    pass(10);
    ICHECK(lines_with("hidden") == 1, "DND: %s", said);
    settings_remove(desktop.settings, "notifications", "do_not_disturb");
    pass(1100);                         /* (only the main loop's look) */
    ICHECK(strstr(slot_line(1), "title=\"Own reminder\"") != NULL, "not back after DND: %s",
           said);
    calendar_scene_end();

    /* M1: its bell row, while it is hidden in Do Not Disturb, brings it
     * back with its buttons; Dismiss ends it and the row can go */
    notify_scene_reset();
    settings_set_bool(desktop.settings, "notifications", "do_not_disturb", true);
    notify_settings_changed();
    calendar_scene_remind(&e, day, at);
    pass(10);
    notify_center_toggle(gfx_rect_make(1100, 0, 28, 28));
    struct gfx_rect row = notify_scene_row_rect(0);
    ICHECK(row.w > 0 && popup.kind == POPUP_NOTIFY, "no bell row");
    if (row.w > 0) {
        struct input_event pe = { .type = INPUT_EVENT_POINTER, .x = row.x + row.w / 2,
                                  .y = row.y + row.h / 2, .buttons = BUTTON_LEFT,
                                  .changed = BUTTON_LEFT };
        popup.pointer(&pe);
        pe.buttons = 0;
        popup.pointer(&pe);
    }
    pass(10);
    ICHECK(strstr(slot_line(1), "title=\"Own reminder\"") != NULL && lines_with("hidden") == 0 &&
           popup.kind != POPUP_NOTIFY, "the row didn't bring it back: %s", said);
    press(notify_scene_island_rect("Own reminder", 1));     /* Dismiss */
    pass(10);
    ICHECK(lines_with("island") == 0 && lines_with("hidden") == 0, "Dismiss: %s", said);
    settings_remove(desktop.settings, "notifications", "do_not_disturb");
    notify_settings_changed();
    calendar_scene_end();

    /* M1: a full stack lets the oldest that is over by itself go, not an
     * ongoing one; reminders are at most 4 islands at once */
    notify_scene_reset();
    fresh(&r);
    live_send(&r, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 300, 0, "Keep going", "", NULL, NULL);
    for (int k = 0; k < 16; k++) {
        char t[16];
        snprintf(t, sizeof t, "Note %d", k);
        notify_open(t, "", "info", NOTIFY_OPEN_NONE, NULL);
    }
    pass(10);
    describe();
    ICHECK(strstr(said, "title=\"Keep going\"") != NULL && lines_with("hidden") == 0,
           "a full stack let an ongoing one go: %s", said);
    notify_client_gone(&r);
    notify_scene_reset();
    static struct cal_event many[6];
    for (int k = 0; k < 6; k++) {
        many[k] = e;
        many[k].id = 100 + (uint32_t)k;
        snprintf(many[k].title, sizeof many[k].title, "Reminder %d", k);
        calendar_scene_remind(&many[k], day, at);
    }
    pass(10);
    int reminders = 0;
    describe();
    for (const char *p = said; (p = strstr(p, "kind=reminder")) != NULL; p++)
        reminders++;
    ICHECK(reminders == 4 && strstr(said, "Reminder 5") != NULL &&
           strstr(said, "Reminder 0") == NULL, "6 reminders: %d islands, %s", reminders, said);
    calendar_scene_end();

    /* L5: switched off while it has islands: they end within 2 s */
    notify_scene_reset();
    struct client later = { .used = true, .pid = 324, .program = "bin:later" };
    live_send(&later, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 300, 0, "Switch me", "", NULL,
              NULL);
    pass(10);
    char key[NOTIFY_KEY_SIZE];
    ICHECK(notify_key("bin:later", key) == 0 && strstr(slot_line(1), "Switch me") != NULL,
           "the start: %s", said);
    settings_set_bool(switches, NOTIFY_SECTION_APPS, key, false);
    ICHECK(settings_save(switches) == 0, "the switch saved");
    heard_count = 0;
    pass(2100);
    ICHECK(heard_one(0, WM_ISLAND_EV_REFUSED, -1, WM_ISLAND_RULE_SWITCHED_OFF) &&
           lines_with("island") == 0 && lines_with("hidden") == 0,
           "a switched-off app's island stayed: %s", said);
    settings_remove(switches, NOTIFY_SECTION_APPS, key);
    (void)settings_save(switches);

    /* L7: an owner's handler that sets a new island hears after the
     * change: a stack full of our own islands (16) lets the oldest go for
     * a 17th, and its handler sets "Again" - after the push is complete,
     * never inside it (the stack would hold 17) */
    notify_scene_reset();
    struct wm_island_set m;
    again_heard = 0;
    for (uint64_t id = 1; id <= 17; id++) {
        char t[24];
        snprintf(t, sizeof t, "Own %llu", (unsigned long long)id);
        notify_live_fill(&m, WM_ISLAND_MESSAGE, 0, 0, 0, t, "", "info", NULL, NULL);
        ICHECK(notify_live_set(again_owner, id, &m, NOTIFY_OPEN_NONE, NULL) == 0, "%s", t);
    }
    pass(10);
    describe();
    ICHECK(again_heard == 1 && strstr(said, "title=\"Again\"") != NULL &&
           strstr(said, "title=\"Own 17\"") != NULL &&
           lines_with("island slot=") + lines_with("waiting") == 16,
           "the handler's island: %d heard, %s", again_heard, said);
    for (uint64_t id = 1; id <= 100; id++)
        notify_live_clear(again_owner, id);

    /* L3: events carry the island's generation; a SET still carrying
     * the generation its id ended with (sent before the end was heard)
     * is dropped; a new generation is a new island */
    notify_scene_reset();
    struct client g = { .used = true, .pid = 326, .program = "bin:gens" };
    notify_live_fill(&m, WM_ISLAND_REMINDER, WM_ISLAND_ONGOING, 0, 0, "Gen", "", "info",
                     "Done", NULL);
    m.id = 1;
    m.generation = 7;
    heard_count = 0;
    notify_scene_island(&g, g.program, NULL, &m, sizeof m);
    pass(1000);
    press(notify_scene_island_rect("Gen", 0));
    pass(10);
    ICHECK(heard_count == 2 && heard[0].generation == 7 && heard[1].generation == 7 &&
           heard[1].what == WM_ISLAND_EV_ENDED, "the end's generation: %d heard", heard_count);
    int bell_before = notify_bell_count();
    heard_count = 0;
    notify_scene_island(&g, g.program, NULL, &m, sizeof m);     /* crossed the end */
    pass(10);
    ICHECK(heard_count == 0 && lines_with("island") == 0 && notify_bell_count() == bell_before,
           "a stale update made an island: %s", said);
    m.generation = 8;
    m.progress = 5;                     /* refused: the refused message's generation */
    notify_scene_island(&g, g.program, NULL, &m, sizeof m);
    ICHECK(heard_count == 1 && heard[0].generation == 8 && heard[0].what == WM_ISLAND_EV_REFUSED,
           "a refusal's generation");
    m.progress = WM_ISLAND_NO_PROGRESS;
    notify_scene_island(&g, g.program, NULL, &m, sizeof m);
    pass(10);
    ICHECK(strstr(slot_line(1), "title=\"Gen\"") != NULL, "a new generation: %s", said);
    notify_client_gone(&g);

    /* L4, L10, L11: long labels cut inside their pills and the title kept;
     * a broken name sanitised, not refused; a program's island names its
     * sender */
    notify_scene_reset();
    struct client files = { .used = true, .pid = 325, .program = "bin:copier" };
    char name[64];
    snprintf(name, sizeof name, "Copying r\xC3\xA9sum\xC3%c.txt \xFF\xFE ok", 'X');
    notify_live_fill(&m, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 400, 90, name,
                     "to a stick with a long name", "info",
                     "A button label far too long to fit", "Another very long label");
    m.id = 0;
    heard_count = 0;
    notify_scene_island(&files, files.program, NULL, &m, sizeof m);
    pass(1000);
    ICHECK(heard_count == 0 && strstr(slot_line(1), "title=\"Copying r\xC3\xA9sum?X.txt ?? ok\"") != NULL,
           "a broken name: %d heard, %s", heard_count, said);
    struct gfx_rect isl = notify_scene_island_rect(m.title, -1);
    struct gfx_rect b0 = notify_scene_island_rect(m.title, 0);
    struct gfx_rect b1 = notify_scene_island_rect(m.title, 1);
    ICHECK(b0.w > 0 && b0.w <= 124 && b1.w <= 124 && b0.x >= isl.x + 14 + 32 + 12 + 100 &&
           b1.x + b1.w <= isl.x + isl.w, "long labels: island %d+%d, pills %d+%d %d+%d", isl.x,
           isl.w, b0.x, b0.w, b1.x, b1.w);
    failures += shot(screen, "shell-islands-live-long", 0x2318ca73e3f1f462ull);
    notify_client_gone(&files);
    return failures;
}

static int live_behaviour(struct gfx_surface *screen, const char *folder)
{
    int failures = 0;
    struct client a = { .used = true, .pid = 311, .program = "bin:alpha" };
    /* the person's per-app switch: bin:muted switched off */
    struct settings *switches = settings_open_in(folder, NOTIFY_DOMAIN);
    char key[NOTIFY_KEY_SIZE];
    ICHECK(switches != NULL && notify_key("bin:muted", key) == 0, "the switches in %s", folder);
    if (switches == NULL)
        return failures;
    settings_set_bool(switches, NOTIFY_SECTION_APPS, key, false);
    ICHECK(settings_save(switches) == 0, "the switches saved");
    notify_scene_events(hear, switches);
    notify_scene_reset();
    pointer(-100, -100, 0, 0);

    /* every refusal comes back with its rule; nothing is shown */
    struct wm_island_set m;
    notify_live_fill(&m, WM_ISLAND_MESSAGE, 0, 0, 0, "Title", "", "info", NULL, NULL);
    heard_count = 0;
    notify_scene_island(&a, a.program, NULL, &m, sizeof m - 1);
    ICHECK(heard_one(0, WM_ISLAND_EV_REFUSED, -1, WM_ISLAND_RULE_SIZE), "a short message");
    m.id = WM_ISLANDS_PER_PROGRAM;
    notify_scene_island(&a, a.program, NULL, &m, sizeof m);
    ICHECK(heard_one(0, WM_ISLAND_EV_REFUSED, -1, WM_ISLAND_RULE_ID), "an id past the limit");
    m.id = 1;
    m.title[0] = '\0';
    notify_scene_island(&a, a.program, NULL, &m, sizeof m);
    ICHECK(heard_one(1, WM_ISLAND_EV_REFUSED, -1, WM_ISLAND_RULE_TITLE), "no title");
    strlcpy(m.title, "Bad \xC0\xAF", sizeof m.title);
    notify_scene_island(&a, a.program, NULL, &m, sizeof m);
    ICHECK(heard_one(1, WM_ISLAND_EV_REFUSED, -1, WM_ISLAND_RULE_TITLE), "an overlong form");
    strlcpy(m.title, "Fine", sizeof m.title);
    m.progress = 5;                     /* a message has no progress */
    notify_scene_island(&a, a.program, NULL, &m, sizeof m);
    ICHECK(heard_one(1, WM_ISLAND_EV_REFUSED, -1, WM_ISLAND_RULE_PROGRESS), "a message's progress");
    struct client muted = { .used = true, .pid = 312, .program = "bin:muted" };
    notify_live_fill(&m, WM_ISLAND_MESSAGE, 0, 0, 0, "Muted", "", "info", NULL, NULL);
    notify_scene_island(&muted, muted.program, NULL, &m, sizeof m);
    ICHECK(heard_one(0, WM_ISLAND_EV_REFUSED, -1, WM_ISLAND_RULE_SWITCHED_OFF),
           "a switched-off app's island");
    ICHECK(lines_with("island") == 0 && lines_with("hidden") == 0 && notify_bell_count() == 0,
           "a refused island shown: %s", said);

    /* the limit: 24 of the desktop's 32 for programs */
    static struct client many[7];
    heard_count = 0;
    for (int c = 0; c < 7; c++) {
        many[c] = (struct client){ .used = true, .pid = 400 + c };
        snprintf(many[c].program, sizeof many[c].program, "bin:many%d", c);
        for (uint32_t id = 0; id < WM_ISLANDS_PER_PROGRAM; id++)
            live_send(&many[c], id, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 10, 0, "Many", "",
                      NULL, NULL);
    }
    int limits = 0;
    for (int k = 0; k < heard_count; k++)
        limits += heard[k].what == WM_ISLAND_EV_REFUSED && heard[k].rule == WM_ISLAND_RULE_LIMIT &&
                  heard[k].error == -ENOSPC;
    ICHECK(limits == 4, "28 asked, 24 allowed: %d refused", limits);
    for (int c = 0; c < 7; c++)
        notify_client_gone(&many[c]);
    ICHECK(lines_with("island") == 0 && lines_with("hidden") == 0, "gone with them: %s", said);
    ICHECK(notify_bell_count() > 0, "the bell lost the gone programs' islands");

    /* in place: one bell entry; the redraw at most every 250 ms, the
     * newest state drawn; the stack not moved */
    notify_scene_reset();
    heard_count = 0;
    live_send(&a, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 100, 600, "Backup", "", "Stop", NULL);
    live_send(&a, 1, WM_ISLAND_MESSAGE, 0, 0, 0, "Below", "another", NULL, NULL);
    pass(1000);
    struct gfx_rect r0 = notify_scene_island_rect("Backup", -1);
    uint64_t applied = notify_live_applied();
    for (int k = 1; k <= 20; k++) {
        live_send(&a, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, (uint16_t)(100 + k * 10), 600,
                  "Backup", "", "Stop", NULL);
        pass(20);                       /* 20 updates in 400 ms */
    }
    pass(300);
    uint64_t drawn = notify_live_applied() - applied;
    ICHECK(drawn >= 2 && drawn <= 3, "20 updates in 400 ms drawn %llu times",
           (unsigned long long)drawn);
    ICHECK(strstr(describe(), "progress=300/1000") != NULL, "the newest isn't drawn: %s", said);
    ICHECK(notify_bell_count() == 2, "an update made a bell entry: %d", notify_bell_count());
    ICHECK(same_rect(r0, notify_scene_island_rect("Backup", -1)) &&
           strstr(slot_line(2), "title=\"Backup\"") != NULL, "the update moved it: %s", said);
    ICHECK(heard_count == 0, "an update was answered");

    /* Stop: the program hears it; a progress island stays */
    press(notify_scene_island_rect("Backup", 0));
    pass(10);
    ICHECK(heard_one(0, WM_ISLAND_EV_BUTTON, 0, -1) && heard_count == 1 &&
           strstr(slot_line(2), "title=\"Backup\"") != NULL, "Stop: %s", said);

    /* X on an ongoing progress island hides it; the bell keeps it, its
     * end pops up again, timed, and then it ends */
    struct gfx_rect bx = notify_scene_island_rect("Backup", -1);
    click(bx.x + bx.w - 28, bx.y + bx.h / 2);
    pointer(-100, -100, 0, 0);
    pass(10);
    ICHECK(heard_one(0, WM_ISLAND_EV_HIDDEN, -1, -1) && lines_with("hidden") == 1 &&
           strstr(said, "title=\"Backup\"") != NULL, "X on progress: %s", said);
    live_send(&a, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 900, 60, "Backup", "", "Stop", NULL);
    pass(300);
    ICHECK(lines_with("hidden") == 1 && strstr(said, "progress=900/1000") != NULL,
           "a hidden one isn't kept up to date: %s", said);
    live_send(&a, 0, WM_ISLAND_PROGRESS, 0, 1000, 0, "Backup", "Done", NULL, NULL);
    pass(10);
    ICHECK(strstr(slot_line(1), "title=\"Backup\"") != NULL && lines_with("hidden") == 0,
           "its end didn't pop up: %s", said);
    heard_count = 0;
    pass(7000);
    ICHECK(heard_one(0, WM_ISLAND_EV_ENDED, -1, -1) && lines_with("island") == 0,
           "the end didn't end: %s", said);

    /* a reminder: a button ends it (BUTTON, then ENDED); X closes one */
    heard_count = 0;
    live_send(&a, 2, WM_ISLAND_REMINDER, WM_ISLAND_ONGOING, 0, 0, "Stand-up", "now", "Snooze",
              "Dismiss");
    pass(1000);
    ICHECK(strstr(slot_line(1), "kind=reminder") != NULL &&
           strstr(slot_line(1), "actions=\"Close, Snooze, Dismiss\"") != NULL,
           "a reminder: %s", said);
    press(notify_scene_island_rect("Stand-up", 1));
    pass(10);
    ICHECK(heard_count == 2 && heard[0].what == WM_ISLAND_EV_BUTTON && heard[0].button == 1 &&
           heard[1].what == WM_ISLAND_EV_ENDED && lines_with("island") == 0,
           "Dismiss: %d heard, %s", heard_count, said);
    live_send(&a, 2, WM_ISLAND_REMINDER, WM_ISLAND_ONGOING, 0, 0, "Stand-up", "now", "Snooze",
              NULL);
    pass(1000);
    heard_count = 0;
    struct gfx_rect sx = notify_scene_island_rect("Stand-up", -1);
    click(sx.x + sx.w - 28, sx.y + sx.h / 2);
    pointer(-100, -100, 0, 0);
    pass(10);
    ICHECK(heard_count == 1 && heard[0].what == WM_ISLAND_EV_CLOSED &&
           lines_with("island") == 0 && lines_with("hidden") == 0, "X on a reminder: %s", said);

    /* urgent: first, after the privacy island; through nothing */
    notify_scene_reset();
    fresh(&a);
    notify_open("Plain one", "1", "info", NOTIFY_OPEN_NONE, NULL);
    notify_open("Plain two", "2", "info", NOTIFY_OPEN_NONE, NULL);
    live_send(&a, 3, WM_ISLAND_MESSAGE, WM_ISLAND_URGENT, 0, 0, "Urgent", "first", NULL, NULL);
    notify_open("Plain three", "3", "info", NOTIFY_OPEN_NONE, NULL);
    pass(10);
    ICHECK(strstr(slot_line(1), "title=\"Urgent\"") != NULL &&
           strstr(slot_line(1), "urgent=yes") != NULL &&
           strstr(slot_line(1), "time_left=until-closed") != NULL, "urgent not first: %s", said);
    micpill_scene(mic, 1, NULL, 0);
    pass(10);
    ICHECK(strstr(slot_line(1), "kind=privacy") != NULL &&
           strstr(slot_line(2), "title=\"Urgent\"") != NULL, "urgent above privacy: %s", said);
    micpill_scene(NULL, 0, NULL, 0);
    notify_client_gone(&a);
    notify_scene_reset();
    fresh(&a);
    settings_set_bool(desktop.settings, "notifications", "do_not_disturb", true);
    notify_settings_changed();
    heard_count = 0;
    live_send(&a, 3, WM_ISLAND_MESSAGE, WM_ISLAND_URGENT, 0, 0, "Urgent", "quiet", NULL, NULL);
    pass(10);
    ICHECK(lines_with("island") == 0 && heard_one(3, WM_ISLAND_EV_ENDED, -1, -1) &&
           notify_bell_count() == 1, "urgent through Do Not Disturb: %s", said);
    live_send(&a, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 10, 0, "Quiet copy", "", NULL, NULL);
    pass(10);
    ICHECK(lines_with("island") == 0 && lines_with("hidden") == 1, "an ongoing one in DND: %s",
           said);
    settings_remove(desktop.settings, "notifications", "do_not_disturb");
    notify_settings_changed();
    /* hidden by Do Not Disturb, not by the person: back as DND ends */
    ICHECK(strstr(slot_line(1), "title=\"Quiet copy\"") != NULL && lines_with("hidden") == 0,
           "not back after DND: %s", said);
    live_send(&a, 0, WM_ISLAND_PROGRESS, 0, 1000, 0, "Quiet copy", "Done", NULL, NULL);
    pass(300);
    ICHECK(strstr(slot_line(1), "title=\"Quiet copy\"") != NULL, "its end after DND: %s", said);
    notify_client_gone(&a);
    pass(10);
    ICHECK(lines_with("island") == 0, "gone with its program: %s", said);

    /* the bell opened, and Clear all, spare an ongoing one */
    notify_scene_reset();
    fresh(&a);
    live_send(&a, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, 500, 0, "Kept", "", NULL, NULL);
    notify_open("Not kept", "x", "info", NOTIFY_OPEN_NONE, NULL);
    pass(10);
    notify_center_toggle(gfx_rect_make(1100, 0, 28, 28));
    pass(10);
    ICHECK(lines_with("island slot=") == 1 && strstr(slot_line(1), "title=\"Kept\"") != NULL,
           "the bell took an ongoing island: %s", said);
    notify_center_toggle(gfx_rect_make(1100, 0, 28, 28));
    notify_client_gone(&a);

    /* the busy ring turns, and stands still with reduce motion */
    notify_scene_reset();
    fresh(&a);
    live_send(&a, 0, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, WM_ISLAND_BUSY, 0, "Busy", "",
              NULL, NULL);
    pass(1000);
    gfx_reset_clip(screen);
    compose_scene(screen);
    uint64_t h1 = golden_hash(screen);
    pass(300);
    compose_scene(screen);
    ICHECK(golden_hash(screen) != h1, "the busy ring doesn't turn");
    desktop.choices.reduce_motion = 1;
    shell_look_refresh();
    pass(10);
    compose_scene(screen);
    h1 = golden_hash(screen);
    pass(300);
    compose_scene(screen);
    ICHECK(golden_hash(screen) == h1, "the busy ring turns with reduce motion");
    desktop.choices.reduce_motion = 0;
    shell_look_refresh();
    notify_client_gone(&a);

    /* Transfers: nothing for a copy over within 1 s; the quiet one's after
     * it; Stop; Done; Failed */
    notify_scene_reset();
    transfers_scene(0, false);
    struct tx_progress p = copy_progress(TX_RUNNING, 1ull << 20);
    p.job = 90;
    transfers_scene_progress(&p);
    pass(500);
    p.state = TX_FINISHED;
    p.bytes_done = p.bytes_total;
    transfers_scene_progress(&p);
    pass(10);
    ICHECK(lines_with("island") == 0 && lines_with("hidden") == 0 && notify_bell_count() == 0,
           "a quick copy popped up: %s", said);
    p = copy_progress(TX_RUNNING, 1ull << 20);
    p.job = 91;
    transfers_scene_progress(&p);
    pass(1100);
    transfers_scene_quiet();            /* no new progress: shown after 1 s */
    pass(10);
    ICHECK(strstr(slot_line(1), "title=\"Copying 3 files to STICK\"") != NULL &&
           strstr(slot_line(1), ", Stop\"") != NULL &&
           strstr(slot_line(1), "Open Transfers") != NULL, "the quiet copy: %s", said);
    press(notify_scene_island_rect("Copying 3 files to STICK", 0));
    pass(10);
    ICHECK(transfers_scene_stopped() == 91, "Stop asked for job %llu",
           (unsigned long long)transfers_scene_stopped());
    p.state = TX_FINISHED;
    p.bytes_done = p.bytes_total;
    transfers_scene_progress(&p);
    pass(300);                          /* (its end, too, waits for the redraw limit) */
    ICHECK(strstr(slot_line(1), "title=\"Copied 3 files to STICK\"") != NULL &&
           strstr(slot_line(1), "progress=1000/1000") != NULL &&
           strstr(slot_line(1), "ongoing") == NULL && notify_bell_count() == 1,
           "Done: %s", said);
    p = copy_progress(TX_RUNNING, 1ull << 20);
    p.job = 92;
    transfers_scene_progress(&p);
    pass(200);
    p.state = TX_FAILED;
    transfers_scene_progress(&p);
    pass(10);
    ICHECK(strstr(slot_line(1), "Failed. Open Transfers to see why.") != NULL,
           "a failure didn't show: %s", said);
    transfers_scene(0, false);

    /* Calendar: Snooze shows it again after 10 minutes (as of then), not
     * for an event deleted meanwhile; Dismiss ends it */
    notify_scene_reset();
    struct cal_event e;
    cal_event_init(&e, (struct cal_date){ 2026, 12, 31 });
    e.id = 77;
    e.start = 9 * 60;
    e.end = 10 * 60;
    e.remind = 10;
    strlcpy(e.title, "Stand-up", sizeof e.title);
    int64_t day = cal_day_number(e.date), at = cal_start_time(&e, day) - 10 * 60;
    calendar_scene_remind(&e, day, at);
    pass(10);
    ICHECK(strstr(slot_line(1), "kind=reminder") != NULL &&
           strstr(slot_line(1), "Open calendar, Snooze 10 min, Dismiss\"") != NULL &&
           strstr(slot_line(1), "time_left=until-closed") != NULL, "the reminder: %s", said);
    int64_t now = 0;
    ICHECK(desktop_unix_time(&now) == 0, "no clock");
    press(notify_scene_island_rect("Stand-up", 0));
    pass(10);
    ICHECK(lines_with("island") == 0 && calendar_snoozed() == 1, "Snooze: %d snoozed, %s",
           calendar_snoozed(), said);
    calendar_scene_snoozes(now + 60);
    ICHECK(lines_with("island") == 0 && calendar_snoozed() == 1, "back too soon: %s", said);
    calendar_scene_snoozes(now + 10 * 60 + 60);
    pass(10);
    ICHECK(strstr(slot_line(1), "title=\"Stand-up\"") != NULL && calendar_snoozed() == 0,
           "not back after 10 minutes: %s", said);
    press(notify_scene_island_rect("Stand-up", 1));     /* Dismiss */
    pass(10);
    ICHECK(lines_with("island") == 0 && calendar_snoozed() == 0, "Dismiss: %s", said);
    calendar_scene_remind(&e, day, at);
    pass(10);
    press(notify_scene_island_rect("Stand-up", 0));
    e.id = 78;                          /* the event deleted (another in its place) */
    calendar_scene_snoozes(now + 10 * 60 + 60);
    pass(10);
    ICHECK(lines_with("island") == 0 && calendar_snoozed() == 0,
           "a deleted event's reminder came back: %s", said);
    /* moved (a later start) or its reminder turned off while snoozed: not
     * shown again either (K1310 L9) */
    e.id = 77;
    for (int change = 0; change < 3; change++) {
        notify_scene_reset();
        calendar_scene_remind(&e, day, at);
        pass(10);
        press(notify_scene_island_rect("Stand-up", 0));
        ICHECK(calendar_snoozed() == 1, "not snoozed (%d)", change);
        if (change == 0)
            e.start = 11 * 60;
        else if (change == 1)
            e.remind = CAL_NO_REMINDER;
        else
            e.date.day = 30;            /* moved to another day */
        calendar_scene_snoozes(now + 10 * 60 + 60);
        pass(10);
        ICHECK(lines_with("island") == 0 && calendar_snoozed() == 0,
               "a changed event's (%d) snooze came back: %s", change, said);
        e.start = 9 * 60;
        e.remind = 10;
        e.date.day = 31;
    }
    calendar_scene_end();

    failures += live_limits(screen, switches);
    notify_scene_events(NULL, NULL);
    settings_close(switches);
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
    failures += live_pictures(screen);
    failures += live_behaviour(screen, folder);
    failures += media_scene(screen, folder);    /* K1310 step 3 (mediascene.c) */
    failures += damage_scene(screen);   /* K1390 (last: it moves the scene's clock on) */
    micpill_scene(NULL, 0, NULL, 0);
    notify_scene_reset();
    if (desktop.settings != NULL)
        settings_close(desktop.settings);
    desktop.settings = saved;
    notify_settings_changed();
    desktop.now = was_now;
    return failures;
}
