/*
 * paint - the Kovalen picture editor, on Kovalen UI (kui).
 *
 *   paint                 a new, white picture ("Untitled")
 *   paint FILE            edit the picture FILE (BMP, PNG, JPEG, GIF; saved
 *                         as BMP or PNG; a new picture saved under that
 *                         name if FILE doesn't exist and its name ends in
 *                         .bmp or .png - else Save asks for a name)
 *   paint --selftest [--golden-out DIR]
 *                         test the picture core and the window, and exit
 *                         (0 = all passed; `paint --selftest big` times a
 *                         4000 x 3000 picture)
 *
 * Keys, as in the classic paint programs:
 *
 *   Ctrl+N / O / S, Ctrl+Shift+S   new / open / save / save as
 *   Ctrl+Z / Ctrl+Y (Ctrl+Shift+Z) undo / redo
 *   Ctrl+A / C / X / V, Delete     select all / copy / cut / paste / delete
 *   Ctrl+E                         picture properties (its size)
 *   Ctrl+W                         resize and skew
 *   Ctrl+Shift+X                   crop to the selection
 *   Ctrl+ + / - / 0 / 9            zoom in / out / 100% / fit
 *   Ctrl+PgUp / PgDn               zoom in / out
 *   Ctrl+G                         the pixel grid (at 400% and more)
 *   F11                            full screen (any key or click ends it)
 *   X                              swap colours 1 and 2
 *   arrows                         nudge the selection (Shift: 10 pixels);
 *                                  without one, scroll
 *   PgUp / PgDn                    scroll a page
 *   Space + drag, middle-drag      move the picture in the window
 *   Esc                            cancel what is being drawn
 *   Alt+F / E / V / I, F10         the menus; Shift+F10 or the Menu key:
 *                                  the picture's menu
 *   Ctrl+Q                         exit
 *
 * The wheel scrolls (Shift: sideways), Ctrl+wheel zooms around the
 * pointer. The right button works in colour 2 as today: it draws with
 * the pencil, brushes and shapes, fills, picks into colour 2 and zooms
 * out with the magnifier; with the selection and text tools (or outside
 * the picture's room) a right-click opens the picture's menu. The canvas
 * asks kui for every button (KUI_ALL_BUTTONS, kui 1.3).
 *
 * THIS FILE is the program around the picture core: the arguments and
 * the settings, the UPDATE of the kui app (every message the window
 * sends comes here), the commands, the File actions and the dialogs'
 * answers. Drawing with the pointer is in tools.c, what the window shows
 * in ui.c (described from `app` each frame) and view.c (the canvas).
 * After every message, refresh() sets the title, apply_focus() gives the
 * keys to what wants them and arm_timer() sets the one timer (the
 * airbrush sprays while it is held).
 */
#include "paint.h"

struct app app;
static bool quitting;                   /* Exit was chosen (not the desktop gone) */
/* The picture came from a BMP of fewer than 24 bits a pixel (its bits;
 * else 0): saving it makes a 24-bit BMP, and the person is told so. */
static int source_bits;
/* A picture taken before the canvas had its size: zoomed when it has. */
static bool fit_pending;

/* The size of a new picture. */
#define NEW_W 800
#define NEW_H 500
#define WHEEL_STEP 60               /* pixels per wheel notch              */
#define FOCUS_TRIES 8

/*
 * What to do once unsaved changes are dealt with. "New", "Open" and
 * "Exit" first ask about unsaved changes; if the person says "Save" and
 * the picture has no name yet, the Save as chooser comes first - so the
 * action waits here and runs when the save succeeded.
 */
enum action { ACTION_NONE, ACTION_NEW, ACTION_OPEN, ACTION_OPEN_RECENT, ACTION_EXIT };
static enum action pending;
static char recent_pending[FILE_PATH_MAX];
static char replace_path[FILE_PATH_MAX];      /* waiting for "replace it?" */

/* The canvas's own drags (the tools' are in tools.c). */
static struct {
    struct kui_scrollbar *bar;      /* DRAG_THUMB (kui keeps the grab)     */
    int64_t pan_x, pan_y;           /* DRAG_PAN: the scroll it started at  */
} drag;

static char title_shown[WM_TITLE_MAX];
static uint64_t dialog_generation;      /* kept across dialogs (their ids) */

/* A copy too big for the system clipboard stays here; it is pasted as
 * long as nothing else has been copied since (the sequence number). A
 * scene has only this clipboard: the person's is never touched. */
static struct gfx_surface own_clip;
static uint64_t own_clip_sequence;

uint64_t app_clock(void)
{
    return app.scene ? app.now_ms : uptime_ms();
}

bool app_canvas_has_keys(void)
{
    return app.kui != NULL && app.window_active && app.dialog.kind == DIALOG_NONE &&
           kui_focused(kui_app_ui(app.kui)) == ui_canvas_id();
}

/* ----------------------------------------------------------- settings -- */

/*
 * Paint's settings (settings.h; the defaults with their explanations are
 * in res/defaults/paint.conf):
 *   window.width/height   the window's size, remembered when Paint closes
 *   recent.files          the pictures opened or saved lately
 *   colors.custom         the custom colours of the Edit colours dialog
 *   view.grid, view.status_bar
 * Settings are a convenience: if they can't be read or saved, Paint works
 * the same, with the defaults. A scene has none (prefs NULL: the defaults
 * are read and nothing is written).
 */
static struct settings *prefs;
static char recent[RECENT_MAX][FILE_PATH_MAX];
static size_t recent_count;
static const char *recent_list[RECENT_MAX];

static void load_recent(void)
{
    const char *items[RECENT_MAX];
    size_t n = settings_get_list(prefs, "recent", "files", items, RECENT_MAX);
    recent_count = 0;
    for (size_t i = 0; i < n && i < RECENT_MAX; i++) {
        if (items[i][0] != '/' || strlen(items[i]) >= FILE_PATH_MAX)
            continue;                       /* only absolute paths count */
        strlcpy(recent[recent_count++], items[i], FILE_PATH_MAX);
    }
}

size_t app_recent(const char *const **paths)
{
    for (size_t i = 0; i < recent_count; i++)
        recent_list[i] = recent[i];
    *paths = recent_list;
    return recent_count;
}

static void absolute_path(const char *path, char *out, size_t size)
{
    if (path[0] == '/') {
        strlcpy(out, path, size);
        return;
    }
    long n = getcwd(out, size);
    if (n <= 0 || (size_t)n >= size) {
        strlcpy(out, path, size);
        return;
    }
    snprintf(out + n, size - (size_t)n, "%s%s", out[n - 1] == '/' ? "" : "/", path);
}

/* `path` was opened or saved: first in the recent files. */
static void remember_file(const char *path)
{
    if (prefs == NULL)
        return;
    char full[FILE_PATH_MAX];
    absolute_path(path, full, sizeof full);
    settings_refresh(prefs);
    load_recent();
    const char *list[RECENT_MAX];
    size_t n = 0;
    list[n++] = full;
    for (size_t i = 0; i < recent_count && n < RECENT_MAX; i++)
        if (strcmp(recent[i], full) != 0)
            list[n++] = recent[i];
    if (settings_set_list(prefs, "recent", "files", list, n) == 0)
        settings_save(prefs);               /* a failure only loses the list */
    load_recent();
}

static void load_custom_colors(void)
{
    const char *items[CUSTOM_COUNT];
    size_t n = settings_get_list(prefs, "colors", "custom", items, CUSTOM_COUNT);
    app.custom_count = 0;
    for (size_t i = 0; i < n && i < CUSTOM_COUNT; i++) {
        uint32_t rgb;
        if (color_from_hex(items[i], &rgb))
            app.custom[app.custom_count++] = rgb;
    }
}

static void save_custom_colors(void)
{
    if (prefs == NULL)
        return;
    char text[CUSTOM_COUNT][8];
    const char *list[CUSTOM_COUNT];
    for (int i = 0; i < app.custom_count; i++) {
        color_to_hex(app.custom[i], text[i]);
        list[i] = text[i];
    }
    if (settings_set_list(prefs, "colors", "custom", list, (size_t)app.custom_count) == 0)
        settings_save(prefs);
}

/* The window's size in points (kui_frame_points), for the next start. */
static int32_t window_w, window_h;

static void remember_window(void)
{
    if (prefs == NULL || window_w <= 0 || window_h <= 0)
        return;
    if (window_w == settings_get_int(prefs, "window", "width", WINDOW_W_DEFAULT) &&
        window_h == settings_get_int(prefs, "window", "height", WINDOW_H_DEFAULT))
        return;
    settings_set_int(prefs, "window", "width", window_w);
    settings_set_int(prefs, "window", "height", window_h);
    settings_save(prefs);
}

static void remember_view(void)
{
    if (prefs == NULL)
        return;
    settings_set_bool(prefs, "view", "grid", app.grid);
    settings_set_bool(prefs, "view", "status_bar", app.status_bar);
    settings_save(prefs);
}

/* ------------------------------------------------------------ messages -- */

void status_message(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.status, sizeof app.status, format, args);
    va_end(args);
    app.status_is_error = error;
}

static const char *picture_name(void)
{
    return app.path[0] != '\0' ? path_base_name(app.path) : "Untitled";
}

/* The folder of the current file (with a '/' at the end), or of the
 * newest recent file, or the working directory. */
static void current_folder(char *out, size_t size)
{
    const char *path = app.path[0] != '\0' ? app.path : recent_count > 0 ? recent[0] : "";
    const char *slash = strrchr(path, '/');
    if (slash != NULL) {
        size_t n = (size_t)(slash - path) + 1;
        if (n >= size)
            n = size - 1;
        memcpy(out, path, n);
        out[n] = '\0';
        return;
    }
    long n = getcwd(out, size - 1);
    if (n <= 0) {
        strlcpy(out, "/", size);
        return;
    }
    out[n] = '\0';
    if (out[n - 1] != '/' && (size_t)n + 1 < size) {
        out[n] = '/';
        out[n + 1] = '\0';
    }
}

/* ------------------------------------------------------------- dialogs -- */

/* Every menu closes when something else opens. */
static void menus_close(void)
{
    if (app.menu_open >= 0 || app.dropdown != DROP_NONE || app.context_open)
        app.menu_generation++;
    app.menu_open = -1;
    app.dropdown = DROP_NONE;
    app.context_open = false;
}

static void dialog_begin(enum dialog_kind kind, enum purpose purpose, const char *title,
                         const char *text)
{
    menus_close();
    memset(&app.dialog, 0, sizeof app.dialog);
    app.dialog.kind = kind;
    app.dialog.purpose = purpose;
    app.dialog.generation = ++dialog_generation;
    strlcpy(app.dialog.title, title, sizeof app.dialog.title);
    strlcpy(app.dialog.text, text != NULL ? text : "", sizeof app.dialog.text);
    app.want_focus = FOCUS_DIALOG;
    app.focus_tries = 0;
}

static void dialog_buttons_ok_cancel(void)
{
    app.dialog.buttons[0] = "OK";
    app.dialog.buttons[1] = "Cancel";
    app.dialog.button_count = 2;
    app.dialog.focus = 0;
    app.dialog.cancel = 1;
}

/* A message with up to 3 buttons. A question about the person's work
 * (unsaved changes, replacing a file) is theirs alone to answer. */
static void dialog_message(enum purpose purpose, enum dialog_icon icon, const char *title,
                           const char *text, const char *const *buttons, int count, int focus,
                           int cancel)
{
    dialog_begin(DIALOG_MESSAGE, purpose, title, text);
    app.dialog.icon = icon;
    if (count < 1)
        count = 1;
    if (count > 3)
        count = 3;
    for (int i = 0; i < count; i++)
        app.dialog.buttons[i] = buttons[i];
    app.dialog.button_count = count;
    app.dialog.focus = focus >= 0 && focus < count ? focus : 0;
    app.dialog.cancel = cancel >= 0 && cancel < count ? cancel : count - 1;
    app.dialog.person_only = purpose == PURPOSE_ASK_SAVE || purpose == PURPOSE_REPLACE;
}

void notice(enum dialog_icon icon, const char *title, const char *text)
{
    static const char *const ok[] = { "OK" };
    dialog_message(PURPOSE_NOTICE, icon, title, text, ok, 1, 0, 0);
}

/* A path typed by the person (no desktop, so no file chooser): the
 * person's files, so theirs alone. */
static void dialog_prompt(enum purpose purpose, const char *title, const char *text,
                          const char *value)
{
    dialog_begin(DIALOG_PROMPT, purpose, title, text);
    strlcpy(app.dialog.field, value != NULL ? value : "", sizeof app.dialog.field);
    dialog_buttons_ok_cancel();
    app.dialog.person_only = true;
}

static void dialog_close(void)
{
    app.dialog.kind = DIALOG_NONE;
    app.dialog.purpose = PURPOSE_NONE;
    app.want_focus = FOCUS_CANVAS;
    app.focus_tries = 0;
}

static void dialog_set_error(const char *error)
{
    strlcpy(app.dialog.error, error, sizeof app.dialog.error);
}

static void set_number(enum form_field f, int64_t value)
{
    snprintf(app.dialog.form[f], sizeof app.dialog.form[f], "%lld", (long long)value);
}

/*
 * A whole number from a field: digits, an optional leading '-' and
 * spaces around. False for anything else (or a number too big to mean
 * anything here).
 */
