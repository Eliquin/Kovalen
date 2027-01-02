/*
 * main.c - Photos: arguments, settings, and the app's update - what every
 * key, click, menu choice, agent action, timer and helper's message does.
 *
 *   imgview [FILE | FOLDER]      a picture (its folder's others a click
 *                                away), a folder, or /res
 *   imgview --selftest [big] [--golden-out DIR]
 *                                check the decoders, the view, the cache,
 *                                the window (its pictures saved in DIR)
 *   imgview --bench              decode speed of big pictures
 *   imgview --worker PORT        (internal) a decoding helper, worker.c
 *
 * KEYS
 *   Left / Right, PgUp / PgDn    previous / next picture (Left and Right
 *                                pan instead while zoomed in; Ctrl+Left
 *                                and Ctrl+Right always go)
 *   Home / End                   first / last picture
 *   + / -, Ctrl+= / Ctrl+-, Ctrl+wheel   zoom in / out
 *   Ctrl+0 (or 0)                fit to the window
 *   Ctrl+1 (or 1)                actual size (100 %)
 *   Up / Down                    pan (Shift: further)
 *   Ctrl+R, Ctrl+Shift+R         rotate right, left
 *   H, V                         flip horizontally, vertically
 *   Ctrl+S                       save the rotation
 *   Ctrl+C, Ctrl+Shift+C         copy the picture, copy its path
 *   Delete                       move to the Trash (asks first)
 *   I, Alt+Enter                 information pane
 *   F                            filmstrip
 *   G                            all photos (the grid); Enter opens one
 *   Ctrl+F                       search the folder (in the grid)
 *   E                            open in Paint
 *   Space                        pause / play an animation or slideshow
 *   F5                           slideshow       F11  full screen
 *   Menu key                     the picture's menu
 *   Ctrl+W, Q                    close Photos
 *   Esc                          leave the menu, dialog, slideshow, full
 *                                screen or grid - else close Photos
 * MOUSE
 *   wheel                        zoom at the pointer (a setting makes it
 *                                go to the next / previous picture);
 *                                sideways: pan
 *   drag                         pan          double-click  fit <-> 100 %
 *   right-click                  the menu     side buttons  previous/next
 *
 * The window is described by ui.c for Kovalen UI (kui); kui sends every
 * element's message here (update), and after each one after_update keeps
 * the rest in step: the view with the picture element's size, the GIF's
 * playing, the one timer for whatever is due next (a refine, the bars
 * hiding, a toast ending, the slideshow, a frame, the loading bar), the
 * watches on the decoding helpers' ports, and the title bar. Decoding
 * never happens here: helpers do it (loader.c, worker.c).
 *
 * People and agents (docs/AGENTS.md): every command is a kui_command
 * with a name, so an agent can look and move around (next, zoom, the
 * grid, the info pane) through kui_act. What deletes, overwrites or
 * changes the person's desktop (Delete, Save rotation, Set as desktop
 * background, the delete dialog's button) is KUI_PERSON_ONLY: kui
 * refuses an agent with the rule's name, and update refuses it again.
 */
#include "photos.h"
#include "golden.h"

struct app app;
struct photos_settings prefs;

static struct settings *settings;

#define REFINE_MS       160
#define ZOOM_ANIM_MS    140
#define ZOOM_FRAME_MS   16          /* without kui_frames: about a frame    */
#define LOADING_MS      120         /* the loading bar's step               */
#define TOAST_MS        3500
#define TOAST_ERROR_MS  6000

/* ------------------------------------------------------------ settings -- */

static const char *const sort_keys[PHOTO_SORT_COUNT] = { "name", "date", "size" };

static void prefs_defaults(void)
{
    prefs = (struct photos_settings){
        .wheel_zooms = true, .wrap = true, .smooth = true, .filmstrip = false,
        .info_pane = false, .menubar = true, .slideshow_seconds = 4,
        .slideshow_shuffle = false, .toolbar_hide_ms = 2500, .sort = PHOTO_SORT_NAME,
        .descending = false,
    };
}

void settings_load_prefs(void)
{
    prefs_defaults();
    settings = settings_open("imgview");
    if (settings == NULL)
        return;
    const char *wheel = settings_get_string(settings, "mouse", "wheel", "zoom");
    prefs.wheel_zooms = strcmp(wheel, "navigate") != 0;
    prefs.wrap = settings_get_bool(settings, "navigation", "wrap", true);
    prefs.smooth = settings_get_bool(settings, "view", "smooth", true);
    prefs.filmstrip = settings_get_bool(settings, "view", "filmstrip", false);
    prefs.info_pane = settings_get_bool(settings, "view", "info", false);
    prefs.menubar = settings_get_bool(settings, "view", "menubar", true);
    prefs.toolbar_hide_ms = (int)settings_get_int_in(settings, "view", "toolbar_hide_ms", 2500,
                                                     500, 60000);
    prefs.slideshow_seconds = (int)settings_get_int_in(settings, "slideshow", "seconds", 4, 1,
                                                       3600);
    prefs.slideshow_shuffle = settings_get_bool(settings, "slideshow", "shuffle", false);
    const char *sort = settings_get_string(settings, "grid", "sort", "name");
    for (int k = 0; k < PHOTO_SORT_COUNT; k++)
        if (strcmp(sort, sort_keys[k]) == 0)
            prefs.sort = k;
    prefs.descending = settings_get_bool(settings, "grid", "descending", false);
}

void settings_save_prefs(void)
{
    if (settings == NULL || app.scene)
        return;
    settings_set_string(settings, "mouse", "wheel", prefs.wheel_zooms ? "zoom" : "navigate");
    settings_set_bool(settings, "view", "filmstrip", prefs.filmstrip);
    settings_set_bool(settings, "view", "info", prefs.info_pane);
    settings_set_bool(settings, "view", "menubar", prefs.menubar);
    settings_set_string(settings, "grid", "sort", sort_keys[prefs.sort]);
    settings_set_bool(settings, "grid", "descending", prefs.descending);
    int err = settings_save(settings);
    if (err < 0)
        app_toast(true, "Your Photos settings couldn't be saved: %s.", error_name(err));
}

/* ------------------------------------------------------------- helpers -- */

uint64_t app_now(void)
{
    return app.scene ? app.scene_now : uptime_ms();
}

void app_toast(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.toast, sizeof app.toast, format, args);
    va_end(args);
    app.toast_error = error;
    app.toast_until = app_now() + (error ? TOAST_ERROR_MS : TOAST_MS);
}

static void show_message(const char *title, const char *text)
{
    strlcpy(app.dialog_title, title, sizeof app.dialog_title);
    strlcpy(app.dialog_text, text, sizeof app.dialog_text);
    app.dialog = DIALOG_MESSAGE;
    app.generation++;
}

