/*
 * main.c - Photos: arguments, settings, the event loop, keys and mouse.
 *
 *   imgview [FILE | FOLDER]      a picture (its folder's others a click
 *                                away), a folder, or /res
 *   imgview --selftest [big] [--golden-out DIR]
 *                                check the decoders, the view, the cache,
 *                                the window's pictures (saved in DIR)
 *   imgview --bench              decode speed of big pictures
 *   imgview --worker PORT        (internal) a decoding helper, worker.c
 *
 * KEYS
 *   Left / Right, PgUp / PgDn    previous / next picture (Left and Right
 *                                pan instead while zoomed in)
 *   Home / End                   first / last picture
 *   + / -, Ctrl+wheel            zoom in / out
 *   Ctrl+0 (or 0)                fit to the window
 *   Ctrl+1 (or 1)                actual size (100 %)
 *   Up / Down                    pan
 *   Ctrl+R, Ctrl+Shift+R, H      rotate right, left; flip
 *   Ctrl+S                       save the rotation
 *   Ctrl+C                       copy the picture
 *   Delete                       move to the Trash (asks first)
 *   I, Alt+Enter                 information pane
 *   F                            filmstrip
 *   G                            all photos (the grid); Enter opens one
 *   E                            open in Paint
 *   Space                        pause / play an animation or slideshow
 *   F5                           slideshow       F11  full screen
 *   Esc                          leave the menu, dialog, slideshow, full
 *                                screen or grid - else close Photos
 * MOUSE
 *   wheel                        zoom at the pointer (a setting makes it
 *                                go to the next / previous picture)
 *   drag                         pan          double-click  fit <-> 100 %
 *   right-click                  the menu     side buttons  previous/next
 *
 * Every state change sets `dirty`; the loop redraws once all waiting
 * events are handled (so a fast mouse costs one frame, not dozens).
 */
#include "photos.h"
#include "golden.h"

struct app app;
struct photos_settings prefs;

static bool dirty;
static struct settings *settings;

#define DOUBLE_CLICK_MS 450
#define REFINE_MS       160
#define ZOOM_ANIM_MS    140

/* ------------------------------------------------------------ settings -- */

void settings_load_prefs(void)
{
    prefs.wheel_zooms = true;
    prefs.wrap = true;
    prefs.smooth = true;
    prefs.filmstrip = false;
    prefs.info_pane = false;
    prefs.slideshow_seconds = 4;
    prefs.slideshow_shuffle = false;
    prefs.toolbar_hide_ms = 2500;
    settings = settings_open("imgview");
    if (settings == NULL)
        return;
    const char *wheel = settings_get_string(settings, "mouse", "wheel", "zoom");
    prefs.wheel_zooms = strcmp(wheel, "navigate") != 0;
    prefs.wrap = settings_get_bool(settings, "navigation", "wrap", true);
    prefs.smooth = settings_get_bool(settings, "view", "smooth", true);
    prefs.filmstrip = settings_get_bool(settings, "view", "filmstrip", false);
    prefs.info_pane = settings_get_bool(settings, "view", "info", false);
    prefs.toolbar_hide_ms = (int)settings_get_int_in(settings, "view", "toolbar_hide_ms", 2500,
                                                     500, 60000);
    prefs.slideshow_seconds = (int)settings_get_int_in(settings, "slideshow", "seconds", 4, 1,
                                                       3600);
    prefs.slideshow_shuffle = settings_get_bool(settings, "slideshow", "shuffle", false);
}

void settings_save_prefs(void)
{
    if (settings == NULL)
        return;
    settings_set_string(settings, "mouse", "wheel", prefs.wheel_zooms ? "zoom" : "navigate");
    settings_set_bool(settings, "view", "filmstrip", prefs.filmstrip);
    settings_set_bool(settings, "view", "info", prefs.info_pane);
    settings_save(settings);
}

/* ------------------------------------------------------------- helpers -- */

void app_toast(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.toast, sizeof app.toast, format, args);
    va_end(args);
    app.toast_error = error;
    app.toast_until = uptime_ms() + (error ? 6000 : 3500);
    dirty = true;
}

static void show_message(const char *title, const char *text)
{
    strlcpy(app.dialog_title, title, sizeof app.dialog_title);
    strlcpy(app.dialog_text, text, sizeof app.dialog_text);
    app.dialog = DIALOG_MESSAGE;
    dirty = true;
}

const struct picture *app_picture(void)
{
    const struct cache_entry *e = loader_entry(app.current);
    return e != NULL && e->state == ENTRY_READY ? &e->picture : NULL;
}

bool app_has_neighbour(int by)
{
    if (app.single || app.folder.count < 2)
        return false;
    return nav_step(app.current, app.folder.count, by, prefs.wrap) >= 0;
}

static void invalidate(void)
{
    app.layer_valid = false;
    dirty = true;
}

static void show_chrome(void)
{
    app.chrome_until = uptime_ms() + (uint64_t)prefs.toolbar_hide_ms;
    dirty = true;
}

static void set_title(void)
{
    char title[WM_TITLE_MAX];
    if (app.current >= 0)
        snprintf(title, sizeof title, "%s - " APP_NAME, path_name(app.path));
    else
        snprintf(title, sizeof title, APP_NAME);
    wm_window_set_title(app.window, title);
}