bool parse_number(const char *text, int64_t *out)
{
    while (*text == ' ')
        text++;
    bool negative = *text == '-';
    if (negative)
        text++;
    if (*text < '0' || *text > '9')
        return false;
    int64_t v = 0;
    while (*text >= '0' && *text <= '9') {
        v = v * 10 + (*text++ - '0');
        if (v > 1000000000)
            return false;
    }
    while (*text == ' ')
        text++;
    if (*text != '\0')
        return false;
    *out = negative ? -v : v;
    return true;
}

static bool field_number(enum form_field f, int64_t *out)
{
    return parse_number(app.dialog.form[f], out);
}

/* A size the picture can have, or an error for the person. */
bool check_size(int64_t w, int64_t h, char *error, size_t size)
{
    int err = image_size_ok(w, h);
    if (err == -EINVAL) {
        snprintf(error, size, "The width and height must be at least 1 pixel.");
        return false;
    }
    if (err < 0) {
        snprintf(error, size, "That is too big: at most %d pixels a side and %u million "
                 "pixels in all.", PAINT_MAX_SIDE, PAINT_MAX_PIXELS / (1024 * 1024));
        return false;
    }
    return true;
}

static void open_properties(void)
{
    dialog_begin(DIALOG_PROPERTIES, PURPOSE_PROPERTIES, "Picture properties", "");
    dialog_buttons_ok_cancel();
    set_number(FF_WIDTH, app.img.width);
    set_number(FF_HEIGHT, app.img.height);
}

/* Fill the size fields for the mode: 100 % or the size in pixels. */
static void resize_reset_fields(void)
{
    struct dialog *d = &app.dialog;
    set_number(FF_HORIZONTAL, d->percent ? 100 : d->base_w);
    set_number(FF_VERTICAL, d->percent ? 100 : d->base_h);
}

static void open_resize(void)
{
    dialog_begin(DIALOG_RESIZE, PURPOSE_RESIZE, "Resize and skew", "");
    dialog_buttons_ok_cancel();
    struct dialog *d = &app.dialog;
    struct gfx_rect sel = tools_selection_rect();
    if (tools_has_selection() && sel.w > 0 && sel.h > 0) {
        d->base_w = sel.w;
        d->base_h = sel.h;
    } else {
        d->base_w = app.img.width;
        d->base_h = app.img.height;
    }
    d->percent = true;
    d->keep_ratio = true;
    set_number(FF_SKEW_H, 0);
    set_number(FF_SKEW_V, 0);
    resize_reset_fields();
}

/* With "Keep aspect ratio", typing one size sets the other. */
static void resize_follow(enum form_field edited)
{
    struct dialog *d = &app.dialog;
    int64_t v;
    if (!d->keep_ratio || !field_number(edited, &v))
        return;
    enum form_field other = edited == FF_HORIZONTAL ? FF_VERTICAL : FF_HORIZONTAL;
    int64_t result = v;
    if (!d->percent) {
        int64_t from = edited == FF_HORIZONTAL ? d->base_w : d->base_h;
        int64_t to = edited == FF_HORIZONTAL ? d->base_h : d->base_w;
        if (from <= 0)
            return;
        result = (v * to + from / 2) / from;
        if (result < 1 && v > 0)
            result = 1;
    }
    set_number(other, result);
}

struct resize_args {
    int32_t width, height, skew_h, skew_v;
    uint32_t fill;
};

static bool resize_values(struct resize_args *a)
{
    struct dialog *d = &app.dialog;
    int64_t h, v, sh, sv;
    char error[160];
    if (!field_number(FF_HORIZONTAL, &h) || !field_number(FF_VERTICAL, &v)) {
        dialog_set_error("Type the new size as whole numbers.");
        return false;
    }
    if (!field_number(FF_SKEW_H, &sh) || !field_number(FF_SKEW_V, &sv)) {
        dialog_set_error("Type the skew as whole numbers of degrees.");
        return false;
    }
    if (sh < -89 || sh > 89 || sv < -89 || sv > 89) {
        dialog_set_error("The skew must be between -89 and 89 degrees.");
        return false;
    }
    if (d->percent) {
        if (h < 1 || v < 1 || h > 100000 || v > 100000) {
            dialog_set_error("The percentages must be between 1 and 100000.");
            return false;
        }
        h = (d->base_w * h + 50) / 100;
        v = (d->base_h * v + 50) / 100;
        if (h < 1)
            h = 1;
        if (v < 1)
            v = 1;
    }
    if (!check_size(h, v, error, sizeof error)) {
        dialog_set_error(error);
        return false;
    }
    a->width = (int32_t)h;
    a->height = (int32_t)v;
    a->skew_h = (int32_t)sh;
    a->skew_v = (int32_t)sv;
    return true;
}

/* -------------------------------------------------- the colour dialog -- */

/* Show the colour in every field except the one being typed in. */
static void colors_fill_fields(enum form_field except)
{
    struct dialog *d = &app.dialog;
    uint32_t r = (d->rgb >> 16) & 0xFF, g = (d->rgb >> 8) & 0xFF, b = d->rgb & 0xFF;
    const struct { enum form_field f; int64_t value; } values[] = {
        { FF_HUE, (int64_t)(d->hsv.h + 0.5f) % 360 },
        { FF_SAT, (int64_t)(d->hsv.s * 100.0f + 0.5f) },
        { FF_VAL, (int64_t)(d->hsv.v * 100.0f + 0.5f) },
        { FF_RED, r }, { FF_GREEN, g }, { FF_BLUE, b },
    };
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++)
        if (values[i].f != except)
            set_number(values[i].f, values[i].value);
    if (except != FF_HEX)
        color_to_hex(d->rgb, d->form[FF_HEX]);
}

/* A new colour (from the square, a swatch...): keep its HSV as given so
 * dragging through grey does not lose the hue. */
static void colors_set_hsv(struct hsv hsv, enum form_field except)
{
    app.dialog.hsv = hsv;
    app.dialog.rgb = color_from_hsv(hsv) & 0xFFFFFFu;
    colors_fill_fields(except);
}

static void colors_set_rgb(uint32_t rgb, enum form_field except)
{
    struct dialog *d = &app.dialog;
    d->rgb = rgb & 0xFFFFFFu;
    struct hsv hsv = color_to_hsv(gfx_rgb((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF));
    if (hsv.s <= 0.0f)
        hsv.h = d->hsv.h;               /* grey: keep the hue the person had */
    d->hsv = hsv;
    colors_fill_fields(except);
}

static void open_colors(int which)
{
    dialog_begin(DIALOG_COLORS, PURPOSE_COLORS, which == 0 ? "Edit colour 1" : "Edit colour 2",
                 "");
    dialog_buttons_ok_cancel();
    struct dialog *d = &app.dialog;
    d->which = which == 0 ? 0 : 1;
    d->original = app.color[d->which] & 0xFFFFFFu;
    d->hsv.h = 0.0f;
    colors_set_rgb(d->original, FF_COUNT);
}

/* Typing in a colour field: use the colour once the text makes sense. */
static void colors_field_changed(enum form_field f)
{
    struct dialog *d = &app.dialog;
    if (f == FF_HEX) {
        uint32_t rgb;
        if (color_from_hex(d->form[FF_HEX], &rgb))
            colors_set_rgb(rgb, FF_HEX);
        return;
    }
    int64_t v;
    if (!parse_number(d->form[f], &v) || v < 0)
        return;
    struct hsv hsv = d->hsv;
    uint32_t r = (d->rgb >> 16) & 0xFF, g = (d->rgb >> 8) & 0xFF, b = d->rgb & 0xFF;
    switch (f) {
    case FF_HUE: if (v > 359) return; hsv.h = (float)v; colors_set_hsv(hsv, f); return;
    case FF_SAT: if (v > 100) return; hsv.s = (float)v / 100.0f; colors_set_hsv(hsv, f); return;
    case FF_VAL: if (v > 100) return; hsv.v = (float)v / 100.0f; colors_set_hsv(hsv, f); return;
    case FF_RED:   if (v > 255) return; r = (uint32_t)v; break;
    case FF_GREEN: if (v > 255) return; g = (uint32_t)v; break;
    case FF_BLUE:  if (v > 255) return; b = (uint32_t)v; break;
    default:       return;
    }
    colors_set_rgb(r << 16 | g << 8 | b, f);
}

/* The colour square or hue bar under the pointer (element pixels). */
static void colors_drag(bool square, int32_t x, int32_t y)
{
    struct gfx_rect r;
    kui_id id = square ? ui_color_square_id() : ui_hue_bar_id();
    if (app.kui == NULL || !kui_rect_of(kui_app_ui(app.kui), id, &r) || r.w < 2 || r.h < 2)
        return;
    float fx = (float)x / (float)(r.w - 1), fy = (float)y / (float)(r.h - 1);
    fx = fx < 0.0f ? 0.0f : fx > 1.0f ? 1.0f : fx;
    fy = fy < 0.0f ? 0.0f : fy > 1.0f ? 1.0f : fy;
    struct hsv hsv = app.dialog.hsv;
    if (square) {
        hsv.s = fx;
        hsv.v = 1.0f - fy;
    } else {
        hsv.h = fy * 359.0f;
    }
    colors_set_hsv(hsv, FF_COUNT);
    app.dialog.error[0] = '\0';
}

static void colors_add_custom(void)
{
    if (app.custom_count < CUSTOM_COUNT) {
        app.custom[app.custom_count++] = app.dialog.rgb;
    } else {
        /* Full: the oldest goes. */
        memmove(app.custom, app.custom + 1, (CUSTOM_COUNT - 1) * sizeof app.custom[0]);
        app.custom[CUSTOM_COUNT - 1] = app.dialog.rgb;
    }
    app.dialog.custom_changed = true;
}

/* ------------------------------------------------- the whole picture -- */

/* Which picture is shown: a new one (New, Open) gets a new number, so a
 * Save as that ends after it was replaced can't give the new picture the
 * saved file's name (saved()). */
static uint32_t picture_identity;

/* 100%, or smaller if it doesn't fit (once the canvas has a size). */
static void initial_zoom(void)
{
    app.view.zoom = ZOOM_ONE;
    app.view.scroll_x = app.view.scroll_y = 0;
    view_layout();
    if (app.view.workspace.w <= 0 || app.view.workspace.h <= 0) {
        fit_pending = true;
        return;
    }
    fit_pending = false;
    if (app.img.width > app.view.workspace.w - 2 * CANVAS_PAD - HANDLE_SIZE ||
        app.img.height > app.view.workspace.h - 2 * CANVAS_PAD - HANDLE_SIZE)
        view_zoom_fit();
    if (app.view.zoom > ZOOM_ONE) {
        app.view.zoom = ZOOM_ONE;
        view_layout();
    }
    view_damage_all();
}

/* A new picture replaced the old one (opened, new): fresh history, view. */
static void take_picture(struct gfx_surface *next)
{
    picture_identity++;
    tools_reset();
    history_clear(&app.hist);
    gfx_surface_free(&app.img);
    app.img = *next;
    memset(next, 0, sizeof *next);
    history_mark_saved(&app.hist);
    app.status[0] = '\0';
    initial_zoom();
}

/* A size-changing operation made `next`: it becomes the picture, the old
 * one goes into the undo history. */
static void replace_picture(struct gfx_surface *next, const char *name)
{
    tools_reset();
    history_replace_picture(&app.hist, &app.img, next, name);
    view_layout();
    view_damage_all();
}

static bool new_picture(void)
{
    struct gfx_surface next;
    int err = image_new(&next, NEW_W, NEW_H, gfx_rgb(0xFF, 0xFF, 0xFF));
    if (err < 0) {
        notice(ICON_ERROR, "New", "There is not enough memory for a new picture.");
        return false;
    }
    take_picture(&next);
    app.path[0] = '\0';
    app.bits = 24;
    app.file_size = 0;
    source_bits = 0;
    return true;
}

/* A picture was loaded from `path` (typed, recent, dropped, chosen). */
static void opened(struct gfx_surface *next, const char *path, int bits, uint64_t file_size)
{
    take_picture(next);
    absolute_path(path, app.path, sizeof app.path);
    app.bits = bits == 32 ? 32 : 24;
    app.file_size = file_size;
    bool bmp = paint_last_format == GFX_FORMAT_BMP;
    source_bits = bmp && bits < 24 ? bits : 0;
    remember_file(app.path);
    if (picture_format_of(app.path) == PICTURE_UNSAVED)
        status_message(false, "Opened a %s picture: Paint saves it as a new PNG or BMP file.",
                       gfx_image_format_name(paint_last_format));
    else if (source_bits != 0)
        status_message(false, "Opened a BMP of %d bits a pixel: saving it makes a 24-bit BMP, "
                       "a larger file.", source_bits);
}

static bool open_file(const char *path, char *detail, size_t size)
{
    struct gfx_surface next;
    int bits;
    uint64_t file_size;
    if (picture_load(path, &next, &bits, &file_size, detail, size) < 0)
        return false;
    opened(&next, path, bits, file_size);
    return true;
}

/* -------------------------------------------------------------- saving -- */

/* Save can't write the picture under its own name: it has none yet, or
 * the name is not one Paint saves (a JPEG or GIF opened, `paint x.jpg`
 * for a new file): Save asks for a name, Save as suggests a .png. */
static bool save_needs_name(void)
{
    return app.path[0] == '\0' || picture_format_of(app.path) == PICTURE_UNSAVED;
}

/* "Saved ...", and whether saving made a small BMP 24-bit (L8). */
static void said_saved(const char *path, enum picture_format format)
{
    if (source_bits != 0 && format == PICTURE_BMP)
        status_message(false, "Saved %s as a 24-bit BMP (it had %d bits a pixel, so the file "
                       "is larger).", path, source_bits);
    else
        status_message(false, "Saved %s", path);
    source_bits = 0;
}

/* Has the file name an extension at all ("a.png" yes, "dir.x/a" no)? */
static bool has_extension(const char *path)
{
    const char *base = path_base_name(path);
    const char *dot = strrchr(base, '.');
    return dot != NULL && dot != base && dot[1] != '\0';
}

/* A picture Paint opens, by its name (a drop is checked so). */
static bool is_picture_name(const char *path)
{
    const char *base = path_base_name(path);
    const char *dot = strrchr(base, '.');
    if (dot == NULL || dot == base)
        return false;
    static const char *const types[] = { "bmp", "png", "jpg", "jpeg", "gif" };
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
        size_t n = strlen(types[i]);
        if (strlen(dot + 1) != n)
            continue;
        bool same = true;
        for (size_t k = 0; k < n; k++)
            if (((uint8_t)dot[1 + k] | 0x20) != (uint8_t)types[i][k])
                same = false;
        if (same)
            return true;
    }
    return false;
}