const struct picture *app_picture(void)
{
    const struct cache_entry *e = loader_entry(app.current);
    return e != NULL && e->state == ENTRY_READY ? &e->picture : NULL;
}

bool app_has_neighbour(int by)
{
    if (app.single || app.folder.count < 2 || app.current < 0)
        return false;
    return nav_step(app.current, app.folder.count, by, prefs.wrap) >= 0;
}

bool app_chrome_visible(void)
{
    if (app.immersive || app.slideshow)
        return app.menu_open || app.chrome_until > app_now();
    return app.mode == MODE_GRID || app.menu_open || app.dialog != DIALOG_NONE ||
           app.current < 0 || app.pointer_away || app.chrome_until > app_now();
}

bool app_pane_shown(void)
{
    return app.info_open && !app.immersive && !app.slideshow && app.mode == MODE_PHOTO;
}

bool app_strip_shown(void)
{
    return app.filmstrip_open && !app.immersive && !app.slideshow && app.mode == MODE_PHOTO &&
           app.folder.count > 1 && !app.single;
}

/* Is `name` matched by the grid's search (any case)? */
static bool filter_matches(const char *name)
{
    size_t n = strlen(app.filter);
    if (n == 0)
        return true;
    for (const char *p = name; *p != '\0'; p++) {
        size_t i = 0;
        while (i < n && p[i] != '\0') {
            char a = p[i], b = app.filter[i];
            if (a >= 'A' && a <= 'Z')
                a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = (char)(b - 'A' + 'a');
            if (a != b)
                break;
            i++;
        }
        if (i == n)
            return true;
    }
    return false;
}

void app_shown_update(void)
{
    app.shown_stale = false;
    if (app.folder.count > app.shown_capacity) {
        int *grown = realloc(app.shown, (size_t)app.folder.count * sizeof *grown);
        if (grown == NULL) {
            /* No memory for the list: show none, say so, try again later. */
            app.shown_count = 0;
            app.shown_stale = true;
            app_toast(true, "There isn't enough memory to list the pictures.");
            return;
        }
        app.shown = grown;
        app.shown_capacity = app.folder.count;
    }
    app.shown_count = 0;
    for (int i = 0; i < app.folder.count; i++)
        if (filter_matches(app.folder.names[i]))
            app.shown[app.shown_count++] = i;
}

/* The picture must be drawn again (its layer is stale). */
static void invalidate(void)
{
    app.layer_valid = false;
    app.picture_version++;
}

static void show_chrome(void)
{
    app.chrome_until = app_now() + (uint64_t)prefs.toolbar_hide_ms;
}

static kui_ui *ui_of_app(void)
{
    return app.kui != NULL ? kui_app_ui(app.kui) : NULL;
}

/* "Sunset.jpg - Photos", cut (on a character's edge) to the title bar's
 * limit. */
static void sync_title(void)
{
    char title[KUI_TITLE_MAX];
    if (app.current >= 0) {
        const char *suffix = " - " APP_NAME;
        size_t room = sizeof title - strlen(suffix) - 1;
        const char *name = path_name(app.path);
        size_t n = strlen(name);
        if (n > room) {
            n = room;
            while (n > 0 && ((unsigned char)name[n] & 0xC0) == 0x80)
                n--;
        }
        snprintf(title, sizeof title, "%.*s%s", (int)n, name, suffix);
    } else {
        strlcpy(title, APP_NAME, sizeof title);
    }
    if (strcmp(title, app.title) == 0 || app.kui == NULL)
        return;
    if (kui_set_title(app.kui, title) < 0)
        (void)kui_set_title(app.kui, APP_NAME);     /* (a name it refused) */
    strlcpy(app.title, title, sizeof app.title);
}

/* ---------------------------------------------------------- the view -- */

/* The size of what is shown now: the picture, or a stand-in for it. */
static bool shown_size(int32_t *w, int32_t *h)
{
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
    const struct gfx_surface *preview = loader_preview(app.current);
    if (preview != NULL) {
        *w = preview->width;
        *h = preview->height;
        return true;
    }
    return false;
}

/* Keep the view in step with the picture element and the picture's size. */
static void sync_view(void)
{
    if (app.area_w <= 0 || app.area_h <= 0)
        return;
    int32_t w, h;
    if (app.current >= 0 && shown_size(&w, &h) && (w != app.view_for_w || h != app.view_for_h)) {
        if (app.view_for_w > 0 && !app.view.fitted) {
            /* A stand-in became the real thing: same view, new units. */
            double r = (double)w / app.view_for_w;
            app.view.image_w = w;
            app.view.image_h = h;
            app.view.scale /= r;
            app.view.cx *= r;
            app.view.cy *= r;
            view_resize(&app.view, app.area_w, app.area_h);
        } else {
            view_init(&app.view, w, h, app.area_w, app.area_h);
            app.view.turn = app.turn;
            view_fit(&app.view);
        }
        app.view_for_w = w;
        app.view_for_h = h;
        invalidate();
    }
    if (app.view.area_w != app.area_w || app.view.area_h != app.area_h) {
        view_resize(&app.view, app.area_w, app.area_h);
        invalidate();
    }
}

/* A rough frame now, a smooth one when things settle. */
static void rough_frame(void)
{
    app.rough = true;
    app.refine_at = app_now() + REFINE_MS;
    invalidate();
}

static void zoom_animated(double to, double px, double py)
{
    app.zoom_from = app.view.scale;
    app.zoom_to = to;
    app.zoom_px = px;
    app.zoom_py = py;
    app.zoom_start = app_now();
    app.zoom_anim = true;
    rough_frame();
}

static void zoom_step(void)
{
    if (!app.zoom_anim)
        return;
    uint64_t t = app_now() - app.zoom_start;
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
    int32_t w = app.area_w > 0 ? app.area_w : WINDOW_W, h = app.area_h > 0 ? app.area_h : WINDOW_H;
    loader_set_current(index, w, h);
    if (app.slideshow && app.slideshow_next != UINT64_MAX)
        app.slideshow_next = app_now() + (uint64_t)prefs.slideshow_seconds * 1000;
    invalidate();
}

static void step(int by)
{
    if (app.single || app.current < 0)
        return;
    int to = nav_step(app.current, app.folder.count, by, prefs.wrap || app.slideshow);
    if (to >= 0)
        go(to);
}

/* The grid's selection moved: its tile in sight. */
static void reveal_current(void)
{
    kui_ui *ui = ui_of_app();
    if (ui == NULL || app.current < 0)
        return;
    if (app.shown_stale)
        app_shown_update();
    for (int i = 0; i < app.shown_count; i++)
        if (app.shown[i] == app.current) {
            (void)kui_list_reveal(ui, ui_grid_id(), (uint32_t)i);
            return;
        }
}