/* ---------------------------------------------------------- the view -- */

/* The size of what is shown now: the picture, or a stand-in for it. */
static bool shown_size(int32_t *w, int32_t *h, bool *real)
{
    *real = true;
    const struct picture *p = app_picture();
    if (p != NULL) {
        *w = p->level[0].width;
        *h = p->level[0].height;
        return true;
    }
    if (app.anim.active && app.anim.index == app.current) {
        *w = app.anim.gif.width;
        *h = app.anim.gif.height;
        return true;
    }
    const struct cache_entry *e = loader_entry(app.current);
    if (e != NULL && e->width > 0 && e->height > 0) {
        *w = e->width;
        *h = e->height;
        return true;
    }
    *real = false;
    const struct gfx_surface *preview = loader_preview(app.current);
    if (preview != NULL) {
        *w = preview->width;
        *h = preview->height;
        return true;
    }
    return false;
}

/* Keep the view in step with the window and the picture's size. */
static void sync_view(void)
{
    struct gfx_rect area = ui_picture_area();
    int32_t w, h;
    bool real;
    if (app.current >= 0 && shown_size(&w, &h, &real) &&
        (w != app.view_for_w || h != app.view_for_h)) {
        if (app.view_for_w > 0 && !app.view.fitted) {
            /* A stand-in became the real thing: same view, new units. */
            double r = (double)w / app.view_for_w;
            app.view.image_w = w;
            app.view.image_h = h;
            app.view.scale /= r;
            app.view.cx *= r;
            app.view.cy *= r;
            view_resize(&app.view, area.w, area.h);
        } else {
            view_init(&app.view, w, h, area.w, area.h);
            app.view.turn = app.turn;
            view_fit(&app.view);
        }
        app.view_for_w = w;
        app.view_for_h = h;
        app.layer_valid = false;
    }
    if (app.view.area_w != area.w || app.view.area_h != area.h) {
        view_resize(&app.view, area.w, area.h);
        app.layer_valid = false;
    }
}

/* A rough frame now, a smooth one when things settle. */
static void rough_frame(void)
{
    app.rough = true;
    app.refine_at = uptime_ms() + REFINE_MS;
    invalidate();
}

static void zoom_animated(double to, double px, double py)
{
    app.zoom_from = app.view.scale;
    app.zoom_to = to;
    app.zoom_px = px;
    app.zoom_py = py;
    app.zoom_start = uptime_ms();
    app.zoom_anim = true;
    rough_frame();
}

static void zoom_step(void)
{
    if (!app.zoom_anim)
        return;
    uint64_t t = uptime_ms() - app.zoom_start;
    double f = t >= ZOOM_ANIM_MS ? 1.0 : (double)t / ZOOM_ANIM_MS;
    f = 1 - (1 - f) * (1 - f);              /* ease out */
    double s = app.zoom_from + (app.zoom_to - app.zoom_from) * f;
    view_zoom_at(&app.view, s, app.zoom_px, app.zoom_py);
    if (t >= ZOOM_ANIM_MS)
        app.zoom_anim = false;
    rough_frame();
}

static void center(double *x, double *y)
{
    *x = app.view.area_w / 2.0;
    *y = app.view.area_h / 2.0;
}

/* ---------------------------------------------------------- pictures -- */

static void go(int index)
{
    if (index < 0 || index >= app.folder.count)
        return;
    bool same = index == app.current;
    app.current = index;
    folder_path(&app.folder, index, app.path, sizeof app.path);
    if (!same) {
        app.turn = (struct turn){ 0, false };
        app.view_for_w = app.view_for_h = 0;
        app.zoom_anim = false;
        anim_stop(&app.anim);
    }
    struct gfx_rect area = ui_picture_area();
    loader_set_current(index, area.w, area.h);
    if (app.slideshow)
        app.slideshow_next = uptime_ms() + (uint64_t)prefs.slideshow_seconds * 1000;
    set_title();
    invalidate();
}

static void step(int by)
{
    int to = nav_step(app.current, app.folder.count, by, prefs.wrap || app.slideshow);
    if (to >= 0 && !app.single)
        go(to);
}

/* Read the folder again, showing `name` (or the same position). */
static void reload_folder(const char *name)
{
    char folder[FILE_PATH_MAX];
    strlcpy(folder, app.folder.path, sizeof folder);
    int keep = app.current;
    loader_set_folder(NULL);
    anim_stop(&app.anim);
    folder_read(&app.folder, folder);
    loader_set_folder(&app.folder);
    int at = name != NULL ? folder_find(&app.folder, name) : -1;
    if (at < 0)
        at = keep < app.folder.count ? keep : app.folder.count - 1;
    app.current = -1;
    if (at >= 0)
        go(at);
    else {
        app.path[0] = '\0';
        set_title();
        invalidate();
    }
}

/* Start animating the shown GIF once its first frame is decoded. */
static void maybe_animate(void)
{
    if (app.anim.active || app.current < 0)
        return;
    const struct picture *p = app_picture();
    if (p == NULL || p->info.format != GFX_FORMAT_GIF || p->info.frame_count < 2)
        return;
    static int tried = -2;
    static char tried_path[FILE_PATH_MAX];
    if (tried == app.current && strcmp(tried_path, app.path) == 0)
        return;
    tried = app.current;
    strlcpy(tried_path, app.path, sizeof tried_path);
    if (anim_start(&app.anim, app.current, app.path))
        invalidate();
}