static bool save_to(const char *path, char *detail, size_t size)
{
    tools_commit();                         /* a floating selection, a shape */
    uint64_t written = 0;
    if (picture_save(&app.img, path, app.bits, &written, detail, size) < 0)
        return false;
    history_mark_saved(&app.hist);
    if (path != app.path)
        absolute_path(path, app.path, sizeof app.path);
    app.file_size = written;
    remember_file(app.path);
    said_saved(app.path, picture_format_of(app.path));
    return true;
}

static void perform(enum action action);

/*
 * THE SYSTEM FILE CHOOSER (TK5; kui_choose). Open, Paste from and Save
 * as ask the desktop, whose chooser hands back the file the person chose:
 * for Open, opened for reading; for Save, an empty file to write, which
 * is put in the chosen place (synced, the old file whole until then)
 * once we say so (kui_save_finish). One request at a time. Without a
 * desktop (-ENOSYS) the typed-path dialogs are used instead. A scene
 * with scene_chooser set stands in for the desktop: it notes the
 * request, and the test answers it.
 */
#define OPEN_TYPES "bmp png jpg jpeg gif"
#define SAVE_TYPES "bmp png"

enum choose_for { CHOOSE_OPEN, CHOOSE_PASTE, CHOOSE_SAVE };
static uint32_t choose_request;         /* the one open, or 0             */
static enum choose_for choose_for;
static int      saving_error;           /* writing the chosen file failed */
static char     saving_path[FILE_PATH_MAX];
static uint32_t saving_identity;        /* the picture being saved        */
/* The history's change count when the chooser was asked (M1): the
 * chooser is not modal, so the person may draw on while it is up. */
static uint64_t choose_edits;
static uint64_t saving_size;            /* what was written: its size     */
static enum picture_format saving_format;

/* Where the chooser starts: current_folder() without its '/' at the end,
 * or "" (the chooser's first place). */
static void chooser_folder(char *out, size_t size)
{
    current_folder(out, size);
    size_t n = strlen(out);
    if (out[0] != '/') {
        out[0] = '\0';
        return;
    }
    if (n > 1 && out[n - 1] == '/')
        out[n - 1] = '\0';
}

static const char *choose_title(enum choose_for f)
{
    return f == CHOOSE_SAVE ? "Save as" : f == CHOOSE_PASTE ? "Paste from" : "Open";
}

/* Ask the chooser. True if it is asked (or one is open already: this
 * one waits for it); false if there is none, so the caller asks itself. */
static bool ask_chooser(enum choose_for f, const char *name)
{
    if (choose_request != 0)
        return true;
    unsigned mode = f == CHOOSE_SAVE ? WM_CHOOSE_SAVE : WM_CHOOSE_OPEN;
    char start[FILE_PATH_MAX];
    chooser_folder(start, sizeof start);
    int r;
    if (app.scene) {
        if (!app.scene_chooser)
            return false;
        r = app.scene_chooser_error != 0 ? app.scene_chooser_error : (int)++app.scene_requests;
        snprintf(app.scene_log, sizeof app.scene_log, "choose %s in %s as %s",
                 mode == WM_CHOOSE_SAVE ? "save" : "open", start[0] != '\0' ? start : "-",
                 name != NULL ? name : "-");
    } else {
        if (app.kui == NULL)
            return false;
        r = kui_choose(app.kui, MSG_CHOOSER, mode, start[0] != '\0' ? start : NULL, name,
                       mode == WM_CHOOSE_SAVE ? SAVE_TYPES : OPEN_TYPES);
    }
    if (r == -ENOSYS)
        return false;
    if (r < 0) {
        char text[200];
        snprintf(text, sizeof text, "The file chooser can't be shown: %s",
                 paint_error_text(r));
        pending = ACTION_NONE;
        notice(ICON_ERROR, choose_title(f), text);
        return true;
    }
    choose_request = (uint32_t)r;
    choose_for = f;
    choose_edits = app.hist.edits;
    return true;
}

/* The name Save as suggests: the picture's; a name Paint can't save as
 * a .png (PNG keeps every pixel, like the BMP, in a smaller file). */
static void suggested_name(char *out, size_t size)
{
    strlcpy(out, app.path[0] != '\0' ? path_base_name(app.path) : "untitled.bmp", size);
    if (app.path[0] != '\0' && save_needs_name()) {
        char *dot = strrchr(out, '.');      /* photo.jpg -> photo.png */
        if (dot != NULL && dot != out)
            *dot = '\0';
        strlcpy(out + strlen(out), ".png", size - strlen(out));
    }
}

static void open_save_as(const char *value)
{
    if (value == NULL) {
        char name[FILE_NAME_MAX];
        suggested_name(name, sizeof name);
        if (ask_chooser(CHOOSE_SAVE, name))
            return;
    }
    char suggestion[FILE_PATH_MAX];
    if (value != NULL) {
        strlcpy(suggestion, value, sizeof suggestion);
    } else if (app.path[0] != '\0') {
        strlcpy(suggestion, app.path, sizeof suggestion);
        if (save_needs_name()) {
            char *dot = strrchr(suggestion, '.');   /* photo.jpg -> photo.png */
            if (dot != NULL && strchr(dot, '/') == NULL)
                *dot = '\0';
            strlcpy(suggestion + strlen(suggestion), ".png",
                    sizeof suggestion - strlen(suggestion));
        }
    } else {
        current_folder(suggestion, sizeof suggestion);
        strlcpy(suggestion + strlen(suggestion), "untitled.bmp",
                sizeof suggestion - strlen(suggestion));
    }
    dialog_prompt(PURPOSE_SAVE_AS, "Save as",
                  app.path[0] != '\0' && save_needs_name() && value == NULL
                      ? "Paint saves BMP and PNG pictures: save this one as a new file (a "
                        "path):"
                      : "Save the picture as a BMP or PNG file (a path, e.g. "
                        "/disk/picture.png):",
                  suggestion);
}

/* Ctrl+S: save under the current name, or ask for one. True if saved. */
static bool save_command(void)
{
    /* Untitled, or a name Paint can't save (a JPEG or GIF opened):
     * ask for a .bmp or .png name instead. */
    if (save_needs_name()) {
        open_save_as(NULL);
        return false;                       /* continues in the chooser */
    }
    char detail[400];
    if (save_to(app.path, detail, sizeof detail))
        return true;
    pending = ACTION_NONE;
    notice(ICON_ERROR, "Save", detail);
    return false;
}

/* Save as `path` from the dialog; on failure the dialog stays with the
 * error, so the person can fix the path. */
static void save_as(const char *path)
{
    char detail[400];
    if (!save_to(path, detail, sizeof detail)) {
        if (app.dialog.purpose != PURPOSE_SAVE_AS)
            open_save_as(path);
        dialog_set_error(detail);
        return;
    }
    dialog_close();
    enum action next = pending;
    pending = ACTION_NONE;
    perform(next);
}

/* "New", "Open", "Exit": first deal with unsaved changes. */
static void request(enum action action)
{
    tools_commit();
    if (!history_modified(&app.hist)) {
        perform(action);
        return;
    }
    pending = action;
    char text[300];
    snprintf(text, sizeof text, "Do you want to save changes to %s?", picture_name());
    static const char *const buttons[] = { "Save", "Don't save", "Cancel" };
    dialog_message(PURPOSE_ASK_SAVE, ICON_QUESTION, "Paint", text, buttons, 3, 0, 2);
}

static void perform(enum action action)
{
    switch (action) {
    case ACTION_NEW:
        new_picture();
        break;
    case ACTION_OPEN: {
        if (ask_chooser(CHOOSE_OPEN, NULL))
            break;
        char folder[FILE_PATH_MAX];
        current_folder(folder, sizeof folder);
        dialog_prompt(PURPOSE_OPEN, "Open", "Open a picture: BMP, PNG, JPEG or GIF (a path):",
                      folder);
        break;
    }
    case ACTION_OPEN_RECENT: {
        char detail[400];
        if (!open_file(recent_pending, detail, sizeof detail))
            notice(ICON_ERROR, "Open", detail);
        break;
    }
    case ACTION_EXIT:
        quitting = true;
        if (app.kui != NULL)
            kui_quit(app.kui, 0);
        break;
    case ACTION_NONE:
        break;
    }
}

/* A dialog field's text without spaces around it. */
static void trimmed(const char *text, char *out, size_t size)
{
    while (*text == ' ')
        text++;
    strlcpy(out, text, size);
    size_t n = strlen(out);
    while (n > 0 && out[n - 1] == ' ')
        out[--n] = '\0';
}

/* ----------------------------------------------------- image commands -- */

static int transform_fn(const struct gfx_surface *src, void *context, struct gfx_surface *out)
{
    return image_transformed(src, *(enum transform *)context, out);
}

/* Resize, then skew (either may be a no-op). */
static int resize_fn(const struct gfx_surface *src, void *context, struct gfx_surface *out)
{
    const struct resize_args *a = context;
    struct gfx_surface sized;
    int err = image_resized(src, a->width, a->height, &sized);
    if (err < 0)
        return err;
    if (a->skew_h == 0 && a->skew_v == 0) {
        *out = sized;
        return 0;
    }
    err = image_skewed(&sized, a->skew_h, a->skew_v, a->fill, out);
    gfx_surface_free(&sized);
    return err;
}

static void memory_problem(int err, const char *what)
{
    if (err == PAINT_UNDO_FULL) {
        status_message(true, "An agent can't %s now: it would push your earlier changes out "
                       "of the undo history (at most %u steps, %u MB), so they could not be "
                       "undone any more. Do it yourself if you want it.", what,
                       (unsigned)HISTORY_MAX_STEPS, HISTORY_MAX_BYTES / (1024 * 1024));
    } else if (err == -EFBIG) {
        char text[200];
        snprintf(text, sizeof text, "The picture would be too large. Paint edits pictures of "
                 "at most %d pixels a side and %u million pixels in all.", PAINT_MAX_SIDE,
                 PAINT_MAX_PIXELS / (1024 * 1024));
        notice(ICON_WARNING, "Paint", text);
    } else if (err == -ENOMEM) {
        status_message(true, "Not enough memory to %s.", what);
    } else {
        /* Not memory: say what it was (L3). */
        status_message(true, "Paint can't %s (%s).", what, error_name(err));
    }
}

/* What the person is told when the clipboard failed (L3): a damaged
 * picture, a read or write the clipboard refused - not "memory" for
 * those. Memory and a picture too large are memory_problem's. */
void clipboard_problem_text(int err, const char *what, char *out, size_t size)
{
    if (err == -EINVAL)
        snprintf(out, size, "Paint can't %s: the picture on the clipboard is damaged.", what);
    else if (err == -ENOMEM)
        snprintf(out, size, "Not enough memory to %s.", what);
    else
        snprintf(out, size, "Paint can't %s: the clipboard refused (%s).", what,
                 error_name(err));
}

static void clipboard_problem(int err, const char *what)
{
    if (err == -EFBIG) {
        memory_problem(err, what);
        return;
    }
    char text[200];
    clipboard_problem_text(err, what, text, sizeof text);
    status_message(true, "%s", text);
}

/* An agent's change of the whole picture keeps the old one as an undo
 * step of its size: 0 if that fits beside every undo step there is, else
 * PAINT_UNDO_FULL (M2; history_keeps_undo). The person's own changes
 * are never refused so. */
static int agent_room(bool by_agent)
{
    if (!by_agent)
        return 0;
    size_t bytes = (size_t)app.img.width * (size_t)app.img.height * 4;
    return history_keeps_undo(&app.hist, bytes) ? 0 : PAINT_UNDO_FULL;
}

/* Rotate or flip: the selection if there is one, else the picture. True
 * if it was done. */
static bool transform(enum transform t, const char *name, bool by_agent)
{
    int err;
    if (tools_has_selection()) {
        err = tools_transform_selection(transform_fn, &t, NULL, by_agent);
    } else {
        tools_commit();
        struct gfx_surface next;
        err = agent_room(by_agent);
        if (err == 0)
            err = image_transformed(&app.img, t, &next);
        if (err == 0)
            replace_picture(&next, name);
    }
    if (err < 0)
        memory_problem(err, "turn the picture");
    return err == 0;
}

static bool crop(bool by_agent)
{
    if (!tools_has_selection())
        return false;
    struct gfx_surface next;
    int err = agent_room(by_agent);
    if (err == 0)
        err = tools_selection_picture(&next);
    if (err < 0) {
        memory_problem(err, "crop");
        return false;
    }
    replace_picture(&next, "Crop");
    return true;
}