/* Show picture `name` (or the same position) after the folder changed. */
static void after_folder_change(const char *name, int keep)
{
    loader_set_folder(&app.folder);
    app.shown_stale = true;
    app.thumbs_version++;
    int at = name != NULL ? folder_find(&app.folder, name) : -1;
    if (at < 0)
        at = keep < app.folder.count ? keep : app.folder.count - 1;
    app.current = -1;
    if (at >= 0) {
        go(at);
    } else {
        app.path[0] = '\0';
        invalidate();
    }
}

/* The list isn't the whole folder (audit 18 L6, K1887): say so, rather
 * than let the person think the pictures past it aren't there. */
static void say_if_incomplete(void)
{
    if (app.folder.truncated)
        app_toast(true, "This folder holds more pictures than Photos lists: it shows the "
                  "first %d.", app.folder.count);
    else if (app.folder.read_error < 0)
        app_toast(true, "The folder couldn't be read whole (%s): some pictures may be "
                  "missing.", error_name(app.folder.read_error));
}

/* The window came to the front: read the folder again, cheaply, and show
 * what changed meanwhile - pictures added, removed or rewritten by
 * another program (audit 18 M7). Nothing happens when nothing changed,
 * and it is done at most every two seconds. */
static void rescan_folder(void)
{
    if (app.scene || app.single || app.folder.path[0] == '\0' || app.dialog != DIALOG_NONE)
        return;
    uint64_t now = app_now();
    if (app.rescanned_ms != 0 && now - app.rescanned_ms < 2000)
        return;
    app.rescanned_ms = now;
    struct folder fresh;
    int changed = folder_rescan(&app.folder, &fresh, prefs.sort, prefs.descending);
    if (changed <= 0)
        return;                         /* the same, or unreadable: keep it */
    char keep_name[FILE_NAME_MAX];
    strlcpy(keep_name, app.current >= 0 ? app.folder.names[app.current] : "", sizeof keep_name);
    int keep = app.current;
    loader_set_folder(NULL);
    anim_stop(&app.anim);
    folder_free(&app.folder);
    app.folder = fresh;
    say_if_incomplete();
    after_folder_change(keep_name[0] != '\0' ? keep_name : NULL, keep < 0 ? 0 : keep);
}

/* Read the folder again, showing `name` (or the same position). */
static void reload_folder(const char *name)
{
    char folder[FILE_PATH_MAX], keep_name[FILE_NAME_MAX];
    strlcpy(folder, app.folder.path, sizeof folder);
    strlcpy(keep_name, name != NULL ? name : "", sizeof keep_name);
    int keep = app.current;
    loader_set_folder(NULL);
    anim_stop(&app.anim);
    int err = folder_read(&app.folder, folder);
    if (err < 0)
        app_toast(true, "The folder couldn't be read again: %s.", error_name(err));
    else if (folder_sort(&app.folder, prefs.sort, prefs.descending) < 0)
        app_toast(true, "There isn't enough memory to put the pictures in order.");
    else
        say_if_incomplete();
    after_folder_change(keep_name[0] != '\0' ? keep_name : NULL, keep);
}

/* The folder in a new order (the grid's drop-down): the same picture
 * stays shown. */
static void sort_folder(int key, bool descending)
{
    if (key < 0 || key >= PHOTO_SORT_COUNT)
        return;
    if (key == prefs.sort && descending == prefs.descending)
        return;
    char name[FILE_NAME_MAX];
    strlcpy(name, app.current >= 0 ? app.folder.names[app.current] : "", sizeof name);
    int keep = app.current;
    loader_set_folder(NULL);
    anim_stop(&app.anim);
    if (folder_sort(&app.folder, key, descending) < 0) {
        app_toast(true, "There isn't enough memory to put the pictures in order.");
    } else {
        prefs.sort = key;
        prefs.descending = descending;
        settings_save_prefs();
    }
    after_folder_change(name[0] != '\0' ? name : NULL, keep);
    reveal_current();
}

/* Start animating the shown GIF once its first frame is decoded. */
static void maybe_animate(void)
{
    if (app.anim.active || anim_loading(&app.anim) || app.current < 0 || app.scene)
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
    if (index < 0)
        return;
    /* What the dialog named, or nothing: the slideshow pauses under a
     * dialog, but the folder can still change (a file renamed or removed
     * elsewhere makes the indexes move). */
    if (index != app.delete_index || strcmp(app.path, app.delete_path) != 0) {
        show_message("Nothing was deleted", "The picture shown changed while you were asked, "
                     "so nothing was deleted. Press Delete again to delete this one.");
        return;
    }
    anim_stop(&app.anim);
    if (!action_delete(app.path, message, sizeof message)) {
        show_message("Can't delete", message);
        return;
    }
    app_toast(false, "%s", message);
    folder_remove(&app.folder, index);
    loader_removed(index);
    app.shown_stale = true;
    app.thumbs_version++;
    app.current = -1;
    if (app.folder.count == 0) {
        app.path[0] = '\0';
        invalidate();
        return;
    }
    go(index < app.folder.count ? index : app.folder.count - 1);
}

/* ---------------------------------------------------------- commands -- */

static bool can_turn(void)
{
    return app_picture() != NULL || (app.anim.active && app.anim.index == app.current);
}

bool command_enabled(enum command c)
{
    bool have = app_picture() != NULL, one = app.current >= 0;
    bool desktop = app.scene || !wm_standalone();
    bool photo = app.mode == MODE_PHOTO;
    switch (c) {
    case CMD_PREV:          return app_has_neighbour(-1);
    case CMD_NEXT:          return app_has_neighbour(1);
    case CMD_FIRST:
    case CMD_LAST:          return one && !app.single && app.folder.count > 1;
    case CMD_ZOOM_IN:
    case CMD_ZOOM_OUT:
    case CMD_FIT:
    case CMD_ACTUAL:
    case CMD_TOGGLE_FIT:    return photo && can_turn();
    case CMD_ROTATE_RIGHT:
    case CMD_ROTATE_LEFT:
    case CMD_FLIP:
    case CMD_FLIP_V:        return can_turn();
    case CMD_SAVE_TURN:     return have && !turn_is_none(app.turn);
    case CMD_COPY:          return have;
    case CMD_COPY_PATH:     return one;
    case CMD_PAINT:
    case CMD_PROPERTIES:    return one && desktop;
    case CMD_LOCATION:      return app.folder.path[0] != '\0' && desktop;
    case CMD_BACKGROUND:    return have && desktop;
    case CMD_DELETE:        return one;
    case CMD_INFO:          return one;
    case CMD_FILMSTRIP:     return app.folder.count > 1 && !app.single;
    case CMD_GRID:          return app.folder.count > 0 && (app.mode == MODE_PHOTO || one);
    case CMD_SEARCH:        return app.folder.count > 0 && !app.single;
    case CMD_SLIDESHOW:     return app.folder.count > 0;
    case CMD_PLAY_PAUSE:    return app.anim.active || app.slideshow;
    case CMD_IMMERSIVE:
    case CMD_WHEEL_MODE:
    case CMD_MENUBAR:
    case CMD_MENU:
    case CMD_QUIT:          return true;
    case CMD_NONE:
    case CMD_COUNT:         return false;
    }
    return false;
}