static void delete_confirmed(void)
{
    char message[300];
    int index = app.current;
    anim_stop(&app.anim);
    if (!action_delete(app.path, message, sizeof message)) {
        show_message("Can't delete", message);
        return;
    }
    app_toast(false, "%s", message);
    folder_remove(&app.folder, index);
    loader_removed(index);
    app.current = -1;
    if (app.folder.count == 0) {
        app.path[0] = '\0';
        set_title();
        invalidate();
        return;
    }
    go(index < app.folder.count ? index : app.folder.count - 1);
}

/* ---------------------------------------------------------- commands -- */

static void command_turn(int quarters, bool mirror)
{
    if (app_picture() == NULL && !app.anim.active)
        return;
    struct turn step = { (uint8_t)(quarters & 3), mirror };
    app.turn = turn_then(app.turn, step);
    view_turn(&app.view, quarters, mirror);
    invalidate();
}

static void command_save_turn(void)
{
    const struct picture *p = app_picture();
    if (p == NULL || turn_is_none(app.turn))
        return;
    char saved[FILE_PATH_MAX], message[300];
    if (!action_save_turn(app.path, p, app.turn, saved, sizeof saved, message, sizeof message)) {
        show_message("Can't save", message);
        return;
    }
    app_toast(false, "%s", message);
    reload_folder(path_name(saved));
    loader_forget(app.current);
    app.turn = (struct turn){ 0, false };
    app.view_for_w = app.view_for_h = 0;
    go(app.current);
}

static void command_delete(void)
{
    if (app.current < 0)
        return;
    strlcpy(app.dialog_title, action_trash_available() ? "Move to the Trash?" : "Delete?",
            sizeof app.dialog_title);
    if (action_trash_available())
        snprintf(app.dialog_text, sizeof app.dialog_text,
                 "%s will be moved to the Trash. You can restore it from the Trash in Files.",
                 path_name(app.path));
    else
        snprintf(app.dialog_text, sizeof app.dialog_text,
                 "%s will be deleted for good: there is no Trash to keep it in.",
                 path_name(app.path));
    app.dialog = DIALOG_DELETE;
    app.menu_open = false;
    dirty = true;
}

static void command_menu(int32_t x, int32_t y)
{
    ui_menu_build();
    app.menu_x = x;
    app.menu_y = y;
    app.menu_open = true;
    dirty = true;
}

static void spawn_or_say(const char *program, const char *option, const char *argument)
{
    char message[200];
    if (!action_spawn(program, option, argument, message, sizeof message))
        app_toast(true, "%s", message);
}

static void command_slideshow(void)
{
    if (app.slideshow) {
        app.slideshow = false;
        app_toast(false, "Slideshow ended.");
    } else if (app.folder.count > 0) {
        app.slideshow = true;
        app.mode = MODE_PHOTO;
        if (app.current < 0)
            go(0);
        view_fit(&app.view);            /* a slideshow shows whole pictures */
        app.slideshow_next = uptime_ms() + (uint64_t)prefs.slideshow_seconds * 1000;
        app_toast(false, "Slideshow: a new picture every %d seconds. Esc ends it, Space "
                  "pauses.", prefs.slideshow_seconds);
    }
    invalidate();
}

static void command_grid(void)
{
    if (app.mode == MODE_GRID) {
        if (app.current < 0)
            return;
        app.mode = MODE_PHOTO;
    } else {
        app.mode = MODE_GRID;
        /* Scroll so the shown picture's tile is in view. */
        int c = app.grid_columns > 0 ? app.grid_columns : 4;
        int32_t row_h = ui_grid_tile_size() + 20;
        int32_t y = (app.current > 0 ? app.current / c : 0) * row_h;
        struct gfx_rect area = ui_grid_area();
        if (y < app.grid_scroll || y + row_h > app.grid_scroll + area.h)
            app.grid_scroll = y - area.h / 2 + row_h / 2;
    }
    invalidate();
}

