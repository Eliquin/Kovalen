/*
 * paint - the Kovalen picture editor.
 *
 *   paint                 a new, white picture ("Untitled")
 *   paint FILE            edit the BMP picture FILE (a new picture saved
 *                         under that name if FILE doesn't exist)
 *   paint --selftest      test the picture core and exit (0 = all passed;
 *                         `paint --selftest big` times a 4000 x 3000 picture)
 *
 * Keys, as in the classic paint programs:
 *
 *   Ctrl+N / O / S, Ctrl+Shift+S   new / open / save / save as
 *   Ctrl+Z / Ctrl+Y                undo / redo
 *   Ctrl+A / C / X / V, Delete     select all / copy / cut / paste / delete
 *   Ctrl+E                         picture properties (its size)
 *   Ctrl+W                         resize and skew
 *   Ctrl+Shift+X                   crop to the selection
 *   Ctrl+ + / - / 0 / 9            zoom in / out / 100% / fit
 *   Ctrl+G                         the pixel grid (at 400% and more)
 *   F11                            full screen (any key or click ends it)
 *   X                              swap colours 1 and 2
 *   arrows                         nudge the selection (Shift: 10 pixels)
 *   Esc                            cancel what is being drawn
 *   Alt+F / E / V / I, F10         the menus
 *
 * The wheel scrolls (Shift: sideways), Ctrl+wheel zooms around the
 * pointer, the middle button drags the picture around.
 *
 * THIS FILE is the program around the picture core: it reads the
 * arguments and the settings, runs the event loop, turns keys and menu
 * choices into COMMANDS, and runs the File actions and the dialogs they
 * need. Drawing with the mouse is in tools.c, what the screen shows in
 * view.c / toolbar.c / chrome.c / dialogs.c.
 *
 * THE EVENT LOOP handles every event that is waiting before it paints,
 * and pointer moves that queue up while a frame is being drawn are
 * COALESCED into the last one (tools.c joins the points of a stroke with
 * lines, so nothing is lost but the wait). Only the damaged rectangles
 * are repainted and presented.
 */
#include "paint.h"

struct app app;
struct fonts fonts;
static struct wm_window *window;
static bool quit;
/* The picture came from a PNG, JPEG or GIF: Save asks for a BMP name. */
static bool app_from_other_format;

/* The size of a new picture. */
#define NEW_W 800
#define NEW_H 500
#define WINDOW_W_DEFAULT 1200
#define WINDOW_H_DEFAULT 700
#define WHEEL_STEP 60               /* window pixels per wheel notch       */

/*
 * What to do once unsaved changes are dealt with. "New", "Open" and
 * "Exit" first ask about unsaved changes; if the user says "Save" and
 * the picture has no name yet, the Save as dialog comes first - so the
 * action waits here and runs when the save succeeded.
 */
enum action { ACTION_NONE, ACTION_NEW, ACTION_OPEN, ACTION_OPEN_RECENT, ACTION_EXIT };
static enum action pending;
static char recent_pending[FILE_PATH_MAX];
static char replace_path[FILE_PATH_MAX];      /* waiting for "replace it?" */

/* The main window's own drags (the tools' are in tools.c). */
static struct {
    struct look_scrollbar *bar;     /* DRAG_THUMB                          */
    int32_t grab;                   /* pointer - thumb start               */
    int64_t pan_x, pan_y;           /* DRAG_PAN: the scroll it started at  */
} drag;

static char title_shown[WM_TITLE_MAX];

/* A copy too big for the system clipboard stays here; it is pasted as
 * long as nothing else has been copied since (the sequence number). */
static struct gfx_surface own_clip;
static uint64_t own_clip_sequence;

/* ----------------------------------------------------------- settings -- */

/*
 * Paint's settings (settings.h; the defaults with their explanations are
 * in res/defaults/paint.conf):
 *   window.width/height   the window's size, remembered when Paint closes
 *   recent.files          the pictures opened or saved lately
 *   colors.custom         the custom colours of the Edit colours dialog
 *   view.grid, view.status_bar
 * Settings are a convenience: if they can't be read or saved, Paint works
 * the same, with the defaults.
 */
static struct settings *prefs;
static char recent[RECENT_MAX][FILE_PATH_MAX];
static size_t recent_count;

static void load_recent(void)
{
    const char *items[RECENT_MAX];
    size_t n = settings_get_list(prefs, "recent", "files", items, RECENT_MAX);
    recent_count = 0;
    for (size_t i = 0; i < n; i++) {
        if (items[i][0] != '/' || strlen(items[i]) >= FILE_PATH_MAX)
            continue;                       /* only absolute paths count */
        strlcpy(recent[recent_count++], items[i], FILE_PATH_MAX);
    }
    const char *paths[RECENT_MAX];
    for (size_t i = 0; i < recent_count; i++)
        paths[i] = recent[i];
    menu_set_recent(paths, recent_count);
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
    for (size_t i = 0; i < n; i++) {
        uint32_t rgb;
        if (color_from_hex(items[i], &rgb))
            app.custom[app.custom_count++] = rgb;
    }
}

static void save_custom_colors(void)
{
    char text[CUSTOM_COUNT][8];
    const char *list[CUSTOM_COUNT];
    for (int i = 0; i < app.custom_count; i++) {
        color_to_hex(app.custom[i], text[i]);
        list[i] = text[i];
    }
    if (settings_set_list(prefs, "colors", "custom", list, (size_t)app.custom_count) == 0)
        settings_save(prefs);
}