bool command_checked(enum command c)
{
    switch (c) {
    case CMD_INFO:          return app.info_open;
    case CMD_FILMSTRIP:     return app.filmstrip_open;
    case CMD_GRID:          return app.mode == MODE_GRID;
    case CMD_SLIDESHOW:     return app.slideshow;
    case CMD_IMMERSIVE:     return app.immersive;
    case CMD_WHEEL_MODE:    return prefs.wheel_zooms;
    case CMD_MENUBAR:       return prefs.menubar;
    default:                return false;
    }
}

static void command_turn(int quarters, bool mirror)
{
    if (!can_turn())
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
    bool trash = action_trash_available();
    strlcpy(app.dialog_title, trash ? "Move to the Trash?" : "Delete for good?",
            sizeof app.dialog_title);
    if (trash)
        snprintf(app.dialog_text, sizeof app.dialog_text,
                 "%s will be moved to the Trash. You can restore it from the Trash in Files.",
                 path_name(app.path));
    else
        snprintf(app.dialog_text, sizeof app.dialog_text,
                 "%s will be deleted for good: there is no Trash to keep it in.",
                 path_name(app.path));
    app.dialog = DIALOG_DELETE;
    app.delete_index = app.current;
    strlcpy(app.delete_path, app.path, sizeof app.delete_path);
    app.menu_open = false;
    app.menu_title = -1;
    app.generation++;
}

static void close_popups(void)
{
    app.menu_open = false;
    app.menu_title = -1;
    app.sort_open = false;
}

/* The picture's menu at (x, y), window pixels. */
static void open_menu(int32_t x, int32_t y)
{
    close_popups();
    app.menu_x = x;
    app.menu_y = y;
    app.menu_open = true;
    app.generation++;
}

/* The menu under a button (its right edges lined up), or at the pointer. */
static void open_menu_under(kui_id button)
{
    kui_ui *ui = ui_of_app();
    struct gfx_rect r;
    if (ui != NULL && button != 0 && kui_rect_of(ui, button, &r)) {
        int32_t w = kui_scaled(MENU_WIDTH, kui_scale(ui));
        open_menu(r.x + r.w - w, r.y + r.h + 4);
        return;
    }
    open_menu(app.area_w / 2, app.area_h / 3);
}

static void spawn_or_say(const char *program, const char *option, const char *argument)
{
    char message[200];
    if (app.scene)
        return;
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
        app.slideshow_next = app_now() + (uint64_t)prefs.slideshow_seconds * 1000;
        app.chrome_until = 0;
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
    } else if (app.folder.count > 0) {
        app.mode = MODE_GRID;
        app.slideshow = false;
        reveal_current();
        kui_ui *ui = ui_of_app();
        if (ui != NULL)
            (void)kui_focus_soon(ui, ui_grid_id());
    }
    invalidate();
}

static void toggle_pref(bool *on, bool *pref)
{
    *on = !*on;
    *pref = *on;
    settings_save_prefs();
    invalidate();
}

void app_command(enum command c)
{
    const struct picture *p = app_picture();
    char message[FILE_PATH_MAX + 80];
    double cx, cy;
    center(&cx, &cy);
    if (!command_enabled(c))
        return;
    switch (c) {
    case CMD_PREV:          step(-1); break;
    case CMD_NEXT:          step(1); break;
    case CMD_FIRST:         go(0); break;
    case CMD_LAST:          go(app.folder.count - 1); break;
    case CMD_ZOOM_IN:       zoom_animated(view_step_scale(&app.view, 1), cx, cy); break;
    case CMD_ZOOM_OUT:      zoom_animated(view_step_scale(&app.view, -1), cx, cy); break;
    case CMD_FIT:
        app.zoom_anim = false;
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
    case CMD_FLIP_V:        command_turn(2, true); break;
    case CMD_SAVE_TURN:     command_save_turn(); break;
    case CMD_COPY: {
        bool ok = action_copy_image(p, app.turn, message, sizeof message);
        app_toast(!ok, "%s", message);
        break;
    }
    case CMD_COPY_PATH: {
        bool ok = action_copy_path(app.path, message, sizeof message);
        app_toast(!ok, "%s", message);
        break;
    }
    case CMD_PAINT:         spawn_or_say("paint", NULL, app.path); break;
    case CMD_LOCATION:      spawn_or_say("files", NULL, app.folder.path); break;
    case CMD_PROPERTIES:    spawn_or_say("files", "--properties", app.path); break;
    case CMD_BACKGROUND: {
        bool ok = action_set_background(p, app.turn, message, sizeof message);
        app_toast(!ok, "%s", message);
        break;
    }
    case CMD_DELETE:        command_delete(); break;
    case CMD_INFO:          toggle_pref(&app.info_open, &prefs.info_pane); break;
    case CMD_FILMSTRIP:     toggle_pref(&app.filmstrip_open, &prefs.filmstrip); break;
    case CMD_GRID:          command_grid(); break;
    case CMD_SEARCH:
        if (app.mode != MODE_GRID)
            command_grid();
        if (ui_of_app() != NULL)
            (void)kui_focus_soon(ui_of_app(), ui_filter_id());
        break;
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
    case CMD_MENUBAR:
        prefs.menubar = !prefs.menubar;
        settings_save_prefs();
        invalidate();
        break;
    case CMD_PLAY_PAUSE:
        if (app.anim.active) {
            app.anim.paused = !app.anim.paused;
            app.anim.next_ms = uptime_ms();
            app_toast(false, app.anim.paused ? "Animation paused." : "Animation playing.");
        } else if (app.slideshow) {
            app.slideshow_next = app.slideshow_next == UINT64_MAX
                ? app_now() + (uint64_t)prefs.slideshow_seconds * 1000 : UINT64_MAX;
            app_toast(false, app.slideshow_next == UINT64_MAX ? "Slideshow paused."
                                                              : "Slideshow playing.");
        }
        break;
    case CMD_MENU:          open_menu_under(0); break;
    case CMD_QUIT:
        if (app.kui != NULL)
            kui_quit(app.kui, 0);
        break;
    case CMD_NONE:
    case CMD_COUNT:         break;
    }
}