void app_command(enum command c)
{
    const struct picture *p = app_picture();
    char message[300];
    double cx, cy;
    center(&cx, &cy);
    switch (c) {
    case CMD_PREV:          step(-1); break;
    case CMD_NEXT:          step(1); break;
    case CMD_FIRST:         if (!app.single) go(0); break;
    case CMD_LAST:          if (!app.single) go(app.folder.count - 1); break;
    case CMD_ZOOM_IN:       zoom_animated(view_step_scale(&app.view, 1), cx, cy); break;
    case CMD_ZOOM_OUT:      zoom_animated(view_step_scale(&app.view, -1), cx, cy); break;
    case CMD_FIT:
        view_fit(&app.view);
        invalidate();
        break;
    case CMD_ACTUAL:        zoom_animated(1.0, cx, cy); break;
    case CMD_TOGGLE_FIT:
        if (app.view.fitted && app.view.scale < 0.999)
            zoom_animated(1.0, cx, cy);
        else
            app_command(CMD_FIT);
        break;
    case CMD_ROTATE_RIGHT:  command_turn(1, false); break;
    case CMD_ROTATE_LEFT:   command_turn(3, false); break;
    case CMD_FLIP:          command_turn(0, true); break;
    case CMD_SAVE_TURN:     command_save_turn(); break;
    case CMD_COPY:
        if (p != NULL) {
            bool ok = action_copy_image(p, app.turn, message, sizeof message);
            app_toast(!ok, "%s", message);
        }
        break;
    case CMD_PAINT:         if (app.current >= 0) spawn_or_say("paint", NULL, app.path); break;
    case CMD_LOCATION:      spawn_or_say("files", NULL, app.folder.path); break;
    case CMD_PROPERTIES:
        if (app.current >= 0)
            spawn_or_say("files", "--properties", app.path);
        break;
    case CMD_BACKGROUND:
        if (p != NULL) {
            bool ok = action_set_background(p, app.turn, message, sizeof message);
            app_toast(!ok, "%s", message);
        }
        break;
    case CMD_DELETE:        command_delete(); break;
    case CMD_INFO:
        app.info_open = !app.info_open;
        prefs.info_pane = app.info_open;
        settings_save_prefs();
        invalidate();
        break;
    case CMD_FILMSTRIP:
        app.filmstrip_open = !app.filmstrip_open;
        prefs.filmstrip = app.filmstrip_open;
        settings_save_prefs();
        invalidate();
        break;
    case CMD_GRID:          command_grid(); break;
    case CMD_SLIDESHOW:     command_slideshow(); break;
    case CMD_IMMERSIVE:
        app.immersive = !app.immersive;
        if (app.immersive)
            app_toast(false, "Full screen: Esc or F11 to leave.");
        invalidate();
        break;
    case CMD_WHEEL_MODE:
        prefs.wheel_zooms = !prefs.wheel_zooms;
        settings_save_prefs();
        app_toast(false, prefs.wheel_zooms ? "The mouse wheel zooms (Ctrl+wheel too)."
                                           : "The mouse wheel goes to the next or previous "
                                             "picture; Ctrl+wheel zooms.");
        break;
    case CMD_PLAY_PAUSE:
        if (app.anim.active) {
            app.anim.paused = !app.anim.paused;
            app.anim.next_ms = uptime_ms();
            app_toast(false, app.anim.paused ? "Animation paused." : "Animation playing.");
        } else if (app.slideshow) {
            app.slideshow_next = app.slideshow_next == UINT64_MAX
                ? uptime_ms() + (uint64_t)prefs.slideshow_seconds * 1000 : UINT64_MAX;
            app_toast(false, app.slideshow_next == UINT64_MAX ? "Slideshow paused."
                                                              : "Slideshow playing.");
        }
        break;
    case CMD_MENU:
        command_menu(app.mouse_x - 240, app.mouse_y + 16);
        break;
    case CMD_QUIT:          app.quit = true; break;
    case CMD_NONE:          break;
    }
    dirty = true;
}

/* -------------------------------------------------------------- keys -- */

static bool escape(void)
{
    if (app.dialog != DIALOG_NONE) { app.dialog = DIALOG_NONE; return true; }
    if (app.menu_open)            { app.menu_open = false; return true; }
    if (app.slideshow)            { app.slideshow = false; invalidate(); return true; }
    if (app.immersive)            { app.immersive = false; invalidate(); return true; }
    if (app.mode == MODE_GRID && app.current >= 0) { app.mode = MODE_PHOTO; invalidate(); return true; }
    return false;
}

static void pan_key(double dx, double dy)
{
    view_pan(&app.view, dx, dy);
    rough_frame();
}

static void grid_key(uint16_t key)
{
    int c = app.grid_columns > 0 ? app.grid_columns : 1;
    int to = app.current < 0 ? 0 : app.current;
    switch (key) {
    case KEY_LEFT:  to -= 1; break;
    case KEY_RIGHT: to += 1; break;
    case KEY_UP:    to -= c; break;
    case KEY_DOWN:  to += c; break;
    case KEY_HOME:  to = 0; break;
    case KEY_END:   to = app.folder.count - 1; break;
    case KEY_ENTER:
        if (app.current >= 0)
            command_grid();
        return;
    default:
        return;
    }
    if (to < 0) to = 0;
    if (to >= app.folder.count) to = app.folder.count - 1;
    go(to);
    /* keep it visible */
    int32_t row_h = ui_grid_tile_size() + 20, y = (to / c) * row_h;
    struct gfx_rect area = ui_grid_area();
    if (y < app.grid_scroll)
        app.grid_scroll = y;
    if (y + row_h + 24 > app.grid_scroll + area.h)
        app.grid_scroll = y + row_h + 24 - area.h;
}