/* What an agent did to the picture, said where the person sees it. */
static void agent_did(const char *what)
{
    status_message(false, "An agent %s (Ctrl+Z undoes it).", what);
}

static void resize_answer(bool by_agent)
{
    struct resize_args a;
    if (!resize_values(&a))
        return;                             /* the dialog shows the error */
    dialog_close();
    a.fill = app.color[1];
    /* The mask of a free-form selection goes the same way; the corners a
     * skew adds to it are "not selected" (0), whatever colour 2 is (M6). */
    struct resize_args mask_args = a;
    mask_args.fill = 0;
    int err;
    if (tools_has_selection()) {
        err = tools_transform_selection(resize_fn, &a, &mask_args, by_agent);
    } else {
        tools_commit();
        if (a.width == app.img.width && a.height == app.img.height && a.skew_h == 0 &&
            a.skew_v == 0)
            return;
        struct gfx_surface next;
        err = agent_room(by_agent);
        if (err == 0)
            err = resize_fn(&app.img, &a, &next);
        if (err == 0)
            replace_picture(&next, a.skew_h || a.skew_v ? "Skew" : "Resize");
    }
    if (err < 0)
        memory_problem(err, "resize");
    else if (by_agent)
        agent_did("resized the picture");
}

static void properties_answer(bool by_agent)
{
    int64_t w, h;
    char error[160];
    if (!field_number(FF_WIDTH, &w) || !field_number(FF_HEIGHT, &h)) {
        dialog_set_error("Type the width and height as whole numbers.");
        return;
    }
    if (!check_size(w, h, error, sizeof error)) {
        dialog_set_error(error);
        return;
    }
    dialog_close();
    if (w == app.img.width && h == app.img.height)
        return;
    tools_commit();
    struct gfx_surface next;
    int err = agent_room(by_agent);
    if (err == 0)
        err = image_canvas_size(&app.img, (int32_t)w, (int32_t)h, gfx_rgb(0xFF, 0xFF, 0xFF),
                                &next);
    if (err < 0) {
        memory_problem(err, "change the size");
        return;
    }
    replace_picture(&next, "Canvas size");
    if (by_agent)
        agent_did("changed the picture's size");
}

/* ------------------------------------------------------- the clipboard -- */

static bool own_clip_valid(void)
{
    if (own_clip.pixels == NULL)
        return false;
    return app.scene || clipboard_sequence() == own_clip_sequence;
}

bool paste_available(void)
{
    return own_clip_valid() || (!app.scene && clipboard_has(CLIPBOARD_IMAGE));
}

static bool copy_selection(void)
{
    struct gfx_surface pic;
    int err = tools_selection_picture(&pic);
    if (err < 0) {
        memory_problem(err, "copy");
        return false;
    }
    gfx_surface_free(&own_clip);
    if (app.scene) {                        /* (never the person's clipboard) */
        own_clip = pic;
        return true;
    }
    err = clipboard_put_picture(&pic);
    if (err == 0) {
        gfx_surface_free(&pic);
        return true;
    }
    if (err == -EFBIG) {
        /* Too big for the system clipboard: keep it here, and empty the
         * clipboard so an older clip isn't pasted in its place. */
        clipboard_clear(0);
        own_clip = pic;
        own_clip_sequence = clipboard_sequence();
        status_message(false, "The selection is too big for the clipboard of the system: "
                       "it can be pasted in this Paint only.");
        return true;
    }
    gfx_surface_free(&pic);
    if (err == -EINVAL)
        status_message(true, "Paint can't copy: the selection could not be made a picture.");
    else
        clipboard_problem(err, "copy");
    return false;
}

/* `pic` becomes a floating selection; a picture bigger than the canvas
 * makes the canvas grow first (undoably), as Windows' Paint does. */
static void paste_picture(struct gfx_surface *pic)
{
    if (pic->width > app.img.width || pic->height > app.img.height) {
        tools_commit();
        int32_t w = pic->width > app.img.width ? pic->width : app.img.width;
        int32_t h = pic->height > app.img.height ? pic->height : app.img.height;
        struct gfx_surface bigger;
        int err = image_canvas_size(&app.img, w, h, app.color[1], &bigger);
        if (err < 0) {
            gfx_surface_free(pic);
            memory_problem(err, "make room for the picture");
            return;
        }
        replace_picture(&bigger, "Canvas size");
    }
    tools_paste(pic);
    gfx_surface_free(pic);                  /* (tools_paste took it: a no-op) */
    app.want_focus = FOCUS_CANVAS;
}

static void paste(void)
{
    struct gfx_surface pic;
    int err;
    if (own_clip_valid())
        err = image_copy_rect(&own_clip, gfx_surface_rect(&own_clip), &pic);
    else if (app.scene)
        err = -ENOENT;
    else
        err = clipboard_get_picture(&pic);
    if (err == -ENOENT) {
        status_message(false, "The clipboard has no picture to paste.");
        return;
    }
    if (err < 0) {
        clipboard_problem(err, "paste");
        return;
    }
    paste_picture(&pic);
}

/* Paste from: a picture file, pasted as a selection. */
static bool paste_file(const char *path, char *detail, size_t size)
{
    struct gfx_surface pic;
    int bits;
    uint64_t file_size;
    if (picture_load(path, &pic, &bits, &file_size, detail, size) < 0)
        return false;
    paste_picture(&pic);
    return true;
}

static void paste_from(void)
{
    tools_commit();
    if (ask_chooser(CHOOSE_PASTE, NULL))
        return;
    char folder[FILE_PATH_MAX];
    current_folder(folder, sizeof folder);
    dialog_prompt(PURPOSE_PASTE_FROM, "Paste from",
                  "Paste a picture from a file: BMP, PNG, JPEG or GIF (a path):", folder);
}

/* ------------------------------------------------------------ commands -- */

bool command_enabled(enum command c)
{
    bool busy = app.hist.open && app.hist.live;     /* something is being edited */
    switch (c) {
    case CMD_UNDO:   return history_can_undo(&app.hist) || busy;
    case CMD_REDO:   return history_can_redo(&app.hist) && !busy;
    case CMD_CUT:
    case CMD_COPY:
    case CMD_DELETE:
    case CMD_CROP:   return tools_has_selection();
    case CMD_PASTE:  return paste_available();
    case CMD_ZOOM_IN:  return app.view.zoom < ZOOM_MAX;
    case CMD_ZOOM_OUT: return app.view.zoom > ZOOM_MIN;
    default:
        if (c >= CMD_RECENT_FIRST && c <= CMD_RECENT_LAST)
            return (size_t)(c - CMD_RECENT_FIRST) < recent_count;
        return c > CMD_NONE && c < CMD_COUNT;
    }
}

bool command_checked(enum command c)
{
    switch (c) {
    case CMD_GRID:          return app.grid;
    case CMD_STATUS_BAR:    return app.status_bar;
    case CMD_FULL_SCREEN:   return app.full_screen;
    case CMD_TRANSPARENT:   return app.transparent_selection;
    case CMD_SELECT_RECT_TOOL: return app.tool == TOOL_SELECT_RECT;
    case CMD_SELECT_FREE_TOOL: return app.tool == TOOL_SELECT_FREE;
    default:                return false;
    }
}

/*
 * What only the person may do (docs/AGENTS.md; ui.c's header has the
 * whole list): the person's files (New, Open, Save, recent files, Paste
 * from), leaving (Exit), the clipboard (Cut, Copy, Paste), taking back
 * their work (Undo, Redo) and Delete. kui refuses an agent's press of
 * these (KUI_PERSON_ONLY), and command_from refuses it again.
 */
bool command_person_only(enum command c)
{
    switch (c) {
    case CMD_NEW: case CMD_OPEN: case CMD_SAVE: case CMD_SAVE_AS: case CMD_EXIT:
    case CMD_UNDO: case CMD_REDO: case CMD_CUT: case CMD_COPY: case CMD_PASTE:
    case CMD_PASTE_FROM: case CMD_DELETE:
        return true;
    default:
        return c >= CMD_RECENT_FIRST && c <= CMD_RECENT_LAST;
    }
}

static void undo_redo(bool redo)
{
    if (app.hist.open && app.hist.live) {
        tools_cancel();                     /* undo what is being edited */
        return;
    }
    tools_commit();
    int32_t w = app.img.width, h = app.img.height;
    int r = redo ? history_redo(&app.hist, &app.img) : history_undo(&app.hist, &app.img);
    if (r == 1) {
        status_message(false, redo ? "Nothing to redo." : "Nothing to undo.");
        return;
    }
    if (r < 0) {
        memory_problem(r, redo ? "redo" : "undo");
        return;
    }
    tools_reset();
    if (w != app.img.width || h != app.img.height)
        view_layout();
    view_damage_all();
}

static void set_full_screen(bool on)
{
    if (app.full_screen == on)
        return;
    tools_commit();
    menus_close();
    app.full_screen = on;
    app.want_focus = FOCUS_CANVAS;          /* (its keys end full screen) */
    view_damage_all();
}

/* The colour the palette sets (Windows 11 style: the chosen slot). */
static void set_color(int which, uint32_t rgb)
{
    app.color[which == 1 ? 1 : 0] = rgb & 0xFFFFFFu;
    tools_refresh_live();
}

/* The workspace's middle: where keys and menus zoom around. */
static void workspace_middle(int32_t *x, int32_t *y)
{
    struct gfx_rect ws = app.view.workspace;
    *x = ws.x + ws.w / 2;
    *y = ws.y + ws.h / 2;
}

/* Run a command for the person or an agent (`source` KUI_SOURCE_...). */
static void command_from(enum command c, uint32_t source)
{
    bool agent = source == KUI_SOURCE_AGENT;
    if (agent && command_person_only(c)) {
        status_message(true, "That is for the person only: an agent can't do it.");
        return;                             /* (kui refuses it first; twice safe) */
    }
    if (!command_enabled(c))
        return;
    int32_t cx, cy;
    workspace_middle(&cx, &cy);
    switch (c) {
    case CMD_NEW:           request(ACTION_NEW); break;
    case CMD_OPEN:          request(ACTION_OPEN); break;
    case CMD_SAVE:          save_command(); break;
    case CMD_SAVE_AS:       tools_commit(); open_save_as(NULL); break;
    case CMD_PROPERTIES:    tools_commit(); open_properties(); break;
    case CMD_EXIT:          request(ACTION_EXIT); break;
    case CMD_UNDO:          undo_redo(false); break;
    case CMD_REDO:          undo_redo(true); break;
    case CMD_CUT:
        if (copy_selection())
            tools_delete_selection();
        break;
    case CMD_COPY:
        if (copy_selection() && app.status[0] == '\0')
            status_message(false, "Copied.");
        break;
    case CMD_PASTE:         paste(); break;
    case CMD_PASTE_FROM:    paste_from(); break;
    case CMD_DELETE:        tools_delete_selection(); break;
    case CMD_SELECT_ALL:    tools_select_all(); break;
    case CMD_INVERT_SELECTION: tools_invert_selection(); break;
    case CMD_TRANSPARENT:
        app.transparent_selection = !app.transparent_selection;
        tools_refresh_live();
        break;
    case CMD_ZOOM_IN:       view_zoom_step(1, cx, cy); break;
    case CMD_ZOOM_OUT:      view_zoom_step(-1, cx, cy); break;
    case CMD_ZOOM_100:      view_zoom_at(ZOOM_ONE, cx, cy); break;
    case CMD_ZOOM_FIT:      view_zoom_fit(); break;
    case CMD_GRID:
        app.grid = !app.grid;
        if (app.view.zoom < ZOOM_GRID && app.grid)
            status_message(false, "The pixel grid shows at 400%% and more.");
        view_damage(app.view.workspace);
        remember_view();
        break;
    case CMD_STATUS_BAR:
        app.status_bar = !app.status_bar;
        remember_view();
        break;
    case CMD_FULL_SCREEN:   set_full_screen(!app.full_screen); break;
    case CMD_CROP:
        if (crop(agent) && agent)
            agent_did("cropped the picture");
        break;
    case CMD_RESIZE:        tools_commit(); open_resize(); break;
    case CMD_ROTATE_RIGHT:
    case CMD_ROTATE_LEFT:
    case CMD_ROTATE_180: {
        enum transform t = c == CMD_ROTATE_RIGHT ? XFORM_ROTATE_RIGHT
                         : c == CMD_ROTATE_LEFT  ? XFORM_ROTATE_LEFT : XFORM_ROTATE_180;
        if (transform(t, "Rotate", agent) && agent)
            agent_did(tools_has_selection() ? "rotated the selection" : "rotated the picture");
        break;
    }
    case CMD_FLIP_VERTICAL:
    case CMD_FLIP_HORIZONTAL:
        if (transform(c == CMD_FLIP_VERTICAL ? XFORM_FLIP_VERTICAL : XFORM_FLIP_HORIZONTAL,
                      "Flip", agent) && agent)
            agent_did(tools_has_selection() ? "flipped the selection" : "flipped the picture");
        break;
    case CMD_EDIT_COLORS:   open_colors(app.active_color); break;
    case CMD_SWAP_COLORS: {
        uint32_t t = app.color[0];
        app.color[0] = app.color[1];
        app.color[1] = t;
        tools_refresh_live();
        break;
    }
    case CMD_SELECT_RECT_TOOL: tool_select(TOOL_SELECT_RECT); break;
    case CMD_SELECT_FREE_TOOL: tool_select(TOOL_SELECT_FREE); break;
    case CMD_NONE:
    case CMD_COUNT:
        break;
    default:
        if (c >= CMD_RECENT_FIRST && c <= CMD_RECENT_LAST) {
            size_t i = (size_t)(c - CMD_RECENT_FIRST);
            if (i < recent_count) {
                strlcpy(recent_pending, recent[i], sizeof recent_pending);
                request(ACTION_OPEN_RECENT);
            }
        }
        break;
    }
}