static void remember_window(void)
{
    int32_t w = app.view.width, h = app.view.height;
    if (app.full_screen)
        return;                             /* (not a size to come back to) */
    if (w == settings_get_int(prefs, "window", "width", WINDOW_W_DEFAULT) &&
        h == settings_get_int(prefs, "window", "height", WINDOW_H_DEFAULT))
        return;
    settings_set_int(prefs, "window", "width", w);
    settings_set_int(prefs, "window", "height", h);
    settings_save(prefs);
}

static void remember_view(void)
{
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
    view_damage(app.view.status);
}

void notice(enum dialog_icon icon, const char *title, const char *text)
{
    static const char *const ok[] = { "OK" };
    dialog_message(PURPOSE_NOTICE, icon, title, text, ok, 1, 0, 0);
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

/* ------------------------------------------------- the whole picture -- */

/* Which picture is shown: a new one (New, Open) gets a new number, so a
 * Save as that ends after it was replaced can't give the new picture the
 * saved file's name (saved()). */
static uint32_t picture_identity;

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
    /* 100%, or smaller if it doesn't fit. */
    app.view.zoom = ZOOM_ONE;
    app.view.scroll_x = app.view.scroll_y = 0;
    view_layout();
    if (app.img.width > app.view.workspace.w - 2 * CANVAS_PAD - HANDLE_SIZE ||
        app.img.height > app.view.workspace.h - 2 * CANVAS_PAD - HANDLE_SIZE)
        view_zoom_fit();
    if (app.view.zoom > ZOOM_ONE) {
        app.view.zoom = ZOOM_ONE;
        view_layout();
    }
    view_damage_all();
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
    app_from_other_format = false;
    return true;
}

static void opened(struct gfx_surface *next, const char *path, int bits, uint64_t file_size);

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

/* A picture was loaded from `path` (typed, recent, or the chooser's). */
static void opened(struct gfx_surface *next, const char *path, int bits, uint64_t file_size)
{
    take_picture(next);
    absolute_path(path, app.path, sizeof app.path);
    app.bits = bits == 32 ? 32 : 24;
    app.file_size = file_size;
    app_from_other_format = paint_last_format != GFX_FORMAT_BMP;
    remember_file(app.path);
    if (app_from_other_format)
        status_message(false, "Opened a %s picture: Paint saves it as a new BMP file.",
                       gfx_image_format_name(paint_last_format));
}

/* -------------------------------------------------------------- saving -- */

/* The extension Paint saves: true if `path` ends in .bmp (any case). */
static bool has_bmp_extension(const char *path)
{
    size_t n = strlen(path);
    if (n < 4)
        return false;
    const char *e = path + n - 4;
    return e[0] == '.' && (e[1] | 0x20) == 'b' && (e[2] | 0x20) == 'm' && (e[3] | 0x20) == 'p';
}

/* Has the file name an extension at all ("a.png" yes, "dir.x/a" no)? */
static bool has_extension(const char *path)
{
    const char *base = path_base_name(path);
    const char *dot = strrchr(base, '.');
    return dot != NULL && dot != base && dot[1] != '\0';
}

static bool save_to(const char *path, char *detail, size_t size)
{
    tools_commit();                         /* a floating selection, a shape */
    if (picture_save(&app.img, path, app.bits, detail, size) < 0)
        return false;
    history_mark_saved(&app.hist);
    if (path != app.path)
        absolute_path(path, app.path, sizeof app.path);
    app_from_other_format = false;          /* it is a BMP file now */
    app.file_size = picture_file_size(app.img.width, app.img.height, app.bits);
    remember_file(app.path);
    status_message(false, "Saved %s", app.path);
    view_damage(app.view.menu_bar);
    return true;
}

static void perform(enum action action);
static void chosen(const struct wm_choose_info *c);
static void saved(const struct wm_choose_info *c);
static void saved_failed(int err);

/*
 * THE SYSTEM FILE CHOOSER (TK5d; wm.h wm_choose). Open and Save as ask
 * the desktop, whose chooser hands back the file the person chose: for
 * Open, opened for reading; for Save, an empty file to write, which is
 * put in the chosen place (synced, the old file whole until then) once
 * we say so. One request at a time. Without a desktop the typed-path
 * dialogs below are used instead.
 */
#define OPEN_TYPES "bmp png jpg jpeg gif"
#define SAVE_TYPES "bmp"

static uint32_t choose_request;         /* the one open, or 0             */
static uint32_t choose_next = 1;
static unsigned choose_mode;
static int      saving_error;           /* writing the chosen file failed */
static char     saving_path[FILE_PATH_MAX];
static uint32_t saving_identity;        /* the picture being saved        */
static int      saving_bits;            /* what was written: its BMP size */
static int32_t  saving_width, saving_height;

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

/* Ask the chooser. True if it is asked (or one is open already: this
 * one waits for it); false if there is none, so the caller asks itself. */
static bool ask_chooser(unsigned mode, const char *name)
{
    if (choose_request != 0)
        return true;
    if (window == NULL)
        return false;
    char start[FILE_PATH_MAX];
    chooser_folder(start, sizeof start);
    uint32_t request = choose_next++;
    if (choose_next == 0)
        choose_next = 1;
    int err = wm_choose(window, request, mode, start[0] != '\0' ? start : NULL, name,
                        mode == WM_CHOOSE_SAVE ? SAVE_TYPES : OPEN_TYPES);
    if (err == -ENOSYS)
        return false;
    if (err < 0) {
        char text[200];
        snprintf(text, sizeof text, "The file chooser can't be shown: %s",
                 paint_error_text(err));
        pending = ACTION_NONE;
        notice(ICON_ERROR, mode == WM_CHOOSE_SAVE ? "Save as" : "Open", text);
        return true;
    }
    choose_request = request;
    choose_mode = mode;
    return true;
}