static void dialog_key(const struct input_event *e)
{
    if (e->key == KEY_ENTER) {
        bool del = app.dialog == DIALOG_DELETE;
        app.dialog = DIALOG_NONE;
        if (del)
            delete_confirmed();
    } else if (e->key == KEY_ESCAPE) {
        app.dialog = DIALOG_NONE;
    }
    dirty = true;
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (app.dialog != DIALOG_NONE) {
        dialog_key(e);
        return;
    }
    bool ctrl = e->modifiers & MOD_CTRL, shift = e->modifiers & MOD_SHIFT;
    bool alt = e->modifiers & MOD_ALT;
    if (e->key == KEY_ESCAPE) {
        if (!escape())
            app.quit = true;
        dirty = true;
        return;
    }
    app.menu_open = false;
    if (app.mode == MODE_GRID && !ctrl &&
        (e->key == KEY_LEFT || e->key == KEY_RIGHT || e->key == KEY_UP || e->key == KEY_DOWN ||
         e->key == KEY_HOME || e->key == KEY_END || e->key == KEY_ENTER)) {
        grid_key(e->key);
        dirty = true;
        return;
    }
    double step_px = shift ? 300 : 60;
    switch (e->key) {
    case KEY_LEFT:
        if (view_all_visible(&app.view) || ctrl) app_command(CMD_PREV);
        else pan_key(step_px, 0);
        break;
    case KEY_RIGHT:
        if (view_all_visible(&app.view) || ctrl) app_command(CMD_NEXT);
        else pan_key(-step_px, 0);
        break;
    case KEY_UP:        pan_key(0, step_px); break;
    case KEY_DOWN:      pan_key(0, -step_px); break;
    case KEY_PAGE_UP:   app_command(CMD_PREV); break;
    case KEY_PAGE_DOWN: app_command(CMD_NEXT); break;
    case KEY_BACKSPACE: app_command(CMD_PREV); break;
    case KEY_HOME:      app_command(CMD_FIRST); break;
    case KEY_END:       app_command(CMD_LAST); break;
    case KEY_EQUAL:
    case KEY_KP_PLUS:   app_command(CMD_ZOOM_IN); break;
    case KEY_MINUS:
    case KEY_KP_MINUS:  app_command(CMD_ZOOM_OUT); break;
    case KEY_0:         app_command(CMD_FIT); break;
    case KEY_1:         app_command(CMD_ACTUAL); break;
    case KEY_R:
        if (ctrl) app_command(shift ? CMD_ROTATE_LEFT : CMD_ROTATE_RIGHT);
        break;
    case KEY_H:         app_command(CMD_FLIP); break;
    case KEY_S:         if (ctrl) app_command(CMD_SAVE_TURN); break;
    case KEY_C:         if (ctrl) app_command(CMD_COPY); break;
    case KEY_W:         if (ctrl) app_command(CMD_QUIT); break;
    case KEY_Q:         app_command(CMD_QUIT); break;
    case KEY_DELETE:    app_command(CMD_DELETE); break;
    case KEY_I:         app_command(CMD_INFO); break;
    case KEY_ENTER:     if (alt) app_command(CMD_INFO); break;
    case KEY_F:         app_command(CMD_FILMSTRIP); break;
    case KEY_G:         app_command(CMD_GRID); break;
    case KEY_E:         app_command(CMD_PAINT); break;
    case KEY_SPACE:     app_command(CMD_PLAY_PAUSE); break;
    case KEY_F5:        app_command(CMD_SLIDESHOW); break;
    case KEY_F11:       app_command(CMD_IMMERSIVE); break;
    case KEY_MENU:      command_menu(app.mouse_x, app.mouse_y); break;
    default:            return;
    }
    dirty = true;
}

/* ------------------------------------------------------------- mouse -- */

static void slider_to(int32_t x)
{
    const struct hit *h = NULL;
    for (int i = 0; i < app.hit_count; i++)
        if (app.hits[i].kind == HIT_SLIDER)
            h = &app.hits[i];
    if (h == NULL)
        return;
    double cx, cy;
    center(&cx, &cy);
    view_zoom_at(&app.view, view_permille_to_scale(&app.view, look_slider_value_at(h->rect, x)),
                 cx, cy);
    rough_frame();
}

static void scroll_grid_to(int32_t y)
{
    struct gfx_rect area = ui_grid_area();
    int32_t content = ui_grid_content_height();
    struct look_scrollbar sb = {
        .rect = gfx_rect_make(area.x + area.w - LOOK_SCROLLBAR_SIZE - 2, area.y + 2,
                              LOOK_SCROLLBAR_SIZE, area.h - 4),
        .vertical = true, .total = content, .visible = area.h, .position = app.grid_scroll,
    };
    app.grid_scroll = (int32_t)look_scrollbar_position_at(&sb, y - app.scroll_grab);
    dirty = true;
}