/* A command from an element: refused for an agent when it is the
 * person's alone (kui refused it already; this is the second lock). */
static void command_from(const struct kui_msg *m)
{
    if (m->value <= CMD_NONE || m->value >= CMD_COUNT)
        return;
    enum command c = (enum command)m->value;
    bool from_menu = app.menu_open || app.menu_title >= 0;
    close_popups();
    if (m->source == KUI_SOURCE_AGENT && command_info(c)->person_only)
        return;
    if (c == CMD_MENU && !from_menu) {
        open_menu_under(m->element);
        return;
    }
    app_command(c);
}

/* -------------------------------------------------------------- keys -- */

static bool escape(void)
{
    if (app.dialog != DIALOG_NONE)  { app.dialog = DIALOG_NONE; return true; }
    if (app.menu_open || app.menu_title >= 0 || app.sort_open) { close_popups(); return true; }
    if (app.slideshow)              { app.slideshow = false; invalidate(); return true; }
    if (app.immersive)              { app.immersive = false; invalidate(); return true; }
    if (app.mode == MODE_GRID && app.current >= 0) {
        app.mode = MODE_PHOTO;
        invalidate();
        return true;
    }
    return false;
}

static void pan_key(double dx, double dy)
{
    if (app.current < 0)
        return;
    view_pan(&app.view, dx, dy);
    rough_frame();
}

/* Keys no element took (keys_msg): .value the key, .last its modifiers. */
static void on_key(uint32_t key, uint32_t mods)
{
    bool ctrl = mods & KUI_MOD_CTRL, shift = mods & KUI_MOD_SHIFT, alt = mods & KUI_MOD_ALT;
    if (key == KUI_KEY_ESCAPE) {
        if (!escape())
            app_command(CMD_QUIT);
        return;
    }
    if (app.dialog != DIALOG_NONE) {
        /* Enter takes the dialog's first button (the delete, as before:
         * asked for by the person's own Delete) */
        if (key == KUI_KEY_ENTER && mods == 0) {
            bool del = app.dialog == DIALOG_DELETE;
            app.dialog = DIALOG_NONE;
            if (del)
                delete_confirmed();
        }
        return;
    }
    if (key == KUI_KEY_BACK)    { app_command(CMD_PREV); return; }
    if (key == KUI_KEY_FORWARD) { app_command(CMD_NEXT); return; }
    if (key == KUI_KEY_MENU) {
        if (app.current >= 0)
            open_menu(app.area_w / 2, app.area_h / 2);
        return;
    }
    if (app.mode == MODE_GRID) {
        /* (the grid's list has its own keys while it has the keyboard) */
        if (key == KUI_KEY_ENTER && app.current >= 0)
            command_grid();
        return;
    }
    double step_px = shift ? 300 : 60;
    switch (key) {
    case KUI_KEY_LEFT:
        if (view_all_visible(&app.view) || ctrl) app_command(CMD_PREV);
        else pan_key(step_px, 0);
        break;
    case KUI_KEY_RIGHT:
        if (view_all_visible(&app.view) || ctrl) app_command(CMD_NEXT);
        else pan_key(-step_px, 0);
        break;
    case KUI_KEY_UP:        pan_key(0, step_px); break;
    case KUI_KEY_DOWN:      pan_key(0, -step_px); break;
    case KUI_KEY_PAGE_UP:
    case KUI_KEY_BACKSPACE: app_command(CMD_PREV); break;
    case KUI_KEY_PAGE_DOWN: app_command(CMD_NEXT); break;
    case KUI_KEY_HOME:      app_command(CMD_FIRST); break;
    case KUI_KEY_END:       app_command(CMD_LAST); break;
    case KUI_KEY_SPACE:     app_command(CMD_PLAY_PAUSE); break;
    case KUI_KEY_ENTER:     if (alt) app_command(CMD_INFO); break;
    default:                break;
    }
}

/* Typed characters no element took: the one-letter keys. */
static void on_text(const char *text, uint32_t length)
{
    if (length != 1 || app.dialog != DIALOG_NONE)
        return;
    switch (text[0]) {
    case '+': case '=':     app_command(CMD_ZOOM_IN); break;
    case '-':               app_command(CMD_ZOOM_OUT); break;
    case '0':               app_command(CMD_FIT); break;
    case '1':               app_command(CMD_ACTUAL); break;
    case 'h': case 'H':     app_command(CMD_FLIP); break;
    case 'v': case 'V':     app_command(CMD_FLIP_V); break;
    case 'i': case 'I':     app_command(CMD_INFO); break;
    case 'f': case 'F':     app_command(CMD_FILMSTRIP); break;
    case 'g': case 'G':     app_command(CMD_GRID); break;
    case 'e': case 'E':     app_command(CMD_PAINT); break;
    case 'q': case 'Q':     app_command(CMD_QUIT); break;
    default:                break;
    }
}

/* ------------------------------------------------------------- mouse -- */

static void wheel_zoom(int lines, double x, double y)
{
    double s = app.zoom_anim ? app.zoom_to : app.view.scale;
    int n = lines > 0 ? lines : -lines;
    if (n > 10)
        n = 10;                         /* a wild wheel: a few steps         */
    for (int i = 0; i < n; i++)
        s = lines > 0 ? s * 1.2 : s / 1.2;
    struct view probe = app.view;
    view_zoom_at(&probe, s, x, y);      /* (clamped) */
    zoom_animated(probe.scale, x, y);
}

/* The picture element (KUI_TRACK, KUI_TELL_SIZE): x, y in its pixels. */
static void on_picture(const struct kui_msg *m)
{
    switch (m->what) {
    case KUI_WHAT_SIZE:
        app.area_w = (int32_t)m->value;
        app.area_h = (int32_t)m->last;
        if (app.current >= 0 && app.area_w > 0 && app.area_h > 0)
            loader_set_current(app.current, app.area_w, app.area_h);
        return;
    case KUI_WHAT_HOVER:
        if (!app.dragging) {
            app.pointer_away = false;
            show_chrome();
        }
        return;
    case KUI_WHAT_LEAVE:
        app.pointer_away = true;
        return;
    case KUI_WHAT_DOWN:
        close_popups();
        if (app.current < 0)
            return;
        if (m->last == 2) {
            /* Fit <-> 100 %, at the pointer. */
            app.dragging = false;
            if (app.view.fitted && app.view.scale < 0.999)
                zoom_animated(1.0, m->x, m->y);
            else
                zoom_animated(view_fit_scale(&app.view), m->x, m->y);
            return;
        }
        app.dragging = true;
        app.drag_x = m->x;
        app.drag_y = m->y;
        return;
    case KUI_WHAT_DRAG:
        if (app.dragging) {
            view_pan(&app.view, m->x - app.drag_x, m->y - app.drag_y);
            app.drag_x = m->x;
            app.drag_y = m->y;
            rough_frame();
        }
        return;
    case KUI_WHAT_UP:
        app.dragging = false;
        return;
    case KUI_WHAT_WHEEL: {
        if (app.current < 0)
            return;
        int lines = -(int)m->value;      /* + up: in, or the previous picture */
        if (m->last == KUI_WHEEL_SIDEWAYS) {
            pan_key(-60.0 * (double)m->value, 0);
            return;
        }
        if (prefs.wheel_zooms || (m->modifiers & KUI_MOD_CTRL))
            wheel_zoom(lines, m->x, m->y);
        else
            step(lines > 0 ? -1 : 1);
        return;
    }
    case KUI_WHAT_MENU:
        if (app.current >= 0)
            open_menu(m->x, m->y);
        return;
    default:
        return;
    }
}