/* The name Save as suggests: the picture's, as a .bmp. */
static void suggested_name(char *out, size_t size)
{
    strlcpy(out, app.path[0] != '\0' ? path_base_name(app.path) : "untitled.bmp", size);
    if (app.path[0] != '\0' && app_from_other_format) {
        char *dot = strrchr(out, '.');      /* photo.jpg -> photo.bmp */
        if (dot != NULL && dot != out)
            *dot = '\0';
        strlcpy(out + strlen(out), ".bmp", size - strlen(out));
    }
}

static void open_save_as(const char *value)
{
    if (value == NULL) {
        char name[FILE_NAME_MAX];
        suggested_name(name, sizeof name);
        if (ask_chooser(WM_CHOOSE_SAVE, name))
            return;
    }
    char suggestion[FILE_PATH_MAX];
    if (value != NULL) {
        strlcpy(suggestion, value, sizeof suggestion);
    } else if (app.path[0] != '\0') {
        strlcpy(suggestion, app.path, sizeof suggestion);
        if (app_from_other_format) {
            /* photo.jpg -> photo.bmp */
            char *dot = strrchr(suggestion, '.');
            if (dot != NULL && strchr(dot, '/') == NULL)
                *dot = '\0';
            strlcpy(suggestion + strlen(suggestion), ".bmp",
                    sizeof suggestion - strlen(suggestion));
        }
    } else {
        current_folder(suggestion, sizeof suggestion);
        strlcpy(suggestion + strlen(suggestion), "untitled.bmp",
                sizeof suggestion - strlen(suggestion));
    }
    dialog_prompt(PURPOSE_SAVE_AS, "Save as",
                  app_from_other_format && value == NULL
                      ? "Paint saves BMP pictures: save this one as a new BMP file (a path):"
                      : "Save the picture as a BMP file (a path, e.g. /disk/picture.bmp):",
                  suggestion);
}

/* Ctrl+S: save under the current name, or ask for one. True if saved. */
static bool save_command(void)
{
    /* A PNG, JPEG or GIF is not overwritten with BMP data: ask for a
     * .bmp name instead. */
    if (app.path[0] == '\0' || app_from_other_format) {
        open_save_as(NULL);
        return false;                       /* continues in the dialog */
    }
    char detail[400];
    if (save_to(app.path, detail, sizeof detail))
        return true;
    pending = ACTION_NONE;
    notice(ICON_ERROR, "Save", detail);
    return false;
}

/* Save as `path` from the dialog; on failure the dialog stays with the
 * error, so the user can fix the path. */
static void save_as(const char *path)
{
    char detail[400];
    if (!save_to(path, detail, sizeof detail)) {
        if (dialog_purpose() != PURPOSE_SAVE_AS)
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
        if (ask_chooser(WM_CHOOSE_OPEN, NULL))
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
        quit = true;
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

struct resize_args {
    int32_t width, height, skew_h, skew_v;
    uint32_t fill;
};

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
    if (err == -EFBIG)
        notice(ICON_WARNING, "Paint", "The picture would be too large. Paint edits pictures "
               "of at most 8192 pixels a side and 32 million pixels in all.");
    else
        status_message(true, "Not enough memory to %s.", what);
}

/* Rotate or flip: the selection if there is one, else the picture. */
static void transform(enum transform t, const char *name)
{
    int err;
    if (tools_has_selection()) {
        err = tools_transform_selection(transform_fn, &t);
    } else {
        tools_commit();
        struct gfx_surface next;
        err = image_transformed(&app.img, t, &next);
        if (err == 0)
            replace_picture(&next, name);
    }
    if (err < 0)
        memory_problem(err, "turn the picture");
}

static void crop(void)
{
    if (!tools_has_selection())
        return;
    struct gfx_surface next;
    int err = tools_selection_picture(&next);
    if (err < 0) {
        memory_problem(err, "crop");
        return;
    }
    replace_picture(&next, "Crop");
}

static void resize_answer(void)
{
    struct resize_args a;
    char error[160];
    if (!dialog_resize_values(&a.width, &a.height, &a.skew_h, &a.skew_v, error, sizeof error))
        return;                             /* the dialog shows the error */
    dialog_close();
    a.fill = app.color[1];
    int err;
    if (tools_has_selection()) {
        err = tools_transform_selection(resize_fn, &a);
    } else {
        tools_commit();
        if (a.width == app.img.width && a.height == app.img.height && a.skew_h == 0 &&
            a.skew_v == 0)
            return;
        struct gfx_surface next;
        err = resize_fn(&app.img, &a, &next);
        if (err == 0)
            replace_picture(&next, a.skew_h || a.skew_v ? "Skew" : "Resize");
    }
    if (err < 0)
        memory_problem(err, "resize");
}

static void properties_answer(void)
{
    int32_t w, h;
    if (!dialog_properties_values(&w, &h))
        return;
    dialog_close();
    if (w == app.img.width && h == app.img.height)
        return;
    tools_commit();
    struct gfx_surface next;
    int err = image_canvas_size(&app.img, w, h, gfx_rgb(0xFF, 0xFF, 0xFF), &next);
    if (err < 0)
        memory_problem(err, "change the size");
    else
        replace_picture(&next, "Canvas size");
}

/* ------------------------------------------------------- the clipboard -- */

static bool own_clip_valid(void)
{
    return own_clip.pixels != NULL && clipboard_sequence() == own_clip_sequence;
}

bool paste_available(void)
{
    return own_clip_valid() || clipboard_has(CLIPBOARD_IMAGE);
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
    status_message(true, "Not enough memory to copy.");
    return false;
}

static void paste(void)
{
    struct gfx_surface pic;
    int err;
    if (own_clip_valid())
        err = image_copy_rect(&own_clip, gfx_surface_rect(&own_clip), &pic);
    else
        err = clipboard_get_picture(&pic);
    if (err == -ENOENT) {
        status_message(false, "The clipboard has no picture to paste.");
        return;
    }
    if (err < 0) {
        memory_problem(err, "paste");
        return;
    }
    /* A picture bigger than the canvas: offer to make the canvas fit,
     * mspaint style, without asking - the canvas grows (undoably). */
    if (pic.width > app.img.width || pic.height > app.img.height) {
        tools_commit();
        int32_t w = pic.width > app.img.width ? pic.width : app.img.width;
        int32_t h = pic.height > app.img.height ? pic.height : app.img.height;
        struct gfx_surface bigger;
        if (image_canvas_size(&app.img, w, h, app.color[1], &bigger) == 0)
            replace_picture(&bigger, "Canvas size");
    }
    tools_paste(&pic);
    gfx_surface_free(&pic);                 /* (tools_paste took it: a no-op) */
}

/* ------------------------------------------------------------ commands -- */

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
    menu_close();
    toolbar_popup_close();
    app.full_screen = on;
    view_layout();
    view_damage_all();
}