static void on_left_press(const struct input_event *e, const struct hit *h)
{
    if (app.dialog != DIALOG_NONE) {
        if (h != NULL && h->kind == HIT_DIALOG_OK) {
            bool del = app.dialog == DIALOG_DELETE;
            app.dialog = DIALOG_NONE;
            if (del)
                delete_confirmed();
        } else if (h != NULL && h->kind == HIT_DIALOG_CANCEL) {
            app.dialog = DIALOG_NONE;
        }
        dirty = true;
        return;
    }
    if (app.menu_open) {
        app.menu_open = false;
        dirty = true;
        if (h != NULL && h->kind == HIT_MENU_ITEM && app.menu[h->index].enabled)
            app_command(app.menu[h->index].command);
        return;
    }
    if (h == NULL)
        return;
    switch (h->kind) {
    case HIT_COMMAND:
        if (h->command == CMD_MENU)
            command_menu(h->rect.x + h->rect.w - 270, h->rect.y + h->rect.h + 4);
        else
            app_command(h->command);
        return;
    case HIT_SLIDER:
        app.slider_drag = true;
        slider_to(e->x);
        return;
    case HIT_STRIP:
        go(h->index);
        return;
    case HIT_TILE:
        go(h->index);
        app.mode = MODE_PHOTO;
        invalidate();
        return;
    case HIT_SCROLLBAR:
        app.scroll_drag = true;
        app.scroll_grab = 20;
        scroll_grid_to(e->y);
        return;
    case HIT_PICTURE: {
        bool double_click = e->time_ms - app.last_click_ms < DOUBLE_CLICK_MS &&
                            e->x - app.last_click_x < 6 && app.last_click_x - e->x < 6 &&
                            e->y - app.last_click_y < 6 && app.last_click_y - e->y < 6;
        app.last_click_ms = double_click ? 0 : e->time_ms;
        app.last_click_x = e->x;
        app.last_click_y = e->y;
        if (double_click) {
            /* Fit <-> 100 %, at the pointer. */
            if (app.view.fitted && app.view.scale < 0.999)
                zoom_animated(1.0, e->x, e->y);
            else
                zoom_animated(view_fit_scale(&app.view), e->x, e->y);
            return;
        }
        app.dragging = true;
        app.drag_moved = false;
        app.drag_x = e->x;
        app.drag_y = e->y;
        return;
    }
    default:
        return;
    }
}

static void on_wheel(const struct input_event *e, const struct hit *h)
{
    if (app.menu_open || app.dialog != DIALOG_NONE)
        return;
    if (app.mode == MODE_GRID) {
        app.grid_scroll -= e->wheel * 90;
        dirty = true;
        return;
    }
    if (h != NULL && h->kind == HIT_STRIP) {
        step(e->wheel > 0 ? -1 : 1);
        return;
    }
    if (h == NULL || h->kind != HIT_PICTURE)
        return;
    bool zoom = prefs.wheel_zooms || (e->modifiers & MOD_CTRL);
    if (!zoom) {
        step(e->wheel > 0 ? -1 : 1);
        return;
    }
    double s = app.zoom_anim ? app.zoom_to : app.view.scale;
    for (int i = 0; i < (e->wheel > 0 ? e->wheel : -e->wheel); i++)
        s = e->wheel > 0 ? s * 1.2 : s / 1.2;
    struct view probe = app.view;
    view_zoom_at(&probe, s, e->x, e->y);     /* (clamped) */
    zoom_animated(probe.scale, e->x, e->y);
}

static void on_pointer(const struct input_event *e)
{
    bool moved = e->x != app.mouse_x || e->y != app.mouse_y;
    int32_t dx = e->x - app.mouse_x, dy = e->y - app.mouse_y;
    app.mouse_x = e->x;
    app.mouse_y = e->y;
    if (moved && !app.immersive && !app.slideshow) {
        bool was = ui_chrome_visible();
        app.chrome_until = uptime_ms() + (uint64_t)prefs.toolbar_hide_ms;
        if (!was)
            dirty = true;
    }
    const struct hit *h = ui_hit_at(e->x, e->y);
    struct hit none = { .kind = HIT_NONE };
    struct hit now = h != NULL ? *h : none;
    if (now.kind != app.hover.kind || now.command != app.hover.command ||
        now.index != app.hover.index) {
        app.hover = now;
        dirty = true;
    }
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool right_down = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);
    if (left_down)
        on_left_press(e, h);
    if (left_up) {
        app.dragging = app.slider_drag = app.scroll_drag = false;
    }
    if (moved && (e->buttons & BUTTON_LEFT)) {
        if (app.dragging) {
            view_pan(&app.view, dx, dy);
            app.drag_moved = true;
            rough_frame();
        } else if (app.slider_drag) {
            slider_to(e->x);
        } else if (app.scroll_drag) {
            scroll_grid_to(e->y);
        }
    }
    if (right_down && app.dialog == DIALOG_NONE) {
        if (h != NULL && h->kind == HIT_TILE)
            go(h->index);
        if (app.current >= 0)
            command_menu(e->x, e->y);
    }
    if (e->wheel != 0)
        on_wheel(e, h);
    if ((e->changed & BUTTON_BACK) && (e->buttons & BUTTON_BACK))
        app_command(CMD_PREV);
    if ((e->changed & BUTTON_FORWARD) && (e->buttons & BUTTON_FORWARD))
        app_command(CMD_NEXT);
}

/* ---------------------------------------------------------- the loop -- */