/* A filmstrip thumbnail (KUI_TRACK): .value its folder index. */
static void on_strip(const struct kui_msg *m)
{
    int index = (int)m->value;
    switch (m->what) {
    case KUI_WHAT_DOWN:
    case KUI_WHAT_PRESS:            /* an agent's or the keyboard's press */
        if (index < 0 || index >= app.folder.count)
            return;
        close_popups();
        go(index);
        return;
    case KUI_WHAT_WHEEL:
        step(m->value > 0 ? 1 : -1);
        return;
    case KUI_WHAT_MENU:
        if (index < 0 || index >= app.folder.count)
            return;
        go(index);
        open_menu(m->x, m->y);
        return;
    default:
        return;
    }
}

/* The grid: a tile's own message (a click opens it, a right-click its
 * menu) and the list's (keys choose; Enter or a double-click opens). */
static int shown_at(int64_t i)
{
    if (app.shown_stale)
        app_shown_update();
    return i >= 0 && i < app.shown_count ? app.shown[i] : -1;
}

static void on_grid(const struct kui_msg *m, bool tile)
{
    int index = shown_at(m->value);
    switch (m->what) {
    case KUI_WHAT_PRESS:
        if (index < 0)
            return;
        close_popups();
        go(index);
        if (tile)
            command_grid();         /* one click opens it, as before */
        return;
    case KUI_WHAT_ACTIVATE:
        if (index < 0)
            return;
        go(index);
        command_grid();
        return;
    case KUI_WHAT_MENU:
        if (index >= 0)
            go(index);
        if (app.current >= 0)
            open_menu(m->x, m->y);
        return;
    default:
        return;
    }
}

static void on_filter(const struct kui_msg *m)
{
    if (m->what != KUI_WHAT_PRESS)
        return;
    if (m->value == KUI_EDIT_CHANGED && m->text != NULL) {
        size_t n = m->text_len < FILTER_MAX - 1 ? m->text_len : FILTER_MAX - 1;
        memcpy(app.filter, m->text, n);
        app.filter[n] = '\0';
        app.shown_stale = true;
        app.thumbs_version++;
    } else if (m->value == KUI_EDIT_SUBMIT) {
        if (app.shown_stale)
            app_shown_update();
        if (app.shown_count > 0) {
            go(app.shown[0]);
            reveal_current();
            if (ui_of_app() != NULL)
                (void)kui_focus_soon(ui_of_app(), ui_grid_id());
        }
    }
}

static void on_dialog(const struct kui_msg *m)
{
    if (m->what == KUI_WHAT_CLOSE || m->value == 0) {
        app.dialog = DIALOG_NONE;
        return;
    }
    if (m->what != KUI_WHAT_PRESS || m->value != 1)
        return;
    bool del = app.dialog == DIALOG_DELETE;
    app.dialog = DIALOG_NONE;
    /* the button is KUI_PERSON_ONLY: an agent never gets here (kui), and
     * never deletes if it did */
    if (del && m->source == KUI_SOURCE_PERSON)
        delete_confirmed();
}

/* ------------------------------------------------------ time, helpers -- */

/* What the picture layer shows, to notice when it must be redrawn. */
struct shown {
    int index, state;
    const void *preview;
    uint32_t frame, permille;
};

static struct shown shown_now(void)
{
    struct shown s = { app.current, -1, NULL, 0, 0 };
    const struct cache_entry *e = loader_entry(app.current);
    if (e != NULL) {
        s.state = e->state;
        s.permille = e->permille;
    }
    s.preview = loader_preview(app.current);
    if (app.anim.active)
        s.frame = app.anim.gif.frame + 1;
    return s;
}

static struct shown last_shown;

/* What is due now: the zoom's next step, the smooth frame, a GIF's frame,
 * the slideshow's next picture, the loading bar's step. */
static void on_tick(void)
{
    uint64_t now = app_now();
    zoom_step();
    if (app.rough && !app.zoom_anim && !app.dragging && now >= app.refine_at) {
        app.rough = false;
        invalidate();
    }
    if (anim_tick(&app.anim, uptime_ms()))
        invalidate();
    /* A dialog pauses the slideshow (audit 18 M1): the picture it asks
     * about stays shown, and gets its full time once it closes. */
    if (app.dialog != DIALOG_NONE && app.slideshow && app.slideshow_next != UINT64_MAX)
        app.slideshow_next = now + (uint64_t)prefs.slideshow_seconds * 1000;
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
        app.slideshow_next = now + (uint64_t)prefs.slideshow_seconds * 1000;
    }
    const struct cache_entry *e = loader_entry(app.current);
    if (app.current >= 0 && app.mode == MODE_PHOTO &&
        (e == NULL || (e->state != ENTRY_READY && e->state != ENTRY_FAILED)))
        app.loading_phase++;
}