void command_run(enum command c)
{
    command_from(c, KUI_SOURCE_PERSON);
}

/* ---------------------------------------------------- dialog answers -- */

static void dialog_answer(int button, bool by_agent)
{
    enum purpose purpose = app.dialog.purpose;
    char path[FILE_PATH_MAX], detail[400];
    struct file_info info;
    switch (purpose) {
    case PURPOSE_ASK_SAVE: {
        dialog_close();
        enum action next = pending;
        if (button == 0) {
            if (save_command()) {
                pending = ACTION_NONE;
                perform(next);
            }
        } else if (button == 1) {
            pending = ACTION_NONE;
            perform(next);
        } else {
            pending = ACTION_NONE;
        }
        break;
    }
    case PURPOSE_SAVE_AS:
        if (button != 0) {
            dialog_close();
            pending = ACTION_NONE;
            break;
        }
        trimmed(app.dialog.field, path, sizeof path);
        if (path[0] == '\0' || path[strlen(path) - 1] == '/') {
            dialog_set_error("Type a file name.");
            break;
        }
        if (!has_extension(path))
            strlcpy(path + strlen(path), ".bmp", sizeof path - strlen(path));
        if (picture_format_of(path) == PICTURE_UNSAVED) {
            dialog_set_error(PAINT_SAVE_FORMATS);
            break;
        }
        if (file_stat(path, &info) == 0 && info.type == FILE_TYPE_DIR) {
            dialog_set_error("That is a folder. Type a file name.");
        } else if (file_stat(path, &info) == 0 && strcmp(path, app.path) != 0) {
            strlcpy(replace_path, path, sizeof replace_path);
            snprintf(detail, sizeof detail, "%s already exists. Do you want to replace it?",
                     path_base_name(path));
            static const char *const buttons[] = { "Yes", "No" };
            dialog_message(PURPOSE_REPLACE, ICON_WARNING, "Confirm Save as", detail, buttons,
                           2, 1, 1);
        } else {
            save_as(path);
        }
        break;
    case PURPOSE_REPLACE:
        if (button == 0)
            save_as(replace_path);
        else
            open_save_as(replace_path);     /* back to choosing a name */
        break;
    case PURPOSE_OPEN:
    case PURPOSE_PASTE_FROM: {
        if (button != 0) {
            dialog_close();
            break;
        }
        trimmed(app.dialog.field, path, sizeof path);
        if (path[0] == '\0' || path[strlen(path) - 1] == '/') {
            dialog_set_error("Type the path of a picture.");
            break;
        }
        /* (pasting may open a notice: this dialog closes first, and comes
         * back with the error if the file can't be read) */
        struct dialog keep = app.dialog;
        dialog_close();
        bool ok = purpose == PURPOSE_OPEN ? open_file(path, detail, sizeof detail)
                                          : paste_file(path, detail, sizeof detail);
        if (!ok) {
            app.dialog = keep;
            app.want_focus = FOCUS_DIALOG;
            dialog_set_error(detail);
        }
        break;
    }
    case PURPOSE_PROPERTIES:
        if (button == 0)
            properties_answer(by_agent);
        else
            dialog_close();
        break;
    case PURPOSE_RESIZE:
        if (button == 0)
            resize_answer(by_agent);
        else
            dialog_close();
        break;
    case PURPOSE_COLORS: {
        if (app.dialog.custom_changed)
            save_custom_colors();
        int which = app.dialog.which;
        uint32_t rgb = app.dialog.rgb;
        dialog_close();
        if (button == 0)
            set_color(which, rgb);
        break;
    }
    default:
        dialog_close();
        break;
    }
}

/* Is m for the dialog open now, from someone allowed to answer it? Each
 * dialog is a new layer (its generation in its ids), so a message queued
 * for an older one - its element gone - can't answer this one; and a
 * person-only question takes no agent's answer, whatever kui let through. */
static bool dialog_message_ok(const struct kui_msg *m, kui_id expected)
{
    if (app.dialog.kind == DIALOG_NONE || m->element != expected)
        return false;
    return !(app.dialog.person_only && m->source == KUI_SOURCE_AGENT);
}

/* A field's text changed (or Enter in it). */
static void on_dialog_field(const struct kui_msg *m)
{
    struct dialog *d = &app.dialog;
    bool agent = m->source == KUI_SOURCE_AGENT;
    if (d->kind == DIALOG_PROMPT) {
        if (!dialog_message_ok(m, ui_dialog_field_id()))
            return;
        if (m->value == KUI_EDIT_SUBMIT) {
            dialog_answer(d->focus, agent);
            return;
        }
        size_t n = m->text != NULL ? m->text_len : 0;
        if (n >= sizeof d->field)
            n = sizeof d->field - 1;
        if (n > 0)
            memcpy(d->field, m->text, n);
        d->field[n] = '\0';
        d->error[0] = '\0';                 /* typing makes the old error moot */
        return;
    }
    if (d->kind != DIALOG_PROPERTIES && d->kind != DIALOG_RESIZE && d->kind != DIALOG_COLORS)
        return;
    int f = -1;
    for (int i = 0; i < FF_COUNT && f < 0; i++)
        if (dialog_message_ok(m, ui_form_field_id((enum form_field)i)))
            f = i;
    if (f < 0)
        return;
    if (m->value == KUI_EDIT_SUBMIT) {
        dialog_answer(0, agent);
        return;
    }
    size_t n = m->text != NULL ? m->text_len : 0;
    if (n >= FORM_FIELD_MAX)
        n = FORM_FIELD_MAX - 1;
    if (n > 0)
        memcpy(d->form[f], m->text, n);
    d->form[f][n] = '\0';
    d->error[0] = '\0';
    if (d->kind == DIALOG_RESIZE && (f == FF_HORIZONTAL || f == FF_VERTICAL))
        resize_follow((enum form_field)f);
    else if (d->kind == DIALOG_COLORS)
        colors_field_changed((enum form_field)f);
}

/* The resize dialog's radios (sent with 1, known by id) and check box. */
static void on_dialog_option(const struct kui_msg *m)
{
    struct dialog *d = &app.dialog;
    if (d->kind != DIALOG_RESIZE)
        return;
    if (dialog_message_ok(m, ui_form_option_id(OPT_KEEP_RATIO))) {
        d->keep_ratio = m->value != 0;
        if (d->keep_ratio)
            resize_follow(FF_HORIZONTAL);
        return;
    }
    for (int o = OPT_PERCENT; o <= OPT_PIXELS; o++)
        if (dialog_message_ok(m, ui_form_option_id((enum form_option)o))) {
            bool percent = o == OPT_PERCENT;
            if (percent != d->percent) {
                d->percent = percent;
                resize_reset_fields();
                d->error[0] = '\0';
            }
        }
}

/* ----------------------------------------------------------- keyboard -- */

/* The letter of a Ctrl/Alt shortcut, in any keyboard layout. */
static char shortcut_letter(const struct input_event *e)
{
    uint32_t c = e->codepoint;
    if (c >= 'A' && c <= 'Z')
        c += 'a' - 'A';
    if (c >= 'a' && c <= 'z')
        return (char)c;
    if (e->key >= KEY_A && e->key <= KEY_Z)
        return (char)('a' + (e->key - KEY_A));
    return 0;
}

static void menu_open(int menu)
{
    if (menu == app.menu_open && app.dropdown == DROP_NONE && !app.context_open)
        return;
    menus_close();
    app.menu_open = menu;
    app.menu_generation++;
}

/* The picture's own menu at (x, y) in the window. */
static void context_open(int32_t x, int32_t y)
{
    menus_close();
    app.context_open = true;
    app.context_x = x;
    app.context_y = y;
    app.menu_generation++;
}

/* The picture's menu by keys: at the selection, or the canvas's middle. */
static void context_by_keys(void)
{
    struct gfx_rect r;
    if (app.kui == NULL || !kui_rect_of(kui_app_ui(app.kui), ui_canvas_id(), &r))
        return;
    int32_t x, y;
    workspace_middle(&x, &y);
    struct gfx_rect sel = tools_selection_rect();
    if (tools_has_selection() && !gfx_rect_empty(sel)) {
        struct gfx_rect s = gfx_rect_intersect(view_rect_from_canvas(sel), app.view.workspace);
        if (!gfx_rect_empty(s)) {
            x = s.x + s.w / 2;
            y = s.y + s.h / 2;
        }
    }
    context_open(r.x + x, r.y + y);
}

/* The canvas's keys (it takes them raw: KUI_RAW_KEYS, so the shortcuts
 * are read here, as they were before kui). */
static void on_key(const struct input_event *e)
{
    /* Space held: a drag moves the picture (released: drawing again). */
    if (e->key == KEY_SPACE && !app.text.active) {
        app.space_held = e->action != KEY_ACTION_RELEASE;
        return;
    }
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (app.full_screen) {
        set_full_screen(false);             /* any key ends full screen */
        return;
    }

    bool shift = e->modifiers & MOD_SHIFT;
    bool ctrl = e->modifiers & MOD_CTRL;
    bool alt = e->modifiers & MOD_LEFT_ALT;   /* (right Alt is AltGr: typing) */
    char letter = shortcut_letter(e);

    /* The text box and the tools first: they own typing and Esc. */
    if (tools_key(e))
        return;

    if (alt && !ctrl) {
        int menu = letter == 'f' ? 0 : letter == 'e' ? 1 : letter == 'v' ? 2
                 : letter == 'i' ? 3 : -1;
        if (menu >= 0)
            menu_open(menu);
        return;
    }
    if (ctrl && !alt) {
        switch (e->key) {
        case KEY_EQUAL:
        case KEY_KP_PLUS:   command_run(CMD_ZOOM_IN); return;
        case KEY_MINUS:
        case KEY_KP_MINUS:  command_run(CMD_ZOOM_OUT); return;
        case KEY_0:
        case KEY_KP_0:      command_run(CMD_ZOOM_100); return;
        case KEY_9:         command_run(CMD_ZOOM_FIT); return;
        case KEY_PAGE_UP:   command_run(CMD_ZOOM_IN); return;
        case KEY_PAGE_DOWN: command_run(CMD_ZOOM_OUT); return;
        default:            break;
        }
        if (e->codepoint == '+') {
            command_run(CMD_ZOOM_IN);
            return;
        }
        switch (letter) {
        case 'n': command_run(CMD_NEW); return;
        case 'o': command_run(CMD_OPEN); return;
        case 's': command_run(shift ? CMD_SAVE_AS : CMD_SAVE); return;
        case 'z': command_run(shift ? CMD_REDO : CMD_UNDO); return;
        case 'y': command_run(CMD_REDO); return;
        case 'a': command_run(CMD_SELECT_ALL); return;
        case 'c': command_run(CMD_COPY); return;
        case 'x': command_run(shift ? CMD_CROP : CMD_CUT); return;
        case 'v': command_run(CMD_PASTE); return;
        case 'e': command_run(CMD_PROPERTIES); return;
        case 'w': command_run(CMD_RESIZE); return;
        case 'g': command_run(CMD_GRID); return;
        case 'q': command_run(CMD_EXIT); return;
        default:  break;
        }
        return;
    }
    switch (e->key) {
    case KEY_DELETE:
        command_run(CMD_DELETE);
        return;
    case KEY_F10:
        if (shift)
            context_by_keys();
        else
            menu_open(0);
        return;
    case KEY_MENU:
        context_by_keys();
        return;
    case KEY_F11:
        command_run(CMD_FULL_SCREEN);
        return;
    case KEY_PAGE_UP:
    case KEY_PAGE_DOWN: {
        int64_t page = app.view.workspace.h * 9 / 10;
        view_scroll_to(app.view.scroll_x,
                       app.view.scroll_y + (e->key == KEY_PAGE_UP ? -page : page));
        return;
    }
    case KEY_UP:
    case KEY_DOWN:
    case KEY_LEFT:
    case KEY_RIGHT: {
        /* (tools_key took them when there is a selection to nudge.) */
        int64_t dx = e->key == KEY_LEFT ? -40 : e->key == KEY_RIGHT ? 40 : 0;
        int64_t dy = e->key == KEY_UP ? -40 : e->key == KEY_DOWN ? 40 : 0;
        view_scroll_to(app.view.scroll_x + dx, app.view.scroll_y + dy);
        return;
    }
    default:
        break;
    }
    if (!alt && letter == 'x' && e->codepoint != 0)
        command_run(CMD_SWAP_COLORS);
}

/* -------------------------------------------------------- the pointer -- */

/* kui's modifiers as the tools read them (abi/input.h). */
static uint32_t input_modifiers(uint32_t kui)
{
    return ((kui & KUI_MOD_SHIFT) ? MOD_LEFT_SHIFT : 0) |
           ((kui & KUI_MOD_CTRL) ? MOD_LEFT_CTRL : 0) |
           ((kui & KUI_MOD_ALT) ? MOD_LEFT_ALT : 0);
}

/* A pointer message for one of kui's bars (1.4): it keeps what is near and
 * the thumb's drag; a move scrolls the view, a change of look redraws. */