void command_run(enum command c)
{
    if (!command_enabled(c))
        return;
    struct gfx_rect ws = app.view.workspace;
    int32_t cx = ws.x + ws.w / 2, cy = ws.y + ws.h / 2;
    switch (c) {
    case CMD_NEW:           request(ACTION_NEW); break;
    case CMD_OPEN:          request(ACTION_OPEN); break;
    case CMD_SAVE:          save_command(); break;
    case CMD_SAVE_AS:       tools_commit(); open_save_as(NULL); break;
    case CMD_PROPERTIES:    tools_commit(); dialog_properties(); break;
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
    case CMD_DELETE:        tools_delete_selection(); break;
    case CMD_SELECT_ALL:    tools_select_all(); break;
    case CMD_INVERT_SELECTION: tools_invert_selection(); break;
    case CMD_TRANSPARENT:
        app.transparent_selection = !app.transparent_selection;
        tools_refresh_live();
        toolbar_damage();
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
        view_layout();
        view_damage_all();
        remember_view();
        break;
    case CMD_FULL_SCREEN:   set_full_screen(!app.full_screen); break;
    case CMD_CROP:          crop(); break;
    case CMD_RESIZE:        tools_commit(); dialog_resize(); break;
    case CMD_ROTATE_RIGHT:  transform(XFORM_ROTATE_RIGHT, "Rotate"); break;
    case CMD_ROTATE_LEFT:   transform(XFORM_ROTATE_LEFT, "Rotate"); break;
    case CMD_ROTATE_180:    transform(XFORM_ROTATE_180, "Rotate"); break;
    case CMD_FLIP_VERTICAL: transform(XFORM_FLIP_VERTICAL, "Flip"); break;
    case CMD_FLIP_HORIZONTAL: transform(XFORM_FLIP_HORIZONTAL, "Flip"); break;
    case CMD_EDIT_COLORS:   dialog_colors(0); break;
    case CMD_SWAP_COLORS: {
        uint32_t t = app.color[0];
        app.color[0] = app.color[1];
        app.color[1] = t;
        tools_refresh_live();
        toolbar_damage();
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

/* ------------------------------------------------------------- dialogs -- */

static void dialog_answer(int button)
{
    enum purpose purpose = dialog_purpose();
    char path[FILE_PATH_MAX], detail[400];
    struct file_info info;
    switch (purpose) {
    case PURPOSE_ASK_SAVE:
        dialog_close();
        if (button == 0) {
            if (save_command()) {
                enum action next = pending;
                pending = ACTION_NONE;
                perform(next);
            }
        } else if (button == 1) {
            enum action next = pending;
            pending = ACTION_NONE;
            perform(next);
        } else {
            pending = ACTION_NONE;
        }
        break;
    case PURPOSE_SAVE_AS:
        if (button != 0) {
            dialog_close();
            pending = ACTION_NONE;
            break;
        }
        trimmed(dialog_text(), path, sizeof path);
        if (path[0] == '\0' || path[strlen(path) - 1] == '/') {
            dialog_set_error("Type a file name.");
            break;
        }
        if (!has_extension(path))
            strlcpy(path + strlen(path), ".bmp", sizeof path - strlen(path));
        if (!has_bmp_extension(path)) {
            dialog_set_error("Paint saves BMP pictures only (.bmp): Kovalen has no PNG or "
                             "JPEG encoder yet.");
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
        if (button != 0) {
            dialog_close();
            break;
        }
        trimmed(dialog_text(), path, sizeof path);
        if (path[0] == '\0' || path[strlen(path) - 1] == '/')
            dialog_set_error("Type the path of a picture.");
        else if (!open_file(path, detail, sizeof detail))
            dialog_set_error(detail);
        else
            dialog_close();
        break;
    case PURPOSE_PROPERTIES:
        if (button == 0)
            properties_answer();
        else
            dialog_close();
        break;
    case PURPOSE_RESIZE:
        if (button == 0)
            resize_answer();
        else
            dialog_close();
        break;
    case PURPOSE_COLORS: {
        if (dialog_colors_add_custom())
            save_custom_colors();
        if (button == 0) {
            app.color[dialog_colors_which()] = dialog_colors_value();
            tools_refresh_live();
            toolbar_damage();
        }
        dialog_close();
        break;
    }
    default:
        dialog_close();
        break;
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

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (dialog_open()) {
        int button = dialog_key(e);
        if (button >= 0)
            dialog_answer(button);
        return;
    }
    if (app.menu_open >= 0) {
        command_run(menu_key(e));
        return;
    }
    if (toolbar_popup_open() && e->key == KEY_ESCAPE) {
        toolbar_popup_close();
        return;
    }
    if (app.full_screen) {
        set_full_screen(false);             /* any key ends full screen */
        return;
    }

    bool shift = e->modifiers & MOD_SHIFT;
    bool ctrl = e->modifiers & MOD_CTRL;
    bool alt = e->modifiers & MOD_LEFT_ALT;
    char letter = shortcut_letter(e);

    /* The text box and the tools first: they own typing and Esc. */
    if (tools_key(e))
        return;

    if (alt && !ctrl) {
        int menu = letter == 'f' ? 0 : letter == 'e' ? 1 : letter == 'v' ? 2 : letter == 'i' ? 3
                                                                                           : -1;
        if (menu >= 0) {
            menu_open(menu, true);
            return;
        }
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
        menu_open(0, true);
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
    if (!alt && (letter == 'x') && e->codepoint != 0)
        command_run(CMD_SWAP_COLORS);
}

/* -------------------------------------------------------------- mouse -- */

static void set_hot(struct look_scrollbar *bar, enum look_scroll_part part, bool pressed)
{
    if (bar->hot != part || bar->pressed != pressed) {
        bar->hot = part;
        bar->pressed = pressed;
        view_damage(bar->rect);
    }
}

static void track_mouse(const struct input_event *e)
{
    app.mouse_x = e->x;
    app.mouse_y = e->y;
    bool in = gfx_rect_contains(app.view.workspace, e->x, e->y) && !dialog_open();
    if (in) {
        int32_t x = view_to_canvas_x(e->x), y = view_to_canvas_y(e->y);
        in = x >= 0 && y >= 0 && x < app.img.width && y < app.img.height;
    }
    if (in || in != app.mouse_in_canvas)
        view_damage(app.view.status);       /* the position shown */
    app.mouse_in_canvas = in;
}

/* The wheel: scroll, Shift sideways, Ctrl zooms around the pointer. */
static void wheel(const struct input_event *e)
{
    if (e->modifiers & MOD_CTRL) {
        if (e->wheel != 0)
            view_zoom_step(e->wheel > 0 ? 1 : -1, e->x, e->y);
        return;
    }
    int64_t dx = (int64_t)e->hwheel * WHEEL_STEP, dy = 0;
    if (e->modifiers & MOD_SHIFT)
        dx -= (int64_t)e->wheel * WHEEL_STEP;
    else
        dy -= (int64_t)e->wheel * WHEEL_STEP;
    view_scroll_to(app.view.scroll_x + dx, app.view.scroll_y + dy);
    if (app.drag != DRAG_NONE)
        tools_pointer(e);                   /* the stroke follows the picture */
}

/* The main window's own drags: scroll bars, the zoom slider, panning. */
static bool own_drag(const struct input_event *e)
{
    bool released_all = !(e->buttons & (BUTTON_LEFT | BUTTON_MIDDLE));
    switch (app.drag) {
    case DRAG_THUMB: {
        struct look_scrollbar *bar = drag.bar;
        int64_t p = look_scrollbar_position_at(bar, (bar->vertical ? e->y : e->x) - drag.grab);
        if (bar->vertical)
            view_scroll_to(app.view.scroll_x, p);
        else
            view_scroll_to(p, app.view.scroll_y);
        if (released_all) {
            app.drag = DRAG_NONE;
            set_hot(bar, look_scrollbar_hit(bar, e->x, e->y), false);
        }
        return true;
    }
    case DRAG_ZOOM_SLIDER: {
        int32_t z = zoom_from_permille(look_slider_value_at(status_zoom_slider(), e->x));
        struct gfx_rect ws = app.view.workspace;
        view_zoom_at(z, ws.x + ws.w / 2, ws.y + ws.h / 2);
        view_damage(app.view.status);
        if (released_all)
            app.drag = DRAG_NONE;
        return true;
    }
    case DRAG_PAN:
        view_scroll_to(drag.pan_x - (e->x - app.drag_x), drag.pan_y - (e->y - app.drag_y));
        if (released_all)
            app.drag = DRAG_NONE;
        return true;
    default:
        return false;
    }
}

/* A press outside the canvas: the bars, the zoom controls. */
static bool press_chrome(const struct input_event *e)
{
    struct view *v = &app.view;
    struct look_scrollbar *bars[2] = { &v->vbar, &v->hbar };
    for (int i = 0; i < 2; i++) {
        enum look_scroll_part part = look_scrollbar_hit(bars[i], e->x, e->y);
        if (part == LOOK_SCROLL_NONE)
            continue;
        if (part == LOOK_SCROLL_THUMB) {
            struct gfx_rect thumb = look_scrollbar_thumb(bars[i]);
            app.drag = DRAG_THUMB;
            drag.bar = bars[i];
            drag.grab = bars[i]->vertical ? e->y - thumb.y : e->x - thumb.x;
            set_hot(bars[i], part, true);
        } else {
            /* The track: a page towards the click. */
            int64_t page = (bars[i]->vertical ? v->workspace.h : v->workspace.w) * 9 / 10;
            if (part == LOOK_SCROLL_PAGE_BACK)
                page = -page;
            if (bars[i]->vertical)
                view_scroll_to(v->scroll_x, v->scroll_y + page);
            else
                view_scroll_to(v->scroll_x + page, v->scroll_y);
        }
        return true;
    }
    if (gfx_rect_contains(v->status, e->x, e->y)) {
        struct gfx_rect ws = v->workspace;
        int32_t cx = ws.x + ws.w / 2, cy = ws.y + ws.h / 2;
        if (gfx_rect_contains(status_zoom_button(0), e->x, e->y))
            view_zoom_step(-1, cx, cy);
        else if (gfx_rect_contains(status_zoom_button(1), e->x, e->y))
            view_zoom_step(1, cx, cy);
        else if (gfx_rect_contains(status_zoom_slider(), e->x, e->y)) {
            app.drag = DRAG_ZOOM_SLIDER;
            own_drag(e);
        }
        view_damage(v->status);
        return true;
    }
    return false;
}

static void on_pointer(const struct input_event *e)
{
    struct view *v = &app.view;
    track_mouse(e);
    if (dialog_open()) {
        int button = dialog_pointer(e);
        if (button >= 0)
            dialog_answer(button);
        return;
    }
    bool consumed;
    enum command command = menu_pointer(e, &consumed);
    if (consumed) {
        command_run(command);
        return;
    }
    if (toolbar_popup_open() && toolbar_popup_pointer(e))
        return;

    bool pressed = (e->changed & e->buttons & (BUTTON_LEFT | BUTTON_RIGHT | BUTTON_MIDDLE)) != 0;
    if (app.full_screen) {
        if (pressed)
            set_full_screen(false);         /* a click ends full screen */
        return;
    }

    /* A drag in progress keeps the pointer until it ends. */
    if (own_drag(e))
        return;
    if (e->wheel != 0 || e->hwheel != 0) {
        wheel(e);
        return;
    }
    if (app.drag != DRAG_NONE) {
        tools_pointer(e);
        return;
    }

    /* Hovering: menu titles, tool bar, scroll bars. */
    int title = menu_title_at(e->x, e->y);
    if (title != app.menu_bar_hover) {
        app.menu_bar_hover = title;
        view_damage(v->menu_bar);
    }
    set_hot(&v->vbar, look_scrollbar_hit(&v->vbar, e->x, e->y), false);
    set_hot(&v->hbar, look_scrollbar_hit(&v->hbar, e->x, e->y), false);

    if (pressed && title >= 0) {
        menu_open(title, false);
        return;
    }
    if (toolbar_pointer(e))
        return;
    if (pressed && press_chrome(e))
        return;
    if ((e->changed & e->buttons & BUTTON_MIDDLE) &&
        gfx_rect_contains(v->workspace, e->x, e->y)) {
        app.drag = DRAG_PAN;
        app.drag_x = e->x;
        app.drag_y = e->y;
        drag.pan_x = v->scroll_x;
        drag.pan_y = v->scroll_y;
        return;
    }
    tools_pointer(e);
}

/* ------------------------------------------------------------ the frame -- */

static void update_title(void)
{
    char title[WM_TITLE_MAX];
    snprintf(title, sizeof title, "%s%s - Paint", history_modified(&app.hist) ? "*" : "",
             picture_name());
    if (strcmp(title, title_shown) == 0)
        return;
    strlcpy(title_shown, title, sizeof title_shown);
    wm_window_set_title(window, title);
    view_damage(app.view.menu_bar);         /* the name is shown there too */
}

/* Paint one damaged rectangle: every layer, bottom to top, clipped to it. */
static void paint(struct gfx_rect r)
{
    struct gfx_surface *s = app.view.surface;
    gfx_set_clip(s, r);
    if (app.full_screen) {
        view_paint_fullscreen(s, r);
    } else {
        menu_bar_paint(s, r);
        toolbar_paint(s, r);
        view_paint_workspace(s, r);
        status_paint(s, r);
        toolbar_popup_paint(s, r);
        menu_popup_paint(s, r);
    }
    dialog_paint(s, r);
    gfx_reset_clip(s);
}

/* Repaint what was damaged and present it. 0, or -EPIPE (the window is
 * gone). */
static int refresh(void)
{
    struct view *v = &app.view;
    update_title();
    if (!v->visible) {
        v->damage_count = 0;                /* minimized: repaint when shown */
        return 0;
    }
    if (v->damage_count == 0)
        return 0;
    for (int i = 0; i < v->damage_count; i++)
        paint(v->damage[i]);
    int err = wm_window_present(window, v->damage, (size_t)v->damage_count);
    v->damage_count = 0;
    return err == -EPIPE ? err : 0;
}

/* ------------------------------------------- the chooser's answers -- */

/* The chooser answered (ask_chooser). */
static void chosen(const struct wm_choose_info *c)
{
    if (choose_request == 0 || c->request != choose_request) {
        if (c->handle >= 0)
            handle_close(c->handle);    /* not ours to keep */
        return;
    }
    const char *what = choose_mode == WM_CHOOSE_SAVE ? "Save as" : "Open";
    if (c->status != 0) {
        choose_request = 0;
        pending = ACTION_NONE;
        if (c->status != -ECANCELED) {
            char text[200];
            snprintf(text, sizeof text, "The file chooser failed: %s",
                     paint_error_text(c->status));
            notice(ICON_ERROR, what, text);
        }
        return;
    }
    char detail[400];
    if (choose_mode == WM_CHOOSE_OPEN) {
        choose_request = 0;
        struct gfx_surface next;
        int bits;
        uint64_t file_size;
        int err = picture_load_handle(c->handle, path_base_name(c->path), &next, &bits,
                                      &file_size, detail, sizeof detail);
        handle_close(c->handle);
        if (err < 0) {
            notice(ICON_ERROR, what, detail);
            return;
        }
        opened(&next, c->path, bits, file_size);
        return;
    }
    /* Save: only BMP data goes out, and only under a .bmp name (the
     * person could type "x.png"); then the whole picture into the file
     * we were given, closed (it can't be put in place while open), then
     * "commit" - or "drop", so the old file stays as it was. */
    strlcpy(saving_path, c->path, sizeof saving_path);
    saving_identity = picture_identity;
    saving_bits = app.bits;
    saving_width = app.img.width;
    saving_height = app.img.height;
    saving_error = has_bmp_extension(c->path) ? 0 : -EINVAL;
    if (saving_error == 0) {
        tools_commit();                     /* a floating selection, a shape */
        saving_error = picture_write(c->handle, &app.img, app.bits);
    }
    handle_close(c->handle);
    if (saving_error == 0)
        history_mark_written(&app.hist);
    int err = wm_save_finish(c->request, saving_error == 0);
    if (err < 0 && saving_error == 0)
        saving_error = err;
    if (err < 0) {
        /* No SAVED answer comes: say why now. */
        choose_request = 0;
        saved_failed(saving_error);
        return;
    }
    status_message(false, "Saving...");
}

/* A Save as through the chooser didn't happen: say why. */
static void saved_failed(int err)
{
    pending = ACTION_NONE;
    char detail[400];
    if (err == -EINVAL && !has_bmp_extension(saving_path))
        snprintf(detail, sizeof detail,
                 "Paint saves BMP pictures only (.bmp): Kovalen has no PNG or JPEG encoder "
                 "yet. %s was not saved.", path_base_name(saving_path));
    else
        snprintf(detail, sizeof detail, "Paint can't save %s. %s The file was not changed.",
                 path_base_name(saving_path), paint_error_text(err));
    app.status[0] = '\0';                   /* not "Saving..." any more */
    view_damage(app.view.status);
    notice(ICON_ERROR, "Save as", detail);
}

/* The portal put the file in place (or couldn't). */
static void saved(const struct wm_choose_info *c)
{
    if (choose_request == 0 || c->request != choose_request)
        return;
    choose_request = 0;
    int err = saving_error < 0 ? saving_error : c->status;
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
    app_from_other_format = false;          /* it is a BMP file now */
    app.file_size = picture_file_size(saving_width, saving_height, saving_bits);
    status_message(false, "Saved %s", app.path);
    view_damage(app.view.menu_bar);
    enum action next = pending;
    pending = ACTION_NONE;
    perform(next);
}

static void on_event(const struct wm_event *e)
{
    struct view *v = &app.view;
    switch (e->type) {
    case WM_EVENT_KEY:
        on_key(&e->input);
        break;
    case WM_EVENT_POINTER:
        on_pointer(&e->input);
        break;
    case WM_EVENT_FOCUS:
        v->focused = e->on;
        if (!e->on) {
            menu_close();
            toolbar_popup_close();
        }
        break;
    case WM_EVENT_VISIBLE:
        v->visible = e->on;
        if (e->on)
            view_damage_all();
        break;
    case WM_EVENT_RESIZE:
        v->surface = wm_window_surface(window);
        v->width = v->surface->width;
        v->height = v->surface->height;
        view_layout();
        dialog_layout();
        view_damage_all();
        break;
    case WM_EVENT_CLOSE:
        if (!dialog_open())
            request(ACTION_EXIT);
        break;
    case WM_EVENT_CHOSEN:
        chosen(&e->choose);
        break;
    case WM_EVENT_SAVED:
        saved(&e->choose);
        break;
    case WM_EVENT_FRAME:        /* never asks for frames */
    case WM_EVENT_WINDOW_LIST:  /* nor watches the windows */
    case WM_EVENT_MENUBAR:      /* nor tells the panel its menus (K570): */
    case WM_EVENT_MENU_OPEN:    /* it keeps its title bar and menu bar */
    case WM_EVENT_TRAY_MENU:     /* no tray menus */
    case WM_EVENT_SUMMON:        /* only Search is summoned */
    case WM_EVENT_DRAG_ENTER:    /* takes no drops: not answering */
    case WM_EVENT_DRAG_OVER:     /* refuses them (protocol.h)     */
    case WM_EVENT_DRAG_LEAVE:
    case WM_EVENT_DROP:
    case WM_EVENT_SETTINGS:      /* not on kui yet (K483) */
    case WM_EVENT_DRAG_DONE:     /* and starts no drags */
    case WM_EVENT_ATTENTION:     /* only for the secure screen */
        break;
    case WM_EVENT_TRAY:     /* no tray icons */
        break;
    case WM_EVENT_GONE:
        break;                              /* handled by the loop */
    }
}

/* Is this a pointer event that only moves (no buttons, no wheel)? Those
 * can be merged: only the newest position matters. */
static bool plain_move(const struct wm_event *e)
{
    return e->type == WM_EVENT_POINTER && e->input.changed == 0 && e->input.wheel == 0 &&
           e->input.hwheel == 0;
}

/*
 * The window is gone (the desktop stopped) and nothing can be asked any
 * more. Unsaved changes are not thrown away: the picture goes into a
 * file in /tmp, and the console says where.
 */
static void rescue_unsaved(void)
{
    tools_commit();
    if (!history_modified(&app.hist))
        return;
    char path[FILE_PATH_MAX], detail[400];
    snprintf(path, sizeof path, "/tmp/paint-recovered-%ld.bmp", (long)getpid());
    if (picture_save(&app.img, path, 24, detail, sizeof detail) == 0)
        printf("paint: the window was closed from outside; your unsaved picture was saved "
               "to %s\n", path);
    else
        printf("paint: the window was closed from outside and the unsaved picture could not "
               "be saved: %s\n", detail);
}

/* -------------------------------------------------------------- start -- */

static int usage(void)
{
    printf("usage: paint [FILE]       edit a picture (BMP, PNG, JPEG, GIF; saved as BMP)\n"
           "       paint --selftest   test the picture core and exit (0 = passed)\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
        return paint_selftest(argc, argv);
    if (argc > 2 || (argc == 2 && argv[1][0] == '-'))
        return usage();

    fonts.ui = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.small = gfx_font_get(GFX_FONT_SANS, 11);
    fonts.bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    prefs = settings_open("paint");         /* NULL: the defaults */
    load_recent();
    load_custom_colors();

    history_init(&app.hist);
    app.tool = app.previous_tool = TOOL_PENCIL;
    app.brush = BRUSH_ROUND;
    app.shape_kind = SHAPE_RECT;
    app.outline = STYLE_SOLID;
    app.fill = STYLE_NONE;
    app.size = 1;
    app.color[0] = gfx_rgb(0, 0, 0);
    app.color[1] = gfx_rgb(0xFF, 0xFF, 0xFF);
    app.face = FACE_SANS;
    app.text_size = 16;
    app.bits = 24;
    app.menu_open = app.menu_hover = app.menu_bar_hover = -1;
    app.grid = settings_get_bool(prefs, "view", "grid", true);
    app.status_bar = settings_get_bool(prefs, "view", "status_bar", true);
    app.view.zoom = ZOOM_ONE;

    int32_t width = (int32_t)settings_get_int_in(prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 480, 4096);
    int32_t height = (int32_t)settings_get_int_in(prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  360, 4096);
    int err = 0;
    window = wm_window_open("Paint", width, height, WM_FLAG_RESIZABLE, "paint", &err);
    if (window == NULL && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT))
        window = wm_window_open("Paint", WINDOW_W_DEFAULT, WINDOW_H_DEFAULT, WM_FLAG_RESIZABLE,
                                "paint", &err);
    if (window == NULL) {
        printf("paint: can't open a window: %s\n", error_name(err));
        settings_close(prefs);
        history_free(&app.hist);
        return 1;
    }
    struct view *v = &app.view;
    v->window = window;
    v->surface = wm_window_surface(window);
    v->width = v->surface->width;
    v->height = v->surface->height;
    v->focused = v->visible = true;

    /* The picture: the file named, or a new one. */
    char message[400] = "";
    if (!new_picture()) {
        printf("paint: not enough memory for a picture\n");
        wm_window_close(window);
        settings_close(prefs);
        history_free(&app.hist);
        return 1;
    }
    if (argc == 2) {
        struct file_info info;
        if (file_stat(argv[1], &info) == -ENOENT) {
            absolute_path(argv[1], app.path, sizeof app.path);
            status_message(false, "New picture: %s is created when you save.",
                           path_base_name(argv[1]));
        } else if (!open_file(argv[1], message, sizeof message)) {
            /* It exists but can't be opened: an Untitled picture, so a
             * save can't overwrite what wasn't loaded. */
        }
    }
    view_layout();
    view_damage_all();
    if (message[0] != '\0')
        notice(ICON_ERROR, "Open", message);

    bool gone = false;
    while (!quit && !gone) {
        if (refresh() < 0) {
            gone = true;
            break;
        }
        uint64_t timeout = TIMEOUT_FOREVER, at = tools_next_tick(), now = uptime_ms();
        if (at != 0)
            timeout = at > now ? at - now : 0;
        struct wm_event e;
        int r = wm_wait_event(&e, timeout);
        if (r < 0) {
            gone = true;
            break;
        }
        /* Everything already waiting is handled before the next frame;
         * a run of plain moves becomes its last one. */
        for (int batch = 0; r > 0 && batch < 256; batch++) {
            if (e.type == WM_EVENT_GONE) {
                gone = true;
                break;
            }
            struct wm_event next;
            int more = wm_wait_event(&next, 0);
            if (more < 0) {
                on_event(&e);
                gone = true;
                break;
            }
            if (!(more > 0 && plain_move(&e) && plain_move(&next)))
                on_event(&e);
            if (quit)
                break;
            e = next;
            r = more;
        }
        if (r > 0 && !gone && !quit) {
            /* The batch limit was hit with one event in hand: keep it. */
            if (e.type == WM_EVENT_GONE)
                gone = true;
            else
                on_event(&e);
        }
        tools_tick();
    }

    if (gone)
        rescue_unsaved();
    else
        remember_window();
    settings_close(prefs);
    wm_window_close(window);
    gfx_surface_free(&own_clip);
    tools_reset();
    selection_free(&app.sel);
    free(app.lasso);
    history_free(&app.hist);
    gfx_surface_free(&app.img);
    return 0;
}