static uint64_t earliest(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

/* ms until something is due (TIMEOUT_FOREVER: nothing). */
static uint64_t next_due(void)
{
    uint64_t now = app_now(), t = app.scene ? TIMEOUT_FOREVER : loader_tick();
    t = earliest(t, anim_wait(&app.anim, uptime_ms()));
    if (app.zoom_anim && !app.zoom_paced)
        t = earliest(t, ZOOM_FRAME_MS);
    if (app.rough)
        t = earliest(t, app.refine_at > now ? app.refine_at - now : 1);
    if (app.chrome_until > now && app.chrome_until != UINT64_MAX)
        t = earliest(t, app.chrome_until - now + 1);
    if (app.toast_until > now)
        t = earliest(t, app.toast_until - now + 1);
    if (app.slideshow && app.slideshow_next != UINT64_MAX)
        t = earliest(t, app.slideshow_next > now ? app.slideshow_next - now : 1);
    const struct cache_entry *e = loader_entry(app.current);
    if (app.current >= 0 && app.mode == MODE_PHOTO &&
        (e == NULL || (e->state != ENTRY_READY && e->state != ENTRY_FAILED)))
        t = earliest(t, LOADING_MS);
    return t;
}

/* While the zoom moves, it moves with the screen: kui_frames (1.2) sends
 * PM_FRAME once for every frame the desktop shows, so each step lands on
 * a refresh, none is drawn that nobody sees, and a still window asks for
 * none. If the frames can't be had, the timer (ZOOM_FRAME_MS) does it. */
static void sync_frames(void)
{
    if (app.kui == NULL)
        return;
    bool want = app.zoom_anim;
    if (want == app.zoom_paced)
        return;
    int err = kui_frames(app.kui, want ? PM_FRAME : 0);
    app.zoom_paced = want && err == 0;
}

/* One kui timer for the earliest thing due; kept when it already comes
 * sooner (it then just looks again). */
static void sync_timer(void)
{
    if (app.kui == NULL)
        return;
    uint64_t wait = next_due(), now = app_now();
    if (wait == TIMEOUT_FOREVER) {
        if (app.timer > 0)
            kui_timer_stop(app.kui, app.timer);
        app.timer = 0;
        return;
    }
    if (wait < 1)
        wait = 1;
    if (wait > 86400000)
        wait = 86400000;
    if (app.timer > 0 && app.timer_due <= now + wait)
        return;
    if (app.timer > 0)
        kui_timer_stop(app.kui, app.timer);
    int id = kui_timer_start(app.kui, PM_TICK, (uint32_t)wait, false);
    app.timer = id > 0 ? id : 0;
    app.timer_due = now + wait;
    if (id < 0)
        app_toast(true, "Photos couldn't start a timer: %s.", error_name(id));
}

/* Watch the helpers' ports (a watch fires once: armed again each time;
 * a helper's port that went away is dropped). */
static void sync_watches(void)
{
    if (app.kui == NULL || app.scene)
        return;
    int handles[4];
    size_t n = loader_wait_handles(handles, 4);
    for (size_t i = 0; i < app.watched_count; i++) {
        bool still = false;
        for (size_t k = 0; k < n; k++)
            still |= handles[k] == app.watched[i];
        if (!still && kui_app_watching(app.kui, app.watched[i]) != 0)
            (void)kui_unwatch(app.kui, app.watched[i]);
    }
    app.watched_count = 0;
    for (size_t k = 0; k < n; k++) {
        if (kui_app_watching(app.kui, handles[k]) == 0) {
            int err = kui_watch(app.kui, handles[k], PM_LOADER);
            if (err < 0) {
                app_toast(true, "Photos can't hear from its decoding helpers: %s.",
                          error_name(err));
                continue;
            }
        }
        app.watched[app.watched_count++] = handles[k];
    }
}

/* After every message: the rest kept in step. */
static void after_update(void)
{
    maybe_animate();
    sync_view();
    struct shown now = shown_now();
    if (memcmp(&now, &last_shown, sizeof now) != 0) {
        last_shown = now;
        invalidate();
    }
    if (app.shown_stale && app.mode == MODE_GRID)
        app_shown_update();
    sync_watches();
    sync_frames();
    sync_timer();
    sync_title();
    if (!app.scene)
        action_reap_children();
}

/* ------------------------------------------------------------ update -- */

static void update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    app.kui = a;
    switch (m->msg) {
    case PM_KEYS:
        if (m->what == KUI_WHAT_KEY)
            on_key((uint32_t)m->value, (uint32_t)m->last);
        else if (m->what == KUI_WHAT_TEXT && m->text != NULL)
            on_text(m->text, m->text_len);
        break;
    case PM_CLOSE:
        kui_quit(a, 0);
        break;
    case PM_CHOICES:
        if (ui_rescale(kui_scale(kui_app_ui(a))) < 0)
            app_toast(true, "The buttons' pictures couldn't be made at this size.");
        invalidate();
        app.thumbs_version++;
        break;
    case PM_PICTURE:        on_picture(m); break;
    case PM_COMMAND:
        if (m->what == KUI_WHAT_PRESS)
            command_from(m);
        break;
    case PM_MENU:
        if (m->what == KUI_WHAT_CLOSE) {
            app.menu_open = false;
            app.menu_title = -1;
        }
        break;
    case PM_MENU_TITLE: {
        /* a title: which one by its id; .value 1 opens it, 0 closes it */
        int which = -1;
        for (int i = 0; i < MENU_TITLES; i++)
            if (m->element == ui_menu_title_id(i))
                which = i;
        app.menu_open = false;
        app.sort_open = false;
        if (which >= 0) {
            app.menu_title = m->value != 0 ? which : -1;
            app.generation++;
        }
        break;
    }
    case PM_DIALOG:         on_dialog(m); break;
    case PM_STRIP:          on_strip(m); break;
    case PM_TILE:           on_grid(m, true); break;
    case PM_GRID:           on_grid(m, false); break;
    case PM_ZOOM:
        if (m->what == KUI_WHAT_PRESS && app.current >= 0 && m->value >= 0 && m->value <= 1000) {
            double cx, cy;
            center(&cx, &cy);
            app.zoom_anim = false;
            view_zoom_at(&app.view, view_permille_to_scale(&app.view, (uint32_t)m->value), cx,
                         cy);
            rough_frame();
        }
        break;
    case PM_FILTER:         on_filter(m); break;
    case PM_SORT:
        if (m->what == KUI_WHAT_CLOSE) {
            app.sort_open = false;
        } else if (m->what == KUI_WHAT_PRESS) {
            bool open = !app.sort_open;
            close_popups();
            app.sort_open = open;
            app.sort_anchor = m->element;
            app.generation++;
        }
        break;
    case PM_SORT_PICK:
        app.sort_open = false;
        if (m->what == KUI_WHAT_PRESS && m->value >= 0 && m->value < PHOTO_SORT_COUNT * 2)
            sort_folder((int)(m->value / 2), (m->value & 1) != 0);
        break;
    case PM_LOADER:
        /* a helper's port is ready (or hung up): read all of them */
        if (loader_poll())
            app.thumbs_version++;
        break;
    case PM_TICK:
        if ((int)m->value == app.timer)
            app.timer = 0;
        on_tick();
        break;
    case PM_FRAME:
        if (m->what == KUI_WHAT_FRAME && m->source == KUI_SOURCE_PROGRAM)
            zoom_step();
        break;
    case PM_SHOWN:
        if (m->source == KUI_SOURCE_PROGRAM && m->value == 1)
            rescan_folder();
        break;
    default:
        break;
    }
    after_update();
}