static uint64_t earliest(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

/* How long the loop may sleep before something is due. */
static uint64_t next_timeout(void)
{
    uint64_t now = uptime_ms(), t = loader_tick();
    t = earliest(t, anim_wait(&app.anim, now));
    /* A zoom in progress needs no timer: it moves on the desktop's frame
     * callbacks (run()), once per refresh of the screen. */
    if (app.rough)
        t = earliest(t, app.refine_at > now ? app.refine_at - now : 0);
    if (app.chrome_until > now)
        t = earliest(t, app.chrome_until - now + 1);
    if (app.toast_until > now)
        t = earliest(t, app.toast_until - now + 1);
    if (app.slideshow && app.slideshow_next != UINT64_MAX)
        t = earliest(t, app.slideshow_next > now ? app.slideshow_next - now : 0);
    const struct cache_entry *e = loader_entry(app.current);
    if (app.current >= 0 && app.mode == MODE_PHOTO &&
        (e == NULL || e->state == ENTRY_LOADING || e->state == ENTRY_WAITING))
        t = earliest(t, 120);           /* the loading bar moves */
    return t;
}

/* What the picture layer shows, to notice when it must be redrawn. */
struct shown {
    int index, state;
    const void *preview;
    uint32_t frame;
};

static struct shown shown_now(void)
{
    struct shown s = { app.current, -1, NULL, 0 };
    const struct cache_entry *e = loader_entry(app.current);
    if (e != NULL)
        s.state = e->state;
    s.preview = loader_preview(app.current);
    if (app.anim.active)
        s.frame = app.anim.gif.frame + 1;
    return s;
}

static void timers(void)
{
    uint64_t now = uptime_ms();
    zoom_step();
    if (app.rough && !app.zoom_anim && !app.dragging && !app.slider_drag && now >= app.refine_at) {
        app.rough = false;
        invalidate();
    }
    if (anim_tick(&app.anim, now))
        invalidate();
    /* A slideshow skips what can't be shown, quickly (unless nothing can). */
    static int failed_in_a_row;
    if (app.slideshow && app.slideshow_next != UINT64_MAX) {
        const struct cache_entry *e = loader_entry(app.current);
        if (e != NULL && e->state == ENTRY_READY)
            failed_in_a_row = 0;
        if (e != NULL && e->state == ENTRY_FAILED && failed_in_a_row < app.folder.count &&
            app.slideshow_next > now + 400)
            app.slideshow_next = now + 400;
    }
    if (app.slideshow && app.slideshow_next != UINT64_MAX && now >= app.slideshow_next) {
        /* Only move on once the shown one is there (slow decodes). */
        const struct cache_entry *e = loader_entry(app.current);
        if (e != NULL && e->state == ENTRY_FAILED)
            failed_in_a_row++;
        if (e == NULL || e->state == ENTRY_READY || e->state == ENTRY_FAILED) {
            int next;
            if (prefs.slideshow_shuffle && app.folder.count > 2) {
                next = (int)((now * 2654435761u) % (uint64_t)app.folder.count);
                if (next == app.current)
                    next = (next + 1) % app.folder.count;
            } else {
                next = nav_step(app.current, app.folder.count, 1, true);
            }
            go(next);
        }
        app.slideshow_next = uptime_ms() + (uint64_t)prefs.slideshow_seconds * 1000;
    }
    /* Bars that just timed out, toasts that ended, a moving loading bar. */
    static bool chrome_was;
    bool chrome = ui_chrome_visible();
    if (chrome != chrome_was)
        dirty = true;
    chrome_was = chrome;
    static uint64_t toast_shown;
    if (app.toast_until != toast_shown && now >= app.toast_until) {
        toast_shown = app.toast_until;
        dirty = true;
    }
    const struct cache_entry *e = loader_entry(app.current);
    if (app.current >= 0 && (e == NULL || e->state == ENTRY_LOADING))
        dirty = true;
    action_reap_children();
}

static int run(void)
{
    struct shown before = shown_now();
    dirty = true;
    bool animating = false;
    while (!app.quit) {
        if (dirty) {
            maybe_animate();
            sync_view();
            ui_draw();
            dirty = false;
        }
        /* The zoom animation draws on frame callbacks (WM_EVENT_FRAME):
         * one step per frame the screen shows, placed by the time - smooth
         * at any refresh rate, and nothing while the window is hidden. */
        if (app.zoom_anim != animating) {
            animating = app.zoom_anim;
            wm_window_animate(app.window, animating);
        }
        int handles[WM_WAIT_EXTRA_MAX];
        size_t n = loader_wait_handles(handles, WM_WAIT_EXTRA_MAX);
        uint32_t ready[WM_WAIT_EXTRA_MAX];
        struct wm_event e;
        int r = wm_wait_event_any(&e, next_timeout(), handles, n, ready);
        /* Handle this and every other waiting event before drawing. */
        for (int k = 0; r == 1 && k < 200; k++) {
            if (e.type == WM_EVENT_GONE)
                return -EPIPE;
            if (e.type == WM_EVENT_CLOSE)
                app.quit = true;
            else if (e.type == WM_EVENT_KEY)
                on_key(&e.input);
            else if (e.type == WM_EVENT_POINTER)
                on_pointer(&e.input);
            else if (e.type == WM_EVENT_RESIZE || e.type == WM_EVENT_VISIBLE ||
                     e.type == WM_EVENT_FOCUS)
                invalidate();
            else if (e.type == WM_EVENT_FRAME)
                dirty = true;           /* the next zoom step */
            r = wm_wait_event_any(&e, 0, handles, n, ready);
        }
        if (r < 0 && r != -EAGAIN && r != -ETIMEDOUT)
            return r;
        if (loader_poll())
            dirty = true;
        timers();
        struct shown after = shown_now();
        if (memcmp(&after, &before, sizeof after) != 0) {
            before = after;
            invalidate();
        }
    }
    return 0;
}

/* ------------------------------------------------------------ scenes -- */

int photos_scene(int which, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    if (which < 0 || which >= PHOTOS_SCENE_COUNT)
        return -EINVAL;
    if (gfx_surface_alloc(out, 960, 640) < 0)
        return -ENOMEM;
    memset(&app, 0, sizeof app);
    app.current = -1;
    app.anim.index = -1;
    app.target = out;
    prefs.wheel_zooms = true;
    prefs.wrap = true;
    prefs.smooth = true;
    loader_scene_begin();
    int mountains = 7;
    int r = photos_scene_fill(&app.folder, mountains);
    if (r == 0) {
        app.current = mountains;
        folder_path(&app.folder, mountains, app.path, sizeof app.path);
        app.chrome_until = UINT64_MAX;
        app.filmstrip_open = which != PHOTOS_SCENE_GRID;
        app.info_open = which == PHOTOS_SCENE_INFO;
        app.mode = which == PHOTOS_SCENE_GRID ? MODE_GRID : MODE_PHOTO;
        sync_view();
        if (which == PHOTOS_SCENE_MENU) {
            ui_draw();                      /* the hits, for the menu's place */
            command_menu(560, 120);
        }
        if (which == PHOTOS_SCENE_DELETE)
            command_delete();
        sync_view();
        ui_draw();
    }
    loader_shutdown();
    ui_free();
    folder_free(&app.folder);
    memset(&app, 0, sizeof app);
    if (r < 0)
        gfx_surface_free(out);
    return r;
}

/* --------------------------------------------------------- arguments -- */

/* What to show: a folder, or a file and its folder. 0 or -errno. */
static int open_argument(const char *argument)
{
    char cwd[FILE_PATH_MAX], full[FILE_PATH_MAX];
    if (argument[0] != '/' && getcwd(cwd, sizeof cwd) >= 0)
        snprintf(full, sizeof full, "%s%s%s", cwd, strcmp(cwd, "/") == 0 ? "" : "/", argument);
    else
        strlcpy(full, argument, sizeof full);
    struct file_info info;
    int err = file_stat(full, &info);
    if (err < 0)
        return err;
    if (info.type == FILE_TYPE_DIR) {
        err = folder_read(&app.folder, full);
        if (err < 0 && app.folder.count == 0)
            return err;
        return 0;
    }
    char folder[FILE_PATH_MAX];
    const char *name;
    if (!path_split(full, folder, sizeof folder, &name))
        return -EINVAL;
    if (folder_read(&app.folder, folder) < 0 || folder_find(&app.folder, name) < 0) {
        /* Not listable, or not a picture extension: just this file. */
        folder_free(&app.folder);
        strlcpy(app.folder.path, folder, sizeof app.folder.path);
        if (folder_insert(&app.folder, name) < 0)
            return -ENOMEM;
        app.single = !photo_extension(name);
    }
    app.current = folder_find(&app.folder, name);
    return 0;
}

static void usage(void)
{
    printf("usage: imgview [FILE | FOLDER]   Photos: look at pictures (BMP, PNG, JPEG, GIF)\n"
           "       imgview --selftest [big] [--golden-out DIR]\n"
           "                                 check the decoders, views and cache\n"
           "       imgview --bench           time decoding big pictures\n");
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--worker") == 0)
        return worker_main(argv[2]);
    if (argc == 5 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "save") == 0)
        return photos_save_only(argv[3], argv[4]);
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        bool big = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "big") == 0) {
                big = true;
            } else if (!golden_option(argc, argv, &i)) {
                usage();
                return 2;
            }
        }
        return photos_selftest(big);
    }
    if (argc == 2 && strcmp(argv[1], "--bench") == 0)
        return photos_bench();
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        usage();
        return 2;
    }
    memset(&app, 0, sizeof app);
    app.current = -1;
    app.anim.index = -1;
    settings_load_prefs();
    app.info_open = prefs.info_pane;
    app.filmstrip_open = prefs.filmstrip;
    int err = open_argument(argc == 2 ? argv[1] : "/res");
    if (err < 0) {
        printf("imgview: %s: %s\n", argc == 2 ? argv[1] : "/res", error_name(err));
        return 1;
    }
    if (app.current < 0 && app.folder.count > 0)
        app.current = 0;

    app.window = wm_window_open(APP_NAME, 960, 640, WM_FLAG_RESIZABLE, "image", &err);
    if (app.window == NULL) {
        printf("imgview: can't open a window: %s\n", error_name(err));
        folder_free(&app.folder);
        return 1;
    }
    loader_init("imgview");
    loader_set_folder(&app.folder);
    if (app.current >= 0) {
        int first = app.current;
        app.current = -1;
        go(first);
    } else {
        app.mode = app.folder.count > 0 ? MODE_GRID : MODE_PHOTO;
        set_title();
    }
    show_chrome();
    int status = run();
    anim_stop(&app.anim);
    loader_shutdown();
    ui_free();
    wm_window_close(app.window);
    folder_free(&app.folder);
    if (settings != NULL)
        settings_close(settings);
    if (status == -EPIPE && wm_standalone())
        printf("imgview: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return 0;
}