static uint32_t bar_pointer(struct kui_scrollbar *bar, uint32_t what, int32_t x, int32_t y)
{
    struct kui_msg m = { .size = sizeof m, .what = what, .button = 1, .x = x, .y = y };
    uint32_t did = kui_scrollbar_pointer(bar, &m, x, y, app.scale > 0 ? app.scale : 100);
    if (did & KUI_SCROLLBAR_MOVED) {
        if (bar->across)
            view_scroll_to(bar->position, app.view.scroll_y);
        else
            view_scroll_to(app.view.scroll_x, bar->position);
    }
    if (did & KUI_SCROLLBAR_REDRAW)
        view_damage(bar->rect);
    return did;
}

/* A thumb drag whose up never came ends here. */
static void bar_drop(void)
{
    struct kui_scrollbar *bars[2] = { &app.view.vbar, &app.view.hbar };
    for (int i = 0; i < 2; i++)
        if (bars[i]->dragging) {
            bars[i]->dragging = false;
            view_damage(bars[i]->rect);
        }
}

static void track_mouse(int32_t x, int32_t y)
{
    app.mouse_x = x;
    app.mouse_y = y;
    bool in = gfx_rect_contains(app.view.workspace, x, y);
    if (in) {
        int32_t cx = view_to_canvas_x(x), cy = view_to_canvas_y(y);
        in = cx >= 0 && cy >= 0 && cx < app.img.width && cy < app.img.height;
    }
    app.mouse_in_canvas = in;
}

/* The wheel (kui: lines, + down or + right): scroll, Shift sideways,
 * Ctrl zooms around the pointer (up: in). */
static void wheel(int32_t lines, bool sideways, uint32_t modifiers)
{
    if (lines == 0)
        return;
    if (modifiers & KUI_MOD_CTRL) {
        if (!sideways)
            view_zoom_step(lines < 0 ? 1 : -1, app.mouse_x, app.mouse_y);
        return;
    }
    int64_t step = (int64_t)lines * WHEEL_STEP;
    if (sideways || (modifiers & KUI_MOD_SHIFT))
        view_scroll_to(app.view.scroll_x + step, app.view.scroll_y);
    else
        view_scroll_to(app.view.scroll_x, app.view.scroll_y + step);
    if (app.drag != DRAG_NONE && app.drag != DRAG_THUMB && app.drag != DRAG_PAN)
        tools_pointer(POINTER_DRAG, app.mouse_x, app.mouse_y, 0, 0);  /* it follows */
}

/* A press on the scroll bars: the thumb drags, the track pages. */
static bool press_scrollbars(int32_t x, int32_t y)
{
    struct view *v = &app.view;
    struct kui_scrollbar *bars[2] = { &v->vbar, &v->hbar };
    for (int i = 0; i < 2; i++) {
        if (kui_scrollbar_hit(bars[i], x, y, app.scale) == KUI_SCROLLBAR_NONE)
            continue;
        bar_pointer(bars[i], KUI_WHAT_DOWN, x, y);
        if (bars[i]->dragging) {
            app.drag = DRAG_THUMB;
            drag.bar = bars[i];
        }
        return true;
    }
    return false;
}

/* A right press that did the tool's colour-2 work: the menu kui sends
 * after its release (a right-click that didn't move) is not wanted. */
static bool right_used;

/* The tools that take the right button (the others: the menu). */
static bool right_draws(int32_t x, int32_t y)
{
    return app.tool != TOOL_SELECT_RECT && app.tool != TOOL_SELECT_FREE &&
           app.tool != TOOL_TEXT && gfx_rect_contains(app.view.workspace, x, y) &&
           kui_scrollbar_hit(&app.view.vbar, x, y, app.scale) == KUI_SCROLLBAR_NONE &&
           kui_scrollbar_hit(&app.view.hbar, x, y, app.scale) == KUI_SCROLLBAR_NONE;
}

/* The middle button: the picture moves with the pointer. */
static void pan_start(int32_t x, int32_t y)
{
    tools_pointer(POINTER_UP, x, y, 0, 0);  /* (a lost drag ends first) */
    app.drag = DRAG_PAN;
    app.drag_x = x;
    app.drag_y = y;
    drag.pan_x = app.view.scroll_x;
    drag.pan_y = app.view.scroll_y;
}

static void pointer_down(int32_t x, int32_t y, uint32_t modifiers);

static void pointer_down_with(int32_t x, int32_t y, uint32_t button, uint32_t modifiers)
{
    right_used = false;
    if (button == 1) {
        pointer_down(x, y, modifiers);
        return;
    }
    track_mouse(x, y);
    menus_close();
    if (app.full_screen) {
        set_full_screen(false);             /* any click ends full screen */
        right_used = true;
        return;
    }
    if (app.drag == DRAG_THUMB || app.drag == DRAG_PAN)
        app.drag = DRAG_NONE;               /* (an up that never came) */
    bar_drop();
    if (button == 2) {
        if (gfx_rect_contains(app.view.workspace, x, y))
            pan_start(x, y);
        return;
    }
    if (button == 3 && right_draws(x, y)) {
        right_used = true;
        tools_pointer(POINTER_DOWN, x, y, 1, input_modifiers(modifiers));
    }
}

static void pointer_down(int32_t x, int32_t y, uint32_t modifiers)
{
    track_mouse(x, y);
    menus_close();
    if (app.full_screen) {
        set_full_screen(false);             /* a click ends full screen */
        return;
    }
    if (app.drag == DRAG_THUMB || app.drag == DRAG_PAN)
        app.drag = DRAG_NONE;               /* (an up that never came) */
    bar_drop();
    if (press_scrollbars(x, y))
        return;
    if (app.space_held && gfx_rect_contains(app.view.workspace, x, y)) {
        pan_start(x, y);
        return;
    }
    tools_pointer(POINTER_DOWN, x, y, 0, input_modifiers(modifiers));
}

static void pointer_drag(int32_t x, int32_t y, uint32_t modifiers)
{
    track_mouse(x, y);
    switch (app.drag) {
    case DRAG_THUMB:
        bar_pointer(drag.bar, KUI_WHAT_DRAG, x, y);
        return;
    case DRAG_PAN:
        view_scroll_to(drag.pan_x - (x - app.drag_x), drag.pan_y - (y - app.drag_y));
        return;
    default:
        tools_pointer(POINTER_DRAG, x, y, 0, input_modifiers(modifiers));
        return;
    }
}

static void pointer_up(int32_t x, int32_t y, uint32_t modifiers)
{
    if (app.drag == DRAG_THUMB) {
        app.drag = DRAG_NONE;
        bar_pointer(drag.bar, KUI_WHAT_UP, x, y);
        return;
    }
    if (app.drag == DRAG_PAN) {
        app.drag = DRAG_NONE;
        return;
    }
    tools_pointer(POINTER_UP, x, y, 0, input_modifiers(modifiers));
}

/* The canvas's messages: its size, its raw keys, the pointer. */
static void on_canvas(const struct kui_msg *m)
{
    struct view *v = &app.view;
    switch (m->what) {
    case KUI_WHAT_SIZE:
        v->width = (int32_t)m->value;
        v->height = (int32_t)m->last;
        view_layout();
        if (fit_pending)
            initial_zoom();
        view_damage_all();
        if (app.kui != NULL && !app.full_screen)
            kui_frame_points(kui_app_ui(app.kui), &window_w, &window_h);
        if (app.want_focus == FOCUS_NONE && app.dialog.kind == DIALOG_NONE &&
            app.kui != NULL && kui_focused(kui_app_ui(app.kui)) == 0)
            app.want_focus = FOCUS_CANVAS;
        return;
    case KUI_WHAT_RAW_KEY:
        if (m->raw != NULL && m->raw_size == sizeof(struct input_event))
            on_key(m->raw);
        return;
    case KUI_WHAT_HOVER:
        track_mouse(m->x, m->y);
        if (app.drag == DRAG_NONE) {
            bar_pointer(&v->vbar, KUI_WHAT_HOVER, m->x, m->y);
            bar_pointer(&v->hbar, KUI_WHAT_HOVER, m->x, m->y);
            tools_pointer(POINTER_MOVE, m->x, m->y, 0, input_modifiers(m->modifiers));
        }
        return;
    case KUI_WHAT_LEAVE:
        app.mouse_in_canvas = false;
        if (app.drag == DRAG_NONE) {
            bar_pointer(&v->vbar, KUI_WHAT_LEAVE, m->x, m->y);
            bar_pointer(&v->hbar, KUI_WHAT_LEAVE, m->x, m->y);
        }
        return;
    case KUI_WHAT_DOWN:
        pointer_down_with(m->x, m->y, m->button == 0 ? 1 : m->button, m->modifiers);
        return;
    case KUI_WHAT_DRAG:
        pointer_drag(m->x, m->y, m->modifiers);
        return;
    case KUI_WHAT_UP:
        pointer_up(m->x, m->y, m->modifiers);
        return;
    case KUI_WHAT_WHEEL:
        wheel(m->value, m->last == KUI_WHEEL_SIDEWAYS, m->modifiers);
        return;
    case KUI_WHAT_MENU:
        /* The picture's menu (window pixels): a right-click the tool
         * didn't use, the Menu key, Shift+F10 or an agent. */
        if (m->source == KUI_SOURCE_PERSON && right_used) {
            right_used = false;             /* the right button drew */
            return;
        }
        if (app.full_screen) {
            set_full_screen(false);
            return;
        }
        context_open(m->x, m->y);
        return;
    default:
        return;
    }
}

/* ------------------------------------------------- drops (files) -- */