static int setup(kui_app *a, void *user)
{
    (void)user;
    app.kui = a;
    int r = ui_setup(kui_app_ui(a));
    if (r < 0)
        return r;
    after_update();
    return 0;
}

struct kui_app_def photos_app_def(void)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = APP_NAME, .icon = "image",
        .width = WINDOW_W, .height = WINDOW_H, .resizable = true, .view = photos_view,
        .update = update, .close_msg = PM_CLOSE, .keys_msg = PM_KEYS, .setup = setup,
        .choices_msg = PM_CHOICES, .shown_msg = PM_SHOWN,
    };
}

/* ------------------------------------------------------------ scenes -- */

#define SCENE_CLOCK 1000000u        /* the scenes' fixed time, ms           */

static void app_reset(void)
{
    free(app.shown);
    memset(&app, 0, sizeof app);
    app.current = -1;
    app.anim.index = -1;
    app.menu_title = -1;
    last_shown = (struct shown){ -2, -2, NULL, 0, 0 };
}

int photos_scene_open(kui_app **out, bool dark)
{
    *out = NULL;
    app_reset();
    prefs_defaults();
    app.scene = true;
    app.scene_now = SCENE_CLOCK;
    loader_scene_begin();
    int lighthouse = 7;
    int r = photos_scene_fill(&app.folder, lighthouse);
    if (r < 0)
        goto fail;
    app.current = lighthouse;
    folder_path(&app.folder, lighthouse, app.path, sizeof app.path);
    app.chrome_until = UINT64_MAX;
    app.shown_stale = true;
    struct kui_app_def def = photos_app_def();
    r = kui_app_create(&def, out);
    if (r < 0)
        goto fail;
    app.kui = *out;
    if (!dark) {
        struct kui_choices c = *kui_get_choices(kui_app_ui(*out));
        c.dark = false;
        r = kui_app_follow(*out, &c, kui_system_theme(false));
        if (r < 0)
            goto fail;
    }
    photos_scene_step(*out, SCENE_CLOCK);
    return 0;
fail:
    if (*out != NULL)
        kui_app_destroy(*out);
    *out = NULL;
    loader_shutdown();
    folder_free(&app.folder);
    app_reset();
    ui_free();
    return r;
}

void photos_scene_step(kui_app *a, uint64_t now)
{
    app.scene_now = now;
    kui_app_tick(a, now);
    struct kui_event e = { .size = sizeof e, .time_ms = now };
    kui_app_event(a, &e);
    kui_app_frame(a, WINDOW_W, WINDOW_H);
}

void photos_scene_close(kui_app *a)
{
    if (a != NULL)
        kui_app_destroy(a);
    anim_stop(&app.anim);
    loader_shutdown();
    ui_free();
    folder_free(&app.folder);
    app_reset();
}

/* Give the app a message as if an element sent it, then a frame. */
static void scene_poke(kui_app *a, uint32_t msg, uint32_t what, int64_t value, kui_id element)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .what = what, .value = value,
                         .element = element, .source = KUI_SOURCE_PERSON };
    kui_app_deliver(a, &m);
    photos_scene_step(a, app.scene_now);
}

int photos_scene(int which, bool dark, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    if (which < 0 || which >= PHOTOS_SCENE_COUNT)
        return -EINVAL;
    kui_app *a;
    int r = photos_scene_open(&a, dark);
    if (r < 0)
        return r;
    app.filmstrip_open = which != PHOTOS_SCENE_GRID;
    app.info_open = which == PHOTOS_SCENE_INFO;
    if (which == PHOTOS_SCENE_GRID)
        scene_poke(a, PM_COMMAND, KUI_WHAT_PRESS, CMD_GRID, 0);
    if (which == PHOTOS_SCENE_MENU)
        open_menu(560, 120);
    if (which == PHOTOS_SCENE_DELETE)
        command_delete();
    if (which == PHOTOS_SCENE_MENUBAR)     /* the menu bar is on by default */
        scene_poke(a, PM_MENU_TITLE, KUI_WHAT_PRESS, 1, ui_menu_title_id(2));
    if (which == PHOTOS_SCENE_TEXT_150) {
        /* what the runner does when the person's text size is 150% */
        struct kui_choices k = *kui_get_choices(kui_app_ui(a));
        k.text_size = 150;
        r = kui_app_follow(a, &k, kui_system_theme(dark));
        if (r < 0) {
            photos_scene_close(a);
            return r;
        }
    }
    if (which == PHOTOS_SCENE_SLIDESHOW) {
        scene_poke(a, PM_COMMAND, KUI_WHAT_PRESS, CMD_SLIDESHOW, 0);
        app.toast[0] = '\0';
        show_chrome();
    }
    invalidate();
    scene_poke(a, PM_SCENE, KUI_WHAT_PRESS, 0, 0);
    photos_scene_step(a, app.scene_now);
    if (gfx_surface_alloc(out, WINDOW_W, WINDOW_H) < 0) {
        photos_scene_close(a);
        return -ENOMEM;
    }
    kui_paint(kui_app_ui(a), out, true);
    photos_scene_close(a);
    return 0;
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
        if (folder_sort(&app.folder, prefs.sort, prefs.descending) < 0)
            return -ENOMEM;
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
    } else if (folder_sort(&app.folder, prefs.sort, prefs.descending) < 0) {
        return -ENOMEM;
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
    app_reset();
    settings_load_prefs();
    app.info_open = prefs.info_pane;
    app.filmstrip_open = prefs.filmstrip;
    int err = open_argument(argc == 2 ? argv[1] : "/res");
    if (err < 0) {
        printf("imgview: %s: %s\n", argc == 2 ? argv[1] : "/res", error_name(err));
        folder_free(&app.folder);
        return 1;
    }
    if (app.current < 0 && app.folder.count > 0)
        app.current = 0;
    say_if_incomplete();
    app.rescanned_ms = app_now();       /* just read: no re-scan on showing */
    app.shown_stale = true;
    loader_init("imgview");
    loader_set_folder(&app.folder);
    if (app.current >= 0) {
        int first = app.current;
        app.current = -1;
        go(first);
    } else {
        app.mode = app.folder.count > 0 ? MODE_GRID : MODE_PHOTO;
    }
    show_chrome();
    struct kui_app_def def = photos_app_def();
    int status = kui_run_app(&def);
    anim_stop(&app.anim);
    loader_shutdown();
    ui_free();
    folder_free(&app.folder);
    if (settings != NULL)
        settings_close(settings);
    free(app.shown);
    if (status < 0) {
        printf("imgview: can't open a window: %s\n", error_name(status));
        return 1;
    }
    return 0;
}