/* A picture dragged from Files onto the window opens (one, a picture). */
static void on_drop(const struct kui_msg *m)
{
    const struct wm_drag_info *d = m->raw_size >= sizeof *d ? m->raw : NULL;
    bool one_picture = d != NULL && d->count == 1 && d->paths != NULL &&
                       d->paths[0] != NULL &&
                       strnlen(d->paths[0], FILE_PATH_MAX) < FILE_PATH_MAX &&
                       is_picture_name(d->paths[0]) && app.dialog.kind == DIALOG_NONE &&
                       (d->actions & WM_DRAG_COPY) != 0;
    switch (m->last) {
    case KUI_DROP_ENTER:
    case KUI_DROP_OVER:
        if (app.kui != NULL && !app.scene)
            kui_drag_answer(app.kui, (uint32_t)m->value, one_picture ? WM_DRAG_COPY : 0);
        if (m->last == KUI_DROP_ENTER)
            status_message(false, "%s", one_picture ? "Drop the picture to open it."
                           : "Paint opens one picture at a time: BMP, PNG, JPEG or GIF.");
        break;
    case KUI_DROP_LEAVE:
        app.status[0] = '\0';
        break;
    case KUI_DROP_DROP:
        app.status[0] = '\0';
        if (one_picture && d->action == WM_DRAG_COPY) {
            strlcpy(recent_pending, d->paths[0], sizeof recent_pending);
            request(ACTION_OPEN_RECENT);
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------- the chooser's answers -- */

/* A Save as through the chooser didn't happen: say why. */
static void saved_failed(int err)
{
    pending = ACTION_NONE;
    char detail[400];
    if (err == -EINVAL && picture_format_of(saving_path) == PICTURE_UNSAVED)
        snprintf(detail, sizeof detail, "%s was not saved. " PAINT_SAVE_FORMATS,
                 path_base_name(saving_path));
    else
        snprintf(detail, sizeof detail, "Paint can't save %s. %s The file was not changed.",
                 path_base_name(saving_path), paint_error_text(err));
    app.status[0] = '\0';                   /* not "Saving..." any more */
    notice(ICON_ERROR, "Save as", detail);
}

/* The chooser answered (ask_chooser): KUI_WHAT_CHOSEN. */
static void chosen(const struct kui_msg *m)
{
    int handle = m->value >= 0 && m->value <= INT32_MAX ? (int)m->value : -1;
    int status = m->value < 0 ? (int)m->value : 0;
    if (choose_request == 0 || (uint64_t)m->last != choose_request) {
        if (handle >= 0)
            handle_close(handle);           /* not ours to keep */
        return;
    }
    const char *what = choose_title(choose_for);
    char path[FILE_PATH_MAX];
    if (status == 0 && (m->text == NULL || m->text_len == 0 || m->text_len >= sizeof path ||
                        memchr(m->text, '\0', m->text_len) != NULL)) {
        status = -ENAMETOOLONG;             /* (the desktop's path: never so) */
        if (handle >= 0)
            handle_close(handle);
        handle = -1;
    }
    if (status != 0) {
        choose_request = 0;
        pending = ACTION_NONE;
        if (status != -ECANCELED) {
            char text[200];
            snprintf(text, sizeof text, "The file chooser failed: %s",
                     paint_error_text(status));
            notice(ICON_ERROR, what, text);
        }
        return;
    }
    memcpy(path, m->text, m->text_len);
    path[m->text_len] = '\0';
    char detail[400];
    if (choose_for == CHOOSE_OPEN) {
        /* The chooser does not stop the person drawing: what was changed
         * since it was asked (the "save changes?" question came before
         * that) is not thrown away unasked. The chosen file then opens by
         * its path once the question is answered. */
        tools_commit();
        if (app.hist.edits != choose_edits && history_modified(&app.hist)) {
            choose_request = 0;
            handle_close(handle);
            strlcpy(recent_pending, path, sizeof recent_pending);
            request(ACTION_OPEN_RECENT);
            return;
        }
    }
    if (choose_for != CHOOSE_SAVE) {
        choose_request = 0;
        struct gfx_surface next;
        int bits;
        uint64_t file_size;
        int err = picture_load_handle(handle, path_base_name(path), &next, &bits, &file_size,
                                      detail, sizeof detail);
        handle_close(handle);
        if (err < 0) {
            pending = ACTION_NONE;
            notice(ICON_ERROR, what, detail);
            return;
        }
        if (choose_for == CHOOSE_PASTE)
            paste_picture(&next);
        else
            opened(&next, path, bits, file_size);
        return;
    }
    /* Save: the format the chosen name says, and only one Paint writes
     * (the person could type "x.jpg"); then the whole picture into the
     * file we were given, closed (it can't be put in place while open),
     * then "commit" - or "drop", so the old file stays as it was. */
    strlcpy(saving_path, path, sizeof saving_path);
    saving_identity = picture_identity;
    saving_format = picture_format_of(path);
    saving_size = 0;
    saving_error = saving_format != PICTURE_UNSAVED ? 0 : -EINVAL;
    if (saving_error == 0) {
        tools_commit();                     /* a floating selection, a shape */
        saving_error = picture_write(handle, &app.img, saving_format, app.bits, &saving_size);
    }
    handle_close(handle);
    if (saving_error == 0)
        history_mark_written(&app.hist);
    int err = 0;
    if (app.scene)
        snprintf(app.scene_log, sizeof app.scene_log, "save finish %s",
                 saving_error == 0 ? "commit" : "drop");
    else
        err = kui_save_finish(app.kui, choose_request, saving_error == 0);
    if (err < 0 && saving_error == 0)
        saving_error = err;
    if (err < 0) {
        choose_request = 0;                 /* no SAVED answer comes: say why now */
        saved_failed(saving_error);
        return;
    }
    status_message(false, "Saving...");
}

/* The chosen file was put in place (or not): KUI_WHAT_SAVED. */
static void saved(const struct kui_msg *m)
{
    if (choose_request == 0 || (uint64_t)m->last != choose_request ||
        choose_for != CHOOSE_SAVE)
        return;
    choose_request = 0;
    int err = saving_error < 0 ? saving_error : m->value < 0 ? (int)m->value : 0;
    if (err < 0) {
        saved_failed(err);
        return;
    }
    remember_file(saving_path);
    if (saving_identity != picture_identity) {
        /* Another picture came meanwhile: the file is saved, but it is
         * not this one's, and what was waiting for it is stale. */
        status_message(false, "Saved %s", saving_path);
        pending = ACTION_NONE;
        return;
    }
    history_mark_saved_written(&app.hist);
    absolute_path(saving_path, app.path, sizeof app.path);
    app.file_size = saving_size;
    said_saved(app.path, saving_format);
    /* What waited for the save (New, Open, Exit) asks again if the person
     * changed the picture after it was written (request() performs it at
     * once when nothing is unsaved). */
    enum action next = pending;
    pending = ACTION_NONE;
    if (next != ACTION_NONE)
        request(next);
}

/* ----------------------------------------------- after every message -- */

static void refresh(void)
{
    char title[WM_TITLE_MAX];
    snprintf(title, sizeof title, "%s%s - Paint", history_modified(&app.hist) ? "*" : "",
             picture_name());
    if (strcmp(title, title_shown) == 0 || app.kui == NULL)
        return;
    strlcpy(title_shown, title, sizeof title_shown);
    if (kui_set_title(app.kui, title) < 0)
        (void)kui_set_title(app.kui, "Paint");     /* (a name it refused) */
}

/* One kui timer for the airbrush's next spray (re-armed after every
 * message: the state may have changed what waits). */
static int      tick_timer;
static uint64_t tick_at;

static void arm_timer(void)
{
    if (app.kui == NULL)
        return;
    uint64_t at = tools_next_tick(), now = app_clock();
    if (at == 0) {
        if (tick_timer > 0)
            kui_timer_stop(app.kui, tick_timer);
        tick_timer = 0;
        tick_at = 0;
        return;
    }
    if (at <= now)
        at = now + 1;                       /* (kui's shortest: next turn) */
    if (tick_timer > 0 && tick_at == at)
        return;
    if (tick_timer > 0)
        kui_timer_stop(app.kui, tick_timer);
    int id = kui_timer_start(app.kui, MSG_TICK, (uint32_t)(at - now), false);
    tick_timer = id > 0 ? id : 0;
    tick_at = id > 0 ? at : 0;
}

/* Give the keys to what wants them (a field that just appeared is laid
 * out a frame later: tried again a millisecond on). */
static void apply_focus(void)
{
    if (app.want_focus == FOCUS_NONE || app.kui == NULL)
        return;
    kui_ui *ui = kui_app_ui(app.kui);
    kui_id id;
    bool select = true;
    if (app.want_focus == FOCUS_CANVAS || app.dialog.kind == DIALOG_NONE) {
        id = ui_canvas_id();
        select = false;
    } else {
        switch (app.dialog.kind) {
        case DIALOG_PROMPT:     id = ui_dialog_field_id(); break;
        case DIALOG_PROPERTIES: id = ui_form_field_id(FF_WIDTH); break;
        case DIALOG_RESIZE:     id = ui_form_field_id(FF_HORIZONTAL); break;
        case DIALOG_COLORS:     id = ui_form_field_id(FF_HEX); break;
        default:
            id = ui_dialog_button_id(app.dialog.focus);
            select = false;
            break;
        }
    }
    int r = kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    if (r == -ENOENT && app.focus_tries++ < FOCUS_TRIES &&
        kui_timer_start(app.kui, MSG_FOCUS, 1, false) > 0)
        return;
    if (r == 0 && select)
        (void)kui_text_select(ui, id, 0, SIZE_MAX);   /* typing replaces it */
    app.want_focus = FOCUS_NONE;
    app.focus_tries = 0;
}

/* ------------------------------------------------------ the messages -- */

/* Keys no element took (kui_app_def.keys_msg): in a message, a button's
 * first letter presses it and Left/Right move between the buttons. */
static void on_keys(const struct kui_msg *m)
{
    struct dialog *d = &app.dialog;
    kui_ui *ui = app.kui != NULL ? kui_app_ui(app.kui) : NULL;
    if (d->kind != DIALOG_MESSAGE)
        return;
    if (m->what == KUI_WHAT_TEXT && m->text != NULL && m->text_len == 1) {
        uint32_t c = (uint32_t)m->text[0] | 0x20;
        for (int i = 0; i < d->button_count; i++)
            if (c >= 'a' && c <= 'z' && ((uint32_t)d->buttons[i][0] | 0x20) == c) {
                dialog_answer(i, false);
                return;
            }
    }
    if (m->what == KUI_WHAT_KEY && m->last == 0 && ui != NULL &&
        (m->value == KUI_KEY_LEFT || m->value == KUI_KEY_RIGHT)) {
        int at = d->focus;
        for (int i = 0; i < d->button_count; i++)
            if (kui_focused(ui) == ui_dialog_button_id(i))
                at = i;
        at = (at + (m->value == KUI_KEY_LEFT ? d->button_count - 1 : 1)) % d->button_count;
        (void)kui_act(ui, ui_dialog_button_id(at), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    }
}

/* A drop-down's button: open it (or, open, close it). */
static void on_dropdown(const struct kui_msg *m)
{
    int d = ui_choice(MSG_DROPDOWN, m->element, m->value);
    if (d < 0 || d >= DROP_COUNT)
        return;
    bool was_open = app.dropdown == (enum dropdown)d;
    menus_close();
    if (!was_open) {
        app.dropdown = (enum dropdown)d;
        app.menu_generation++;
    }
}

/* A choice on the ribbon (or its menus): the tools and their styles. */
static void on_choice(const struct kui_msg *m)
{
    int v = ui_choice(m->msg, m->element, m->value);
    menus_close();
    switch (m->msg) {
    case MSG_TOOL:
        if (v >= 0 && v < TOOL_COUNT)
            tool_select((enum tool)v);
        break;
    case MSG_BRUSH:
        if (v >= 0 && v < BRUSH_COUNT) {
            app.brush = (enum brush)v;
            tool_select(TOOL_BRUSH);
        }
        break;
    case MSG_SHAPE:
        if (v >= 0 && v < SHAPE_COUNT) {
            app.shape_kind = (enum shape_kind)v;
            tool_select(TOOL_SHAPE);
        }
        break;
    case MSG_SIZE:
        for (int i = 0; i < SIZE_COUNT; i++)
            if (size_choices[i] == v) {
                app.size = v;
                tools_refresh_live();
            }
        break;
    case MSG_OUTLINE:
    case MSG_FILL:
        if (v == STYLE_NONE || v == STYLE_SOLID) {
            if (m->msg == MSG_OUTLINE)
                app.outline = (enum shape_style)v;
            else
                app.fill = (enum shape_style)v;
            tools_refresh_live();
        }
        break;
    case MSG_FACE:
        if (v >= 0 && v < FACE_COUNT) {
            app.face = (enum text_face)v;
            tools_refresh_live();
        }
        break;
    case MSG_TEXT_SIZE:
        for (int i = 0; i < TEXT_SIZE_COUNT; i++)
            if (text_sizes[i] == v) {
                app.text_size = v;
                tools_refresh_live();
            }
        break;
    case MSG_TEXT_OPAQUE:
        app.text_opaque = !app.text_opaque;
        tools_refresh_live();
        break;
    case MSG_SLOT:
        if (v == 0 || v == 1)
            app.active_color = v;
        break;
    default:
        break;
    }
}

/* A palette swatch: the chosen slot's colour; a right-click, colour 2. */
static void on_swatch(const struct kui_msg *m)
{
    int i = (int)m->value;
    uint32_t c;
    if (i >= 0 && i < PALETTE_COUNT)
        c = palette[i];
    else if (i >= PALETTE_COUNT && i < PALETTE_COUNT + app.custom_count)
        c = app.custom[i - PALETTE_COUNT];
    else
        return;
    set_color(m->what == KUI_WHAT_MENU ? 1 : app.active_color, c);
    if (app.dropdown == DROP_GROUP_COLORS)
        menus_close();                  /* picked from the folded group's menu (K573) */
}

void paint_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    app.kui = a;
    if (!app.scene)
        app.now_ms = uptime_ms();
    bool agent = m->source == KUI_SOURCE_AGENT;
    int32_t cx, cy;
    switch (m->msg) {
    case MSG_CLOSE:
        /* the window's X (or Alt+F4): as File > Exit. A simple dialog is
         * closed first, as Windows does; a question about the person's
         * work stays and comes first */
        if (app.dialog.kind != DIALOG_NONE && !app.dialog.person_only)
            dialog_answer(app.dialog.cancel, false);
        if (app.dialog.kind == DIALOG_NONE)
            request(ACTION_EXIT);
        break;
    case MSG_KEYS:
        on_keys(m);
        break;
    case MSG_CHOICES: {
        kui_ui *ui = kui_app_ui(a);
        const struct kui_theme *t = kui_get_theme(ui);
        app.scale = kui_scale(ui);
        app.dark = kui_get_choices(ui)->dark;
        int err = icons_make(app.scale, app.dark, kui_theme_color(t, KUI_C_TEXT),
                             kui_theme_color(t, KUI_C_DISABLED), kui_theme_color(t, KUI_C_ACCENT));
        if (err < 0)
            status_message(true, "Not enough memory for the tool pictures.");
        view_colors(&app.view.colors, t, app.dark);
        view_damage_all();
        break;
    }
    case MSG_SHOWN:
        app.window_active = m->value != 0;
        if (!app.window_active) {
            app.space_held = false;
            if (app.drag != DRAG_NONE)
                pointer_up(app.mouse_x, app.mouse_y, 0);
        }
        break;
    case MSG_CANVAS:
        on_canvas(m);
        break;
    case MSG_MENU_TITLE: {
        int which = -1;
        for (int i = 0; i < MENU_COUNT; i++)
            if (m->element == ui_menu_title_id(i))
                which = i;
        if (which >= 0 && m->value != 0)
            menu_open(which);
        else
            menus_close();
        break;
    }
    case MSG_MENU_CLOSE:
        menus_close();
        app.want_focus = FOCUS_CANVAS;
        break;
    case MSG_COMMAND:
        menus_close();
        if (m->value > CMD_NONE && m->value < CMD_COUNT)
            command_from((enum command)m->value, m->source);
        break;
    case MSG_DROPDOWN:
        on_dropdown(m);
        break;
    case MSG_TOOL: case MSG_BRUSH: case MSG_SHAPE: case MSG_SIZE: case MSG_OUTLINE:
    case MSG_FILL: case MSG_FACE: case MSG_TEXT_SIZE: case MSG_TEXT_OPAQUE: case MSG_SLOT:
        on_choice(m);
        break;
    case MSG_SWATCH:
        on_swatch(m);
        break;
    case MSG_ZOOM_SLIDER:
        workspace_middle(&cx, &cy);
        if (m->value >= 0 && m->value <= 1000)
            view_zoom_at(zoom_from_permille((uint32_t)m->value), cx, cy);
        break;
    case MSG_ZOOM_OUT:
        command_from(CMD_ZOOM_OUT, m->source);
        break;
    case MSG_ZOOM_IN:
        command_from(CMD_ZOOM_IN, m->source);
        break;
    case MSG_DIALOG:
        /* Esc, or the layer's close: the dialog's Cancel */
        if (dialog_message_ok(m, ui_dialog_id()) && m->what == KUI_WHAT_CLOSE)
            dialog_answer(app.dialog.cancel, agent);
        break;
    case MSG_DIALOG_BUTTON:
        if (m->value >= 0 && m->value < app.dialog.button_count &&
            dialog_message_ok(m, ui_dialog_button_id((int)m->value)))
            dialog_answer((int)m->value, agent);
        break;
    case MSG_DIALOG_FIELD:
        on_dialog_field(m);
        break;
    case MSG_DIALOG_OPTION:
        on_dialog_option(m);
        break;
    case MSG_DIALOG_SWATCH:
        if (app.dialog.kind == DIALOG_COLORS && m->value >= 0) {
            int i = (int)m->value;
            if (i < PALETTE_COUNT)
                colors_set_rgb(palette[i], FF_COUNT);
            else if (i < PALETTE_COUNT + app.custom_count)
                colors_set_rgb(app.custom[i - PALETTE_COUNT], FF_COUNT);
            app.dialog.error[0] = '\0';
        }
        break;
    case MSG_COLOR_SQUARE:
    case MSG_HUE_BAR:
        if (app.dialog.kind == DIALOG_COLORS &&
            (m->what == KUI_WHAT_DOWN || m->what == KUI_WHAT_DRAG || m->what == KUI_WHAT_UP))
            colors_drag(m->msg == MSG_COLOR_SQUARE, m->x, m->y);
        break;
    case MSG_ADD_CUSTOM:
        if (app.dialog.kind == DIALOG_COLORS)
            colors_add_custom();
        break;
    case MSG_CHOOSER:
        if (m->what == KUI_WHAT_CHOSEN)
            chosen(m);
        else if (m->what == KUI_WHAT_SAVED)
            saved(m);
        break;
    case MSG_DROP:
        on_drop(m);
        break;
    case MSG_TICK:
        if (m->value == tick_timer) {
            tick_timer = 0;
            tick_at = 0;
        }
        tools_tick();
        break;
    case MSG_FOCUS:
        break;                              /* apply_focus, below */
    default:
        break;
    }
    refresh();
    apply_focus();
    arm_timer();
}

/* ------------------------------------------------------------- start -- */

static int setup(kui_app *a, void *user)
{
    (void)user;
    app.kui = a;
    kui_ui *ui = kui_app_ui(a);
    int err = ui_setup(ui);
    if (err < 0) {
        printf("paint: can't add the window's templates: %s\n", error_name(-err));
        return err;
    }
    const struct kui_theme *t = kui_get_theme(ui);
    app.scale = kui_scale(ui);
    app.dark = kui_get_choices(ui)->dark;
    err = icons_make(app.scale, app.dark, kui_theme_color(t, KUI_C_TEXT),
                     kui_theme_color(t, KUI_C_DISABLED), kui_theme_color(t, KUI_C_ACCENT));
    if (err < 0) {
        printf("paint: can't make the tool pictures: %s\n", error_name(-err));
        return err;
    }
    view_colors(&app.view.colors, t, app.dark);
    if (!app.scene) {
        int e = kui_accept_drops(a, MSG_DROP);
        if (e < 0 && e != -ENOSYS)
            printf("paint: pictures can't be dropped on the window: %s\n", error_name(-e));
    }
    app.want_focus = FOCUS_CANVAS;
    return 0;
}

struct kui_app_def paint_app_def(int32_t width, int32_t height)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "Paint", .icon = "paint",
        .width = width, .height = height, .resizable = true, .state = &app,
        .view = paint_view, .update = paint_update, .close_msg = MSG_CLOSE,
        .keys_msg = MSG_KEYS, .choices_msg = MSG_CHOICES, .shown_msg = MSG_SHOWN,
        .setup = setup,
    };
}

/* Paint's state before a window: from the settings (prefs NULL: the
 * defaults). */
static void init_state(void)
{
    history_init(&app.hist);
    app.tool = app.previous_tool = TOOL_PENCIL;
    app.brush = BRUSH_ROUND;
    app.shape_kind = SHAPE_RECT;
    app.outline = STYLE_SOLID;
    app.fill = STYLE_NONE;
    app.size = 1;
    app.color[0] = 0x000000u;
    app.color[1] = 0xFFFFFFu;
    app.active_color = 0;
    app.face = FACE_SANS;
    app.text_size = 16;
    app.bits = 24;
    app.menu_open = -1;
    app.dropdown = DROP_NONE;
    app.grid = settings_get_bool(prefs, "view", "grid", true);
    app.status_bar = settings_get_bool(prefs, "view", "status_bar", true);
    app.view.zoom = ZOOM_ONE;
    app.scale = 100;
    app.dark = true;
    app.window_active = true;
}

static void free_state(void)
{
    gfx_surface_free(&own_clip);
    tools_reset();
    selection_free(&app.sel);
    free(app.lasso);
    app.lasso = NULL;
    history_free(&app.hist);
    gfx_surface_free(&app.img);
}

/*
 * The desktop went away and nothing can be asked any more. Unsaved
 * changes are not thrown away: the picture goes into a file in /tmp,
 * and the console says where.
 */
static void rescue_unsaved(void)
{
    tools_commit();
    if (!history_modified(&app.hist))
        return;
    char path[FILE_PATH_MAX], detail[400];
    snprintf(path, sizeof path, "/tmp/paint-recovered-%ld.bmp", (long)getpid());
    if (picture_save(&app.img, path, 24, NULL, detail, sizeof detail) == 0)
        printf("paint: the window was closed from outside; your unsaved picture was saved "
               "to %s\n", path);
    else
        printf("paint: the window was closed from outside and the unsaved picture could not "
               "be saved: %s\n", detail);
}

/* ---------------------------------------------------- the scenes -- */

/*
 * THE SCENES: Paint headless (kui_app_create, no window) with a made-up
 * picture, for the golden pictures (selftest.c hashes them; --golden-out
 * saves them) and the window's self-test, which drives the same app with
 * keys, clicks and agents' actions. Nothing comes from the machine: no
 * settings, no clipboard of the person's, a clock that moves only when
 * told.
 */
void paint_scene_picture(void)
{
    struct gfx_surface *s = &app.img;
    gfx_fill_rect(s, gfx_surface_rect(s), gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_fill_circle(s, 300.0f, 250.0f, 140.0f, gfx_rgb(0x3A, 0x7B, 0xD5));
    gfx_draw_rect(s, gfx_rect_make(40, 40, 720, 420), 6, gfx_rgb(0xD0, 0x30, 0x30));
    gfx_draw_line_smooth(s, 60.5f, 440.5f, 740.5f, 60.5f, 4.0f, gfx_rgb(0x2E, 0x9E, 0x4F));
    history_mark_saved(&app.hist);
    view_damage_all();
}

static void scene_reset(void)
{
    free_state();
    memset(&app, 0, sizeof app);
    memset(&drag, 0, sizeof drag);
    quitting = false;
    source_bits = 0;
    fit_pending = false;
    pending = ACTION_NONE;
    title_shown[0] = '\0';
    recent_count = 0;
    choose_request = 0;
    tick_timer = 0;
    tick_at = 0;
    own_clip_sequence = 0;
    window_w = window_h = 0;
}

/* The scenes' window (the narrow one is smaller). */
static int32_t scene_w = WINDOW_W_DEFAULT, scene_h = WINDOW_H_DEFAULT;

/* The headless window's size from now on (a self-test's narrow window). */
void paint_scene_size(int32_t width, int32_t height)
{
    scene_w = width;
    scene_h = height;
}

void paint_scene_step(kui_app *a, uint64_t now)
{
    if (now > app.now_ms)
        app.now_ms = now;
    struct kui_event none = { .size = sizeof none, .time_ms = app.now_ms };
    kui_app_tick(a, app.now_ms);
    kui_app_event(a, &none);
    kui_app_frame(a, scene_w, scene_h);
}

/* Describe the window again for state a scene set from outside. */
void paint_scene_poke(kui_app *a)
{
    struct kui_msg m = { .size = sizeof m, .msg = MSG_FOCUS, .source = KUI_SOURCE_PROGRAM };
    kui_app_deliver(a, &m);
    paint_scene_step(a, app.now_ms);
}

int paint_scene_open(kui_app **out, bool dark)
{
    *out = NULL;
    scene_reset();
    app.scene = true;
    app.now_ms = 1000;
    init_state();
    if (!new_picture()) {
        scene_reset();
        return -ENOMEM;
    }
    paint_scene_picture();
    struct kui_app_def def = paint_app_def(WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
    int r = kui_app_create(&def, out);
    if (r < 0) {
        *out = NULL;
        scene_reset();
        return r;
    }
    struct kui_choices choices = { .size = sizeof choices, .dark = dark, .scale = 100,
                                   .text_size = 100, .week_start = 1 };
    r = kui_app_follow(*out, &choices, kui_system_theme(dark));
    if (r >= 0)
        r = kui_app_frame(*out, scene_w, scene_h);
    if (r < 0) {
        paint_scene_close(*out);
        *out = NULL;
        return r;
    }
    paint_scene_step(*out, app.now_ms);
    paint_scene_step(*out, app.now_ms + 1);
    return 0;
}

void paint_scene_close(kui_app *a)
{
    if (a != NULL)
        kui_app_destroy(a);
    scene_reset();
}

int paint_scene(enum paint_scene which, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    if (which < 0 || which >= PAINT_SCENE_COUNT)
        return -EINVAL;
    bool light = which == PAINT_SCENE_MAIN_LIGHT || which == PAINT_SCENE_SAVE_LIGHT;
    /* narrow: the ribbon folds every group it can into one button */
    scene_w = which == PAINT_SCENE_NARROW ? 860 : WINDOW_W_DEFAULT;
    scene_h = which == PAINT_SCENE_NARROW ? 560 : WINDOW_H_DEFAULT;
    kui_app *a = NULL;
    int r = paint_scene_open(&a, !light);
    if (r < 0) {
        scene_w = WINDOW_W_DEFAULT;
        scene_h = WINDOW_H_DEFAULT;
        return r;
    }
    switch (which) {
    case PAINT_SCENE_MENU:
        r = kui_act(kui_app_ui(a), ui_menu_title_id(3), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        break;
    case PAINT_SCENE_TEXT_TOOL:
        r = kui_act(kui_app_ui(a), ui_tool_id(TOOL_TEXT), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        break;
    case PAINT_SCENE_RESIZE:
        command_run(CMD_RESIZE);
        break;
    case PAINT_SCENE_PROPERTIES:
        command_run(CMD_PROPERTIES);
        break;
    case PAINT_SCENE_COLORS:
        app.color[0] = 0x3A7BD5u;
        command_run(CMD_EDIT_COLORS);
        break;
    case PAINT_SCENE_SAVE:
    case PAINT_SCENE_SAVE_LIGHT:
        command_run(CMD_FLIP_HORIZONTAL);   /* a change to ask about */
        command_run(CMD_NEW);
        break;
    default:
        break;
    }
    if (r >= 0) {
        paint_scene_poke(a);
        paint_scene_step(a, app.now_ms + 1);
        paint_scene_step(a, app.now_ms + 1);
        r = gfx_surface_alloc(out, scene_w, scene_h);
    }
    if (r >= 0)
        kui_paint(kui_app_ui(a), out, true);
    else
        memset(out, 0, sizeof *out);
    paint_scene_close(a);
    scene_w = WINDOW_W_DEFAULT;
    scene_h = WINDOW_H_DEFAULT;
    return r < 0 ? r : 0;
}

/* -------------------------------------------------------------- main -- */

static int usage(void)
{
    printf("usage: paint [FILE]       edit a picture (BMP, PNG, JPEG, GIF; saved as BMP or "
           "PNG)\n"
           "       paint --selftest [--golden-out DIR]\n"
           "                          test the picture core and the window, and exit\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
        return paint_selftest(argc, argv);
    if (argc > 2 || (argc == 2 && argv[1][0] == '-'))
        return usage();

    prefs = settings_open("paint");         /* NULL: the defaults */
    load_recent();
    load_custom_colors();
    init_state();

    /* The picture: the file named, or a new one. */
    char message[400] = "";
    if (!new_picture()) {
        printf("paint: not enough memory for a picture\n");
        settings_close(prefs);
        free_state();
        return 1;
    }
    if (argc == 2) {
        struct file_info info;
        if (file_stat(argv[1], &info) == -ENOENT) {
            absolute_path(argv[1], app.path, sizeof app.path);
            if (picture_format_of(app.path) == PICTURE_UNSAVED)
                status_message(false, "New picture: Paint can't save a file named %s (it saves "
                               ".bmp and .png), so Save asks for a name.",
                               path_base_name(argv[1]));
            else
                status_message(false, "New picture: %s is created when you save.",
                               path_base_name(argv[1]));
        } else if (!open_file(argv[1], message, sizeof message)) {
            /* It exists but can't be opened: an Untitled picture, so a
             * save can't overwrite what wasn't loaded. */
            notice(ICON_ERROR, "Open", message);
        }
    }

    int32_t width = (int32_t)settings_get_int_in(prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 480, 4096);
    int32_t height = (int32_t)settings_get_int_in(prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  360, 4096);
    struct kui_app_def def = paint_app_def(width, height);
    int r = kui_run_app(&def);
    if (r < 0 && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT)) {
        def = paint_app_def(WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);    /* too big here */
        r = kui_run_app(&def);
    }
    app.kui = NULL;
    if (r < 0) {
        printf("paint: can't open the window: %s\n", error_name(-r));
        rescue_unsaved();
    } else if (!quitting) {
        rescue_unsaved();                   /* the desktop went: nothing could be asked */
    } else {
        remember_window();
    }
    settings_close(prefs);
    icons_free();
    free_state();
    return r < 0 ? 1 : 0;
}
