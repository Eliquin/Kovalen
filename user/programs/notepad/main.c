/*
 * notepad - the Kovalen plain-text editor.
 *
 *   notepad                 a new, empty document ("Untitled")
 *   notepad FILE            edit FILE (created when saved if it doesn't exist)
 *   notepad FILE:LINE       ...with the caret on that line
 *   notepad --selftest      test the editing core and exit (0 = all passed)
 *   notepad --selftest --golden-out DIR   ...and save the golden pictures
 *
 * On the desktop it is a normal resizable window; from the console (no
 * desktop running) it takes the whole screen. Keys, Windows style:
 *
 *   arrows, Home/End, PgUp/PgDn     move (with Shift: select)
 *   Ctrl+Left/Right, Ctrl+Home/End  by word / to the start or end
 *   Ctrl+Up/Down                    scroll without moving the caret
 *   Ctrl+A / L                      select all / the line
 *   Ctrl+X / C / V                  cut / copy / paste
 *   Ctrl+Z / Ctrl+Y                 undo / redo (also Ctrl+Shift+Z)
 *   Ctrl+Backspace / Ctrl+Delete    delete a word
 *   Tab / Shift+Tab                 on several lines: indent / unindent
 *   Ctrl+F, F3, Shift+F3, Ctrl+H    find, next, previous, replace
 *   Ctrl+G                          go to a line
 *   Ctrl+N / O / S, Ctrl+Shift+S    new / open / save / save as
 *   Ctrl+Plus / Minus / 0           zoom in / out / back to 100 %
 *   Alt+Z                           word wrap on / off
 *   Ctrl+Q                          quit (asks about unsaved changes)
 *   Alt+F/E/S/O/V, F10              the menus
 *
 * The mouse places the caret, drags a selection (the view scrolls when
 * dragging past an edge), double-click selects a word and triple-click a
 * line; the wheel scrolls (with Shift: sideways, with Ctrl: zooms); the
 * slim scrollbars' thumbs drag, and a click on the track pages.
 *
 * THIS FILE is the program around the editing core: it turns input into
 * document commands, runs the File actions and the dialogs they need,
 * keeps the settings, and drives painting (see "the frame" below) and the
 * work done while the user pauses (see "the clock"): counting the widest
 * line, writing the recovery file, noticing the file changed on the disk.
 */
#include "notepad.h"
#include "golden.h"
#include "gfx/system.h"

struct app app;
static struct wm_window *window;
static bool quit;

/* What the open dialog is for (struct dialog's `purpose`). */
enum purpose {
    PURPOSE_NONE,
    PURPOSE_ASK_SAVE,       /* "Save changes to X?" Save / Don't save / Cancel */
    PURPOSE_OPEN,           /* the path to open                               */
    PURPOSE_SAVE_AS,        /* the path to save as                            */
    PURPOSE_REPLACE,        /* "X already exists. Replace it?" Yes / No        */
    PURPOSE_NOTICE,         /* information or an error: just OK               */
    PURPOSE_GO_TO,          /* the line to go to                              */
    PURPOSE_SAVE_FAILED,    /* can't write there: Save as / Cancel            */
    PURPOSE_CHANGED,        /* changed on the disk: Reload / Keep mine        */
    PURPOSE_RECOVER,        /* unsaved text found: Restore / Discard / Later  */
};

/*
 * What to do once unsaved changes are dealt with. "New", "Open", "Exit"
 * and "Reload" all first ask about unsaved changes; if the user says
 * "Save" and the document has no name yet, that needs the Save as dialog
 * first - so the action waits here and runs when the save succeeded.
 */
enum action {
    ACTION_NONE, ACTION_NEW, ACTION_OPEN, ACTION_OPEN_RECENT, ACTION_RELOAD, ACTION_EXIT,
};
static enum action pending;
/* ACTION_OPEN_RECENT: which file. */
static char recent_pending[FILE_PATH_MAX];

/* The path waiting for "replace it?" (PURPOSE_REPLACE). */
static char replace_path[FILE_PATH_MAX];

/* The mouse. */
enum drag {
    DRAG_NONE,
    DRAG_TEXT,              /* selecting text                                 */
    DRAG_THUMB,             /* moving a scrollbar's thumb                     */
    DRAG_REPEAT,            /* holding a scrollbar's track                    */
    DRAG_FIELD,             /* selecting in a find bar field                  */
};
static struct {
    enum drag        drag;
    struct look_scrollbar *bar;     /* DRAG_THUMB / DRAG_REPEAT              */
    enum look_scroll_part part;     /* DRAG_REPEAT: what repeats             */
    int32_t          grab;          /* DRAG_THUMB: pointer - thumb start     */
    uint64_t         next_repeat;   /* DRAG_REPEAT: when, in uptime ms       */
    uint64_t         next_scroll;   /* DRAG_TEXT past an edge: when to scroll */
    int              clicks;        /* 1, 2 (word) or 3 (line)               */
    uint64_t         last_click;
    int32_t          last_x, last_y;
    size_t           unit_from, unit_to;    /* the first word/line selected  */
    int32_t          x, y;          /* where the pointer is now              */
} mouse;

static uint64_t last_input_ms;      /* for the idle-time work                */
static char title_shown[WM_TITLE_MAX];

#define DOUBLE_CLICK_MS   500
#define REPEAT_DELAY_MS   350
#define REPEAT_EVERY_MS   50
#define AUTOSCROLL_MS     40
#define IDLE_MS           300
#define WHEEL_LINES       3
/* Idle work is done in slices this big, so a key pressed meanwhile waits
 * at most one slice. */
#define WIDEST_SLICE      (2u * 1024 * 1024)
#define RECOVERY_SLICE    (4u * 1024 * 1024)
/* The recovery file: written this long after the last key, and at most
 * this often. */
#define RECOVERY_IDLE_MS  1500
#define RECOVERY_EVERY_MS 15000
/* How often the file on the disk is checked for changes by others. */
#define DISK_CHECK_MS     2000

/* ----------------------------------------------------------- settings -- */

/*
 * Notepad's settings (settings.h; the defaults with their explanations are
 * in res/defaults/notepad.conf):
 *   view.font_size       the text's size in pixels (the zoom)
 *   view.word_wrap       wrap long lines at the window's edge
 *   edit.tab_width       columns per tab stop
 *   edit.auto_indent     Enter keeps the line's indentation
 *   edit.insert_spaces   the Tab key types spaces
 *   find.match_case, find.whole_word, find.wrap   the find bar's toggles
 *   window.width/height  the window's size, remembered when Notepad closes
 *   recent.files         the files opened or saved lately, newest first:
 *                        the File menu lists them, and Open / Save as start
 *                        in the folder of the newest
 * Settings are a convenience: if they can't be read or saved, Notepad
 * works the same, with the defaults.
 */
static struct settings *prefs;
static char recent[RECENT_MAX][FILE_PATH_MAX];
static size_t recent_count;

#define WINDOW_W_DEFAULT 760
#define WINDOW_H_DEFAULT 540

/* Write a changed setting at once (a failure only loses the setting). */
static void save_bool(const char *section, const char *key, bool value)
{
    if (settings_set_bool(prefs, section, key, value) == 0)
        settings_save(prefs);
}

static void save_int(const char *section, const char *key, int64_t value)
{
    if (settings_set_int(prefs, section, key, value) == 0)
        settings_save(prefs);
}

/* recent[] from the settings, and into the File menu. */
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

/* The absolute form of path (relative paths are from the working folder). */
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

/* `path` was opened or saved: first in the recent files. Another Notepad
 * may have added files meanwhile: the list is read again first. */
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
        settings_save(prefs);
    load_recent();
}

/* Remember the window's size if it changed. */
static void remember_window(int32_t width, int32_t height)
{
    if (width == settings_get_int(prefs, "window", "width", WINDOW_W_DEFAULT) &&
        height == settings_get_int(prefs, "window", "height", WINDOW_H_DEFAULT))
        return;
    settings_set_int(prefs, "window", "width", width);
    settings_set_int(prefs, "window", "height", height);
    settings_save(prefs);
}

/* ------------------------------------------------------------ helpers -- */

static void set_status(const char *text, bool error)
{
    strlcpy(app.status, text, sizeof app.status);
    app.status_is_error = error;
    view_damage(&app.view, app.view.status);
}

static void notice(enum dialog_icon icon, const char *title, const char *text)
{
    static const char *const ok[] = { "OK" };
    dialog_message(PURPOSE_NOTICE, icon, title, text, ok, 1, 0, 0);
}

/* The folder of the current file (with a '/' at the end), or the
 * working directory: where Open and Save as start. */
static void current_folder(char *out, size_t size)
{
    /* The document's folder; for a new one, that of the newest recent file. */
    const char *path = app.doc.path[0] != '\0' ? app.doc.path
                       : recent_count > 0     ? recent[0]
                                              : "";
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

/* Lines covered by the selection (or the caret's line). */
static void selection_lines(size_t *first, size_t *last)
{
    *first = tb_line_of(&app.doc.text, doc_sel_start(&app.doc));
    *last = tb_line_of(&app.doc.text, doc_sel_end(&app.doc));
}

/* ------------------------------------------------------- recovery file -- */

/* This Notepad's recovery file, and the job writing it (recovery.c). */
static char recovery_file[FILE_PATH_MAX];
static struct recovery_job recovery_job;
static bool recovery_exists;            /* ours is on the disk              */
static uint64_t recovery_generation;    /* the text it holds                */
static uint64_t recovery_last_ms;       /* when the last one was started     */

/* The text is saved or thrown away on purpose: no recovery needed. */
static void recovery_forget(void)
{
    if (recovery_job.active)
        recovery_job_cancel(&recovery_job);
    if (recovery_exists || recovery_file[0] != '\0')
        recovery_delete(recovery_file);
    recovery_exists = false;
}

/* Should a recovery file be written now? */
static bool recovery_due(uint64_t now)
{
    if (!doc_modified(&app.doc) || app.doc.read_only || recovery_job.active)
        return false;
    if (recovery_exists && recovery_generation == app.doc.generation)
        return false;
    return now >= last_input_ms + RECOVERY_IDLE_MS &&
           (recovery_last_ms == 0 || now >= recovery_last_ms + RECOVERY_EVERY_MS);
}

static void recovery_tick(uint64_t now)
{
    if (!doc_modified(&app.doc)) {
        if (recovery_exists || recovery_job.active)
            recovery_forget();          /* undone back to the saved text */
        return;
    }
    if (recovery_due(now)) {
        recovery_last_ms = now;
        if (recovery_job_start(&recovery_job, &app.doc, recovery_file) < 0)
            return;                     /* no room for it: try again later */
    }
    if (recovery_job.active) {
        int r = recovery_job_step(&recovery_job, &app.doc, RECOVERY_SLICE);
        if (r == 1) {
            recovery_exists = true;
            recovery_generation = app.doc.generation;
        }
    }
}

/* ------------------------------------------------------------ the frame -- */

/*
 * Recompute the layout; if the areas moved, everything must be repainted,
 * and if only the scrollbars' ranges changed, just they.
 */
static void update_layout(void)
{
    struct view *v = &app.view;
    struct gfx_rect text = v->text, vbar = v->vbar.rect, hbar = v->hbar.rect;
    int64_t vt = v->vbar.total, vv = v->vbar.visible, vp = v->vbar.position;
    int64_t ht = v->hbar.total, hv = v->hbar.visible, hp = v->hbar.position;
    int32_t wrap_width = v->wrap_width;
    view_layout(v, &app.doc);
    if (memcmp(&text, &v->text, sizeof text) != 0 || memcmp(&vbar, &v->vbar.rect, sizeof vbar) != 0 ||
        memcmp(&hbar, &v->hbar.rect, sizeof hbar) != 0 || wrap_width != v->wrap_width) {
        view_damage_all(v);
        return;
    }
    if (vt != v->vbar.total || vv != v->vbar.visible || vp != v->vbar.position)
        view_damage(v, v->vbar.rect);
    if (ht != v->hbar.total || hv != v->hbar.visible || hp != v->hbar.position)
        view_damage(v, v->hbar.rect);
    if (app.dialog.kind != DIALOG_NONE)
        dialog_layout();
}

static void update_title(void)
{
    char title[WM_TITLE_MAX];
    snprintf(title, sizeof title, "%s%s - Notepad", doc_modified(&app.doc) ? "*" : "",
             doc_name(&app.doc));
    if (strcmp(title, title_shown) == 0)
        return;
    strlcpy(title_shown, title, sizeof title_shown);
    if (window != NULL)                 /* (a scene has none) */
        wm_window_set_title(window, title);
    view_damage(&app.view, app.view.menu_bar);  /* full screen, the title is there */
}

/* What the find bar highlights in the text. */
static void update_highlight(void)
{
    struct view *v = &app.view;
    const char *old = v->highlight;
    size_t old_length = v->highlight_length;
    unsigned old_flags = v->highlight_flags;
    if (app.find.open && app.find.find.length > 0) {
        v->highlight = app.find.find.text;
        v->highlight_length = app.find.find.length;
        v->highlight_flags = (app.find.match_case ? FIND_CASE : 0) |
                             (app.find.whole_word ? FIND_WORD : 0);
    } else {
        v->highlight = NULL;
        v->highlight_length = 0;
    }
    if (old != v->highlight || old_length != v->highlight_length || old_flags != v->highlight_flags)
        view_damage(v, v->text);
}

/* Paint one damaged rectangle: every layer, bottom to top, clipped to it. */
static void paint(struct gfx_rect r)
{
    struct gfx_surface *s = app.view.surface;
    gfx_set_clip(s, r);
    menu_bar_paint(s);
    find_bar_paint(s);
    view_paint_text(&app.view, &app.doc, r);
    view_paint_scrollbars(&app.view);
    status_paint(s);
    dialog_paint(s);
    menu_popup_paint(s);
    gfx_reset_clip(s);
}

/*
 * Bring the screen up to date: lay out, repaint exactly what was damaged,
 * and present those rectangles. Called once per batch of input, so a burst
 * of key repeats costs one frame, not one per key. 0 or -EPIPE.
 */
static int refresh(void)
{
    struct view *v = &app.view;
    update_layout();
    update_title();
    update_highlight();
    if (!v->visible) {
        v->damage_count = 0;                /* minimized: repaint when shown */
        return 0;
    }
    if (v->damage_count == 0)
        return 0;
    view_damage(v, v->status);              /* Ln/Col, size: nearly always changed */
    for (int i = 0; i < v->damage_count; i++)
        paint(v->damage[i]);
    int err = wm_window_present(window, v->damage, (size_t)v->damage_count);
    v->damage_count = 0;
    return err == -EPIPE ? err : 0;
}

/* ------------------------------------------------- after a change -- */

/* An edit was refused: say why (the document is unchanged). */
static void edit_failed(int err)
{
    if (err == -EROFS)
        set_status("This file is open read-only (it does not look like text).", true);
    else if (err == -EFBIG)
        notice(ICON_WARNING, "Notepad", "The document can't grow beyond 1 GB, so this "
               "change was not made.");
    else if (err == -ENOMEM)
        notice(ICON_ERROR, "Notepad", "There is not enough memory for this change. The "
               "document was not changed.");
    else
        set_status(np_error_text(err), true);
}

/*
 * After a command: repaint the lines the old and the new selection cover
 * (and the edited lines, if text changed), keep the caret in view, and
 * forget a passing status message. (first, last) are the selection's
 * lines from BEFORE the command.
 */
static void changed(size_t first, size_t last, int err, bool edited)
{
    if (err < 0) {
        edit_failed(err);
        return;
    }
    view_damage_lines(&app.view, first, last);
    if (edited)
        view_damage_lines(&app.view, app.doc.change_line,
                          app.doc.change_multiline || app.view.wrap ? SIZE_MAX / 2
                                                                    : app.doc.change_line);
    selection_lines(&first, &last);
    view_damage_lines(&app.view, first, last);
    update_layout();                        /* the line count may have changed */
    view_reveal_caret(&app.view, &app.doc);
    if (app.status[0] != '\0')
        set_status("", false);
}

static void move_to(size_t pos, bool extend, bool keep_goal)
{
    size_t first, last;
    selection_lines(&first, &last);
    doc_move(&app.doc, pos, extend, keep_goal);
    changed(first, last, 0, false);
}

static void select_range(size_t anchor, size_t caret)
{
    size_t first, last;
    selection_lines(&first, &last);
    doc_select(&app.doc, anchor, caret);
    changed(first, last, 0, false);
}

/* Run an editing function of the document, then update the screen. */
static void edit(int (*operation)(struct document *))
{
    size_t first, last;
    selection_lines(&first, &last);
    changed(first, last, operation(&app.doc), true);
}

static void type_text(const char *text, size_t length)
{
    size_t first, last;
    selection_lines(&first, &last);
    changed(first, last, doc_type(&app.doc, text, length), true);
}

/* A fresh document is shown from the top. */
/* Which document is shown: a new one (New, Open, recovered) gets a new
 * number, so a Save as that ends after it was replaced can't give the
 * new document the saved file's name (saved()). */
static uint32_t doc_identity;

static void reset_view(void)
{
    doc_identity++;
    app.view.top_line = 0;
    app.view.top_row = 0;
    app.view.scroll_x = 0;
    app.status[0] = '\0';
    update_layout();
    view_damage_all(&app.view);
}

/* ------------------------------------------------------ the clipboard -- */

/*
 * Cut, Copy and Paste use the system clipboard (clipboard.h): text copied
 * here can be pasted in any program, and text copied anywhere - also the
 * paths of files copied in Files - can be pasted here.
 */
static bool copy_selection(void)
{
    size_t n;
    char *text = doc_copy_selection(&app.doc, &n);
    if (n == SIZE_MAX) {
        notice(ICON_ERROR, "Notepad", "There is not enough memory to copy the selection.");
        return false;
    }
    if (text == NULL)
        return false;                       /* nothing selected */
    int err = clipboard_put_text(text, n);
    free(text);
    if (err == -EINVAL) {
        /* The clipboard holds text, and text has no NUL bytes; a binary
         * file opened read-only can have them. */
        notice(ICON_WARNING, "Notepad", "The selection contains NUL bytes, which the "
               "clipboard can't hold as text. Nothing was copied.");
        return false;
    }
    if (err == -EFBIG) {
        notice(ICON_WARNING, "Notepad", "The selection is larger than the clipboard can "
               "hold (4 MB). Nothing was copied.");
        return false;
    }
    if (err < 0) {
        notice(ICON_ERROR, "Notepad", "There is not enough memory to copy the selection.");
        return false;
    }
    return true;
}

/* What Paste inserts: fetched from the clipboard just before the edit. */
static char  *paste_text;
static size_t paste_length;

static int paste_operation(struct document *doc)
{
    return doc_paste(doc, paste_text, paste_length);
}

static void paste(void)
{
    int err;
    paste_text = clipboard_get_text(&paste_length, &err);
    if (paste_text == NULL) {
        if (err == -ENOENT)
            set_status("The clipboard has no text to paste.", false);
        else
            edit_failed(err == -EAGAIN ? -EAGAIN : -ENOMEM);
        return;
    }
    edit(paste_operation);
    free(paste_text);
    paste_text = NULL;
}

static int select_all_operation(struct document *doc)
{
    doc_select(doc, 0, doc_length(doc));
    return 0;
}

static int select_line_operation(struct document *doc)
{
    size_t from, to;
    doc_selected_lines(doc, &from, &to);
    doc_select(doc, from, to);
    return 0;
}

static int indent_operation(struct document *doc)
{
    return doc_indent(doc, app.insert_spaces);
}

/* --------------------------------------------------------------- files -- */

/* Save to `path`; on failure *detail says why. 0 or the error. */
static int save_to(const char *path, char *detail, size_t size)
{
    int err = doc_save(&app.doc, path, detail, size);
    if (err < 0)
        return err;
    recovery_forget();
    remember_file(app.doc.path);
    char message[FILE_PATH_MAX + 16];
    snprintf(message, sizeof message, "Saved %s", app.doc.path);
    set_status(message, false);
    view_damage(&app.view, app.view.menu_bar);
    return 0;
}

static void perform(enum action action);
static bool open_file(const char *path, char *detail, size_t size);
static void chosen(const struct wm_choose_info *c);
static void saved(const struct wm_choose_info *c);

/*
 * THE SYSTEM FILE CHOOSER (TK5d; wm.h wm_choose). Open and Save as ask
 * the desktop, whose chooser hands back the file the person chose: for
 * Open, opened for reading; for Save, an empty file to write, which is
 * put in the chosen place (synced, the old file whole until then) once
 * we say so. One request at a time. Without a desktop (the whole screen
 * is Notepad's) the typed-path dialogs below are used instead.
 */
#define CHOOSER_TYPES "txt"

static uint32_t choose_request;         /* the one open, or 0           */
static uint32_t choose_next = 1;
static unsigned choose_mode;
static int      saving_error;           /* writing the chosen file failed */
static char     saving_path[FILE_PATH_MAX];
static uint32_t saving_identity;        /* the document being saved     */

/* Where the chooser starts: current_folder() as an absolute path
 * without the '/' at its end, or "" (the chooser's first place). */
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
static bool ask_chooser(unsigned mode, const char *start, const char *name)
{
    if (choose_request != 0)
        return true;
    if (window == NULL)
        return false;
    uint32_t request = choose_next++;
    if (choose_next == 0)
        choose_next = 1;
    int err = wm_choose(window, request, mode, start, name, CHOOSER_TYPES);
    if (err == -ENOSYS)
        return false;
    if (err < 0) {
        char text[200];
        snprintf(text, sizeof text, "The file chooser can't be shown: %s", np_error_text(err));
        pending = ACTION_NONE;
        notice(ICON_ERROR, mode == WM_CHOOSE_SAVE ? "Save as" : "Open", text);
        return true;
    }
    choose_request = request;
    choose_mode = mode;
    return true;
}

static void open_save_as(const char *value)
{
    /* Asked afresh (not back from a typed path that failed): the
     * chooser, starting at the file (or in the last folder used, with
     * "untitled.txt"). */
    if (value == NULL) {
        /* The document's folder and name; a new file that doesn't exist
         * yet keeps both too (the portal can't stat it). */
        char folder[FILE_PATH_MAX];
        chooser_folder(folder, sizeof folder);
        if (ask_chooser(WM_CHOOSE_SAVE, folder[0] != '\0' ? folder : NULL,
                        app.doc.path[0] != '\0' ? path_base_name(app.doc.path)
                                                : "untitled.txt"))
            return;
    }
    char suggestion[FILE_PATH_MAX];
    if (value != NULL) {
        strlcpy(suggestion, value, sizeof suggestion);
    } else if (app.doc.path[0] != '\0') {
        strlcpy(suggestion, app.doc.path, sizeof suggestion);
    } else {
        current_folder(suggestion, sizeof suggestion);
        strlcpy(suggestion + strlen(suggestion), "untitled.txt",
                sizeof suggestion - strlen(suggestion));
    }
    dialog_prompt(PURPOSE_SAVE_AS, "Save as", "Save the document as (a path, e.g. /disk/notes.txt):",
                  suggestion);
}

/* A save failed: say why; when it is the file or the disk that can't be
 * written, offer Save as at once (the text is still only in Notepad). */
static void save_failed(int err, const char *detail)
{
    if (err == -EPERM || err == -EACCES || err == -EROFS || err == -ENOSPC) {
        char text[600];
        snprintf(text, sizeof text, "%s Your text is still here: save it under another name "
                 "or on another disk.", detail);
        static const char *const buttons[] = { "Save as...", "Cancel" };
        dialog_message(PURPOSE_SAVE_FAILED, ICON_ERROR, "Save", text, buttons, 2, 0, 1);
        return;
    }
    pending = ACTION_NONE;
    notice(ICON_ERROR, "Save", detail);
}

/* Ctrl+S: save under the current name, or ask for one. True if saved. */
static bool save_command(void)
{
    if (app.doc.path[0] == '\0') {
        open_save_as(NULL);
        return false;                       /* continues in the dialog */
    }
    char detail[400];
    int err = save_to(app.doc.path, detail, sizeof detail);
    if (err == 0)
        return true;
    save_failed(err, detail);
    return false;
}

/* Save as `path` from the dialog; keep the dialog open with the error if
 * it fails, so the user can fix the path. */
static void save_as(const char *path)
{
    char detail[400];
    if (save_to(path, detail, sizeof detail) < 0) {
        if (app.dialog.kind != DIALOG_PROMPT || app.dialog.purpose != PURPOSE_SAVE_AS)
            open_save_as(path);
        strlcpy(app.dialog.error, detail, sizeof app.dialog.error);
        view_damage_all(&app.view);
        return;
    }
    dialog_close();
    enum action next = pending;
    pending = ACTION_NONE;
    perform(next);
}

/* "New", "Open", "Exit", "Reload": first deal with unsaved changes. */
static void request(enum action action)
{
    if (!doc_modified(&app.doc)) {
        perform(action);
        return;
    }
    pending = action;
    char text[300];
    if (action == ACTION_RELOAD)
        snprintf(text, sizeof text, "Reload %s from the disk? Your changes to it will be lost.",
                 doc_name(&app.doc));
    else
        snprintf(text, sizeof text, "Do you want to save the changes to %s?",
                 doc_name(&app.doc));
    if (action == ACTION_RELOAD) {
        static const char *const buttons[] = { "Reload", "Cancel" };
        dialog_message(PURPOSE_CHANGED, ICON_WARNING, "Reload", text, buttons, 2, 1, 1);
        return;
    }
    static const char *const buttons[] = { "Save", "Don't save", "Cancel" };
    dialog_message(PURPOSE_ASK_SAVE, ICON_QUESTION, "Notepad", text, buttons, 3, 0, 2);
}

/* Load the document's file again, keeping the caret on the same line and
 * column and the view where it was (another program changed the file). */
static bool reload(char *detail, size_t size)
{
    char path[FILE_PATH_MAX];
    strlcpy(path, app.doc.path, sizeof path);
    size_t line = tb_line_of(&app.doc.text, app.doc.caret);
    size_t column = doc_column(&app.doc, app.doc.caret);
    size_t top = app.view.top_line;
    int64_t x = app.view.scroll_x;
    if (doc_load(&app.doc, path, detail, size) < 0)
        return false;
    recovery_forget();
    size_t lines = tb_lines(&app.doc.text);
    if (line >= lines)
        line = lines - 1;
    doc_move(&app.doc, doc_pos_at_column(&app.doc, line, column, false), false, false);
    update_layout();
    view_damage_all(&app.view);
    view_scroll_to(&app.view, &app.doc, (int64_t)top, x);
    view_reveal_caret(&app.view, &app.doc);
    return true;
}

static void perform(enum action action)
{
    switch (action) {
    case ACTION_NEW:
        recovery_forget();
        doc_free(&app.doc);
        doc_init(&app.doc);
        doc_set_tab_width(&app.doc, (size_t)settings_get_int_in(prefs, "edit", "tab_width",
                                                                TAB_WIDTH_DEFAULT, 1,
                                                                TAB_WIDTH_MAX));
        reset_view();
        break;
    case ACTION_OPEN: {
        char start[FILE_PATH_MAX];
        chooser_folder(start, sizeof start);
        if (ask_chooser(WM_CHOOSE_OPEN, start[0] != '\0' ? start : NULL, NULL))
            break;
        char folder[FILE_PATH_MAX];
        current_folder(folder, sizeof folder);
        dialog_prompt(PURPOSE_OPEN, "Open", "Open the file (a path, e.g. /disk/notes.txt):",
                      folder);
        /* Only the folder is typed in: put the cursor after it. */
        app.dialog.field.anchor = app.dialog.field.cursor;
        break;
    }
    case ACTION_OPEN_RECENT: {
        char detail[400];
        if (!open_file(recent_pending, detail, sizeof detail))
            notice(ICON_ERROR, "Open", detail);
        else if (detail[0] != '\0')
            notice(app.doc.read_only ? ICON_WARNING : ICON_INFO, "Open", detail);
        break;
    }
    case ACTION_RELOAD: {
        char detail[400];
        if (!reload(detail, sizeof detail))
            notice(ICON_ERROR, "Reload", detail);
        else
            set_status("Reloaded from the disk.", false);
        break;
    }
    case ACTION_EXIT:
        quit = true;
        break;
    case ACTION_NONE:
        break;
    }
}

/* Load `path` (from the Open dialog or the command line). */
static bool open_file(const char *path, char *detail, size_t size)
{
    int tab = (int)app.doc.tab_width;
    int err = doc_load(&app.doc, path, detail, size);
    if (err < 0)
        return false;
    recovery_forget();
    doc_set_tab_width(&app.doc, (size_t)tab);
    reset_view();
    remember_file(app.doc.path);
    return true;
}

/* Copy a dialog field's text without spaces around it. */
static void field_text(const struct look_edit *f, char *out, size_t size)
{
    const char *t = f->text;
    while (*t == ' ')
        t++;
    strlcpy(out, t, size);
    size_t n = strlen(out);
    while (n > 0 && out[n - 1] == ' ')
        out[--n] = '\0';
}

/* "123" or "123:45" -> line (and column), both from 1. */
static bool parse_line(const char *text, size_t *line, size_t *column)
{
    size_t values[2] = { 0, 1 };
    int which = 0;
    bool any = false;
    for (const char *p = text; *p != '\0'; p++) {
        if (*p >= '0' && *p <= '9') {
            if (values[which] > SIZE_MAX / 10 - 10)
                return false;
            values[which] = values[which] * 10 + (size_t)(*p - '0');
            any = true;
        } else if ((*p == ':' || *p == ',') && which == 0 && any) {
            which = 1;
            values[1] = 0;
        } else {
            return false;
        }
    }
    if (!any || values[0] == 0 || values[1] == 0)
        return false;
    *line = values[0];
    *column = values[1];
    return true;
}

/* Put the caret on line:column (from 1), clamped, the line centred. */
static void go_to(size_t line, size_t column)
{
    size_t lines = tb_lines(&app.doc.text);
    if (line > lines)
        line = lines;
    size_t first, last;
    selection_lines(&first, &last);
    doc_move(&app.doc, doc_pos_at_column(&app.doc, line - 1, column - 1, false), false, false);
    changed(first, last, 0, false);
    view_center_caret(&app.view, &app.doc);
}

/* ---------------------------------------------------- recovery, offered -- */

static struct recovery_info offered;

/* Offer the oldest recovery file another Notepad left behind. */
static void offer_recovery(void)
{
    struct recovery_info found[RECOVERY_MAX];
    if (recovery_find(found, RECOVERY_MAX) == 0)
        return;
    offered = found[0];
    char when[64] = "", size[32], text[600];
    if (offered.saved > 0) {
        struct clock_zone zone;
        int64_t local = offered.saved;
        if (clock_zone(&zone) == 0)
            local += (int64_t)zone.offset_minutes * 60;
        int64_t days = local / 86400, secs = local % 86400;
        /* Days since 1970 to a date (the civil-from-days algorithm). */
        int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
        int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
        int64_t day = doy - (153 * mp + 2) / 5 + 1, month = mp < 10 ? mp + 3 : mp - 9;
        int64_t year = yoe + era * 400 + (month <= 2);
        snprintf(when, sizeof when, " on %04ld-%02ld-%02ld at %02ld:%02ld", (long)year,
                 (long)month, (long)day, (long)(secs / 3600), (long)(secs / 60 % 60));
    }
    snprintf(size, sizeof size, "%lu", (unsigned long)offered.length);
    snprintf(text, sizeof text,
             "Notepad was closed without saving %s (%s bytes, last kept%s). Do you want to "
             "restore the unsaved text?",
             offered.path[0] != '\0' ? path_base_name(offered.path) : "an untitled document",
             size, when);
    static const char *const buttons[] = { "Restore", "Discard", "Later" };
    dialog_message(PURPOSE_RECOVER, ICON_QUESTION, "Recover unsaved text", text, buttons, 3, 0, 2);
}

static void recover(void)
{
    char detail[300];
    if (recovery_load(&app.doc, offered.file, detail, sizeof detail) < 0) {
        notice(ICON_ERROR, "Recover unsaved text", detail);
        return;
    }
    doc_set_tab_width(&app.doc, (size_t)settings_get_int_in(prefs, "edit", "tab_width",
                                                            TAB_WIDTH_DEFAULT, 1,
                                                            TAB_WIDTH_MAX));
    reset_view();
    /* Keep it safe as OUR recovery file before the old one goes. */
    if (recovery_write(&app.doc, recovery_file) == 0) {
        recovery_exists = true;
        recovery_generation = app.doc.generation;
        recovery_delete(offered.file);
    }
    set_status("The unsaved text was restored. Save it to keep it.", false);
}

/* ----------------------------------------------------- dialog answers -- */

/* A dialog button was chosen. */
static void dialog_answer(int button)
{
    int purpose = app.dialog.purpose;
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
            recovery_forget();              /* "Don't save" is a decision */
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
        field_text(&app.dialog.field, path, sizeof path);
        if (path[0] == '\0' || path[strlen(path) - 1] == '/') {
            strlcpy(app.dialog.error, "Type a file name.", sizeof app.dialog.error);
            view_damage_all(&app.view);
        } else if (file_stat(path, &info) == 0 && info.type != FILE_TYPE_DIR &&
                   strcmp(path, app.doc.path) != 0) {
            strlcpy(replace_path, path, sizeof replace_path);
            snprintf(detail, sizeof detail, "%s already exists. Do you want to replace it?",
                     path_base_name(path));
            static const char *const buttons[] = { "Yes", "No" };
            dialog_message(PURPOSE_REPLACE, ICON_WARNING, "Confirm Save as", detail, buttons, 2,
                           1, 1);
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
        field_text(&app.dialog.field, path, sizeof path);
        if (path[0] == '\0') {
            strlcpy(app.dialog.error, "Type the path of a file.", sizeof app.dialog.error);
            view_damage_all(&app.view);
        } else if (!open_file(path, detail, sizeof detail)) {
            strlcpy(app.dialog.error, detail, sizeof app.dialog.error);
            view_damage_all(&app.view);
        } else {
            dialog_close();
            if (detail[0] != '\0')
                notice(app.doc.read_only ? ICON_WARNING : ICON_INFO, "Open", detail);
        }
        break;
    case PURPOSE_GO_TO: {
        if (button != 0) {
            dialog_close();
            break;
        }
        size_t line, column;
        field_text(&app.dialog.field, path, sizeof path);
        if (!parse_line(path, &line, &column)) {
            snprintf(app.dialog.error, sizeof app.dialog.error,
                     "Type a line number from 1 to %lu (or line:column).",
                     (unsigned long)tb_lines(&app.doc.text));
            view_damage_all(&app.view);
            break;
        }
        dialog_close();
        go_to(line, column);
        break;
    }
    case PURPOSE_SAVE_FAILED:
        dialog_close();
        if (button == 0)
            open_save_as(NULL);
        else
            pending = ACTION_NONE;
        break;
    case PURPOSE_CHANGED:
        /* "Reload" / "Keep mine" (or Cancel, for File > Reload). */
        dialog_close();
        if (button == 0) {
            pending = ACTION_NONE;
            perform(ACTION_RELOAD);
        } else {
            pending = ACTION_NONE;
            doc_disk_refresh(&app.doc);     /* don't ask again for this change */
        }
        break;
    case PURPOSE_RECOVER:
        dialog_close();
        if (button == 0) {
            recover();
        } else if (button == 1) {
            recovery_delete(offered.file);
            offer_recovery();               /* the next one, if any */
        }
        break;
    default:
        dialog_close();
        break;
    }
}

/* ----------------------------------------------------- the disk's file -- */

static uint64_t next_disk_check;

/* Has another program changed or deleted our file? */
static void check_disk(void)
{
    if (app.dialog.kind != DIALOG_NONE)
        return;                             /* one question at a time */
    enum disk_change change = doc_disk_check(&app.doc);
    if (change == DISK_SAME)
        return;
    char text[400];
    if (change == DISK_GONE) {
        /* Keep the text, and make sure closing asks to save it. */
        app.doc.disk.known = false;
        app.doc.save_point_lost = true;
        snprintf(text, sizeof text, "%s was deleted or moved by another program. Save to "
                 "write it again.", doc_name(&app.doc));
        set_status(text, true);
        return;
    }
    if (!doc_modified(&app.doc)) {
        char detail[400];
        if (reload(detail, sizeof detail)) {
            snprintf(text, sizeof text, "Reloaded: %s was changed by another program.",
                     doc_name(&app.doc));
            set_status(text, false);
        } else {
            doc_disk_refresh(&app.doc);
            set_status(detail, true);
        }
        return;
    }
    snprintf(text, sizeof text, "%s was changed by another program. Reload it from the disk "
             "(your changes are lost), or keep your version (saving it replaces theirs)?",
             doc_name(&app.doc));
    static const char *const buttons[] = { "Reload", "Keep mine" };
    dialog_message(PURPOSE_CHANGED, ICON_WARNING, "File changed", text, buttons, 2, 1, 1);
}

/* ------------------------------------------------------------- find bar -- */

static unsigned find_flags(void)
{
    return (app.find.match_case ? FIND_CASE : 0) | (app.find.whole_word ? FIND_WORD : 0) |
           (app.find.wrap ? FIND_WRAP : 0);
}

static void find_damage(void)
{
    view_damage(&app.view, app.view.find);
    view_damage(&app.view, app.view.text);  /* the highlighted matches */
}

/* Find from `from` (forwards or backwards) and select the match. */
static bool find_from(size_t from, bool backward, bool quiet)
{
    struct find_bar *f = &app.find;
    if (f->find.length == 0)
        return false;
    size_t s, e;
    bool wrapped;
    bool found = doc_find(&app.doc, f->find.text, f->find.length, from,
                          find_flags() | (backward ? FIND_BACKWARD : 0), &s, &e, &wrapped);
    bool was = f->not_found;
    f->not_found = !found;
    if (was != f->not_found)
        find_damage();
    if (!found) {
        if (!quiet)
            set_status("Not found.", true);
        return false;
    }
    select_range(s, e);
    view_center_caret(&app.view, &app.doc);
    if (wrapped)
        set_status(backward ? "Passed the start: went on from the end."
                            : "Passed the end: went on from the start.", false);
    return true;
}

static void find_open(bool replace);

static void find_next(bool backward)
{
    if (app.find.find.length == 0) {
        find_open(app.find.replace);        /* nothing to find yet: ask */
        return;
    }
    find_from(backward ? doc_sel_start(&app.doc) : doc_sel_end(&app.doc), backward, false);
}

/* Open the find bar (with the Replace row when `replace`); a short
 * selection on one line becomes the text to find. */
static void find_open(bool replace)
{
    struct find_bar *f = &app.find;
    f->replace = replace;
    f->open = true;
    f->focus = FIND_FIELD;
    f->hover = f->pressed = FIND_NONE;
    size_t a = doc_sel_start(&app.doc), b = doc_sel_end(&app.doc);
    if (b > a && b - a < FIND_MAX &&
        tb_line_of(&app.doc.text, a) == tb_line_of(&app.doc.text, b)) {
        char text[FIND_MAX + 1];
        tb_copy(&app.doc.text, a, b - a, text);
        text[b - a] = '\0';
        look_edit_set(&f->find, text);
    }
    f->find.anchor = 0;
    f->find.cursor = f->find.length;        /* all selected: typing replaces */
    f->origin = a;
    f->not_found = false;
    app.view.find_h = FIND_ROW_H * (replace ? 2 : 1);
    update_layout();
    view_damage_all(&app.view);
}

static void find_close(void)
{
    if (!app.find.open)
        return;
    app.find.open = false;
    app.find.focus = FIND_NONE;
    app.view.find_h = 0;
    update_layout();
    view_damage_all(&app.view);
}

/* Replace the selection if it is a match, then find the next one. */
static void replace_one(void)
{
    struct find_bar *f = &app.find;
    if (f->find.length == 0)
        return;
    if (app.doc.read_only) {
        edit_failed(-EROFS);
        return;
    }
    size_t a = doc_sel_start(&app.doc), b = doc_sel_end(&app.doc), e;
    if (b > a && doc_match_at(&app.doc, f->find.text, f->find.length, a, find_flags(), &e) &&
        e == b) {
        size_t first, last;
        selection_lines(&first, &last);
        int err = doc_replace(&app.doc, a, b, f->with.text, f->with.length, UNDO_OTHER);
        doc_seal(&app.doc);
        changed(first, last, err, true);
        if (err < 0)
            return;
    }
    find_from(doc_sel_end(&app.doc), false, false);
}

static void replace_all(void)
{
    struct find_bar *f = &app.find;
    if (f->find.length == 0)
        return;
    size_t count, first, last;
    selection_lines(&first, &last);
    int err = doc_replace_all(&app.doc, f->find.text, f->find.length, f->with.text,
                              f->with.length, find_flags(), 0, doc_length(&app.doc), &count);
    if (err < 0) {
        edit_failed(err);
        return;
    }
    if (count > 0) {
        view_damage_all(&app.view);
        changed(first, last, 0, true);
    }
    char text[80];
    snprintf(text, sizeof text, count == 0 ? "Not found." : "Replaced %lu match%s.",
             (unsigned long)count, count == 1 ? "" : "es");
    set_status(text, count == 0);
}

static void toggle_find_option(int part)
{
    struct find_bar *f = &app.find;
    if (part == FIND_TOGGLE_CASE) {
        f->match_case = !f->match_case;
        save_bool("find", "match_case", f->match_case);
    } else if (part == FIND_TOGGLE_WORD) {
        f->whole_word = !f->whole_word;
        save_bool("find", "whole_word", f->whole_word);
    } else {
        f->wrap = !f->wrap;
        save_bool("find", "wrap", f->wrap);
    }
    find_damage();
}

static void find_press(int part, bool shift)
{
    switch (part) {
    case FIND_TOGGLE_CASE:
    case FIND_TOGGLE_WORD:
    case FIND_TOGGLE_WRAP: toggle_find_option(part); break;
    case FIND_PREV:        find_from(doc_sel_start(&app.doc), true, false); break;
    case FIND_NEXT:        find_from(doc_sel_end(&app.doc), shift, false); break;
    case FIND_REPLACE_ONE: replace_one(); break;
    case FIND_REPLACE_ALL: replace_all(); break;
    case FIND_CLOSE:       find_close(); break;
    default: break;
    }
}

/* A key while the find bar has the keyboard; false if it is not the
 * bar's (then the editor handles it: shortcuts work as usual). */
static bool find_key(const struct input_event *e)
{
    struct find_bar *f = &app.find;
    bool shift = e->modifiers & MOD_SHIFT, ctrl = e->modifiers & MOD_CTRL;
    bool alt = e->modifiers & MOD_LEFT_ALT;
    switch (e->key) {
    case KEY_ESCAPE:
        find_close();
        return true;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        if (f->focus == REPLACE_FIELD)
            ctrl ? replace_all() : replace_one();
        else
            find_from(shift ? doc_sel_start(&app.doc) : doc_sel_end(&app.doc), shift, false);
        return true;
    case KEY_TAB:
        if (f->replace) {
            f->focus = f->focus == FIND_FIELD ? REPLACE_FIELD : FIND_FIELD;
            find_damage();
        }
        return true;
    case KEY_F3:
    case KEY_UP:
    case KEY_DOWN:
    case KEY_PAGE_UP:
    case KEY_PAGE_DOWN:
        return false;
    default:
        break;
    }
    if (alt && !ctrl) {
        uint32_t c = e->codepoint | 0x20;
        if (c == 'c' || c == 'w' || c == 'r') {
            toggle_find_option(c == 'c' ? FIND_TOGGLE_CASE
                               : c == 'w' ? FIND_TOGGLE_WORD : FIND_TOGGLE_WRAP);
            return true;
        }
        return false;
    }
    /* Ctrl shortcuts other than the field's own go to the editor. */
    if (ctrl) {
        uint32_t c = e->codepoint | 0x20;
        if (!(c == 'a' || c == 'c' || c == 'x' || c == 'v' || e->key == KEY_LEFT ||
              e->key == KEY_RIGHT || e->key == KEY_BACKSPACE || e->key == KEY_DELETE))
            return false;
    }
    struct look_edit *field = f->focus == REPLACE_FIELD ? &f->with : &f->find;
    size_t old_length = field->length;
    char old[FIND_MAX + 1];
    memcpy(old, field->text, field->length);
    if (look_edit_key(field, e)) {
        find_damage();
        /* Typing in Find searches as you type, from where it began. */
        if (field == &f->find && (field->length != old_length ||
                                  memcmp(old, field->text, old_length) != 0)) {
            if (field->length == 0) {
                f->not_found = false;
                move_to(f->origin, false, false);
            } else {
                find_from(f->origin, false, true);
            }
        }
    }
    return true;
}

/* ---------------------------------------------------------- view things -- */

static void set_wrap(bool wrap)
{
    view_set_wrap(&app.view, &app.doc, wrap);
    save_bool("view", "word_wrap", wrap);
    set_status(wrap ? "Word wrap on." : "Word wrap off.", false);
}

/* Zoom by `step` zoom steps (0: back to 100 %). */
static void zoom(int step)
{
    int i = 0;
    while (i + 1 < ZOOM_STEPS && zoom_sizes[i] < app.text_size)
        i++;
    int32_t size = step == 0 ? ZOOM_DEFAULT_SIZE : zoom_sizes[i];
    if (step > 0 && i + 1 < ZOOM_STEPS)
        size = zoom_sizes[i + 1];
    else if (step < 0 && i > 0)
        size = zoom_sizes[i - 1];
    if (size == app.text_size)
        return;
    app.text_size = fonts_set_text_size(size);
    save_int("view", "font_size", app.text_size);
    update_layout();
    view_damage_all(&app.view);
    view_reveal_caret(&app.view, &app.doc);
    char text[40];
    snprintf(text, sizeof text, "Zoom %d%%", (int)(app.text_size * 100 / ZOOM_DEFAULT_SIZE));
    set_status(text, false);
}

/* ------------------------------------------------------------ commands -- */

static void execute(enum command command)
{
    size_t first, last;
    switch (command) {
    case CMD_NEW:        request(ACTION_NEW); break;
    case CMD_OPEN:       request(ACTION_OPEN); break;
    case CMD_SAVE:       save_command(); break;
    case CMD_SAVE_AS:    open_save_as(NULL); break;
    case CMD_RELOAD:     request(ACTION_RELOAD); break;
    case CMD_EXIT:       request(ACTION_EXIT); break;
    case CMD_UNDO:
    case CMD_REDO: {
        selection_lines(&first, &last);
        int r = command == CMD_UNDO ? doc_undo(&app.doc) : doc_redo(&app.doc);
        if (r == 1) {
            set_status(command == CMD_UNDO ? "Nothing to undo." : "Nothing to redo.", false);
        } else {
            if (r == 0 && app.doc.change_multiline)
                view_damage_all(&app.view);
            changed(first, last, r, true);
        }
        break;
    }
    case CMD_CUT:
        if (!doc_has_selection(&app.doc))
            break;
        if (app.doc.read_only) {
            edit_failed(-EROFS);
            break;
        }
        if (copy_selection())
            edit(doc_delete_selection);
        break;
    case CMD_COPY:
        if (copy_selection())
            set_status("Copied.", false);
        break;
    case CMD_PASTE:
        if (!app.doc.read_only)
            paste();
        else
            edit_failed(-EROFS);
        break;
    case CMD_DELETE:     edit(doc_delete_selection); break;
    case CMD_SELECT_ALL:
        selection_lines(&first, &last);
        changed(first, last, select_all_operation(&app.doc), false);
        break;
    case CMD_SELECT_LINE:
        selection_lines(&first, &last);
        changed(first, last, select_line_operation(&app.doc), false);
        break;
    case CMD_INDENT:     edit(indent_operation); break;
    case CMD_UNINDENT:   edit(doc_unindent); break;
    case CMD_FIND:       find_open(false); break;
    case CMD_REPLACE:    find_open(true); break;
    case CMD_FIND_NEXT:  find_next(false); break;
    case CMD_FIND_PREVIOUS: find_next(true); break;
    case CMD_GO_TO: {
        char text[120], value[32];
        size_t line = tb_line_of(&app.doc.text, app.doc.caret) + 1;
        snprintf(text, sizeof text, "Go to line (1 to %lu; line:column also works):",
                 (unsigned long)tb_lines(&app.doc.text));
        snprintf(value, sizeof value, "%lu", (unsigned long)line);
        dialog_prompt(PURPOSE_GO_TO, "Go to line", text, value);
        break;
    }
    case CMD_WORD_WRAP:  set_wrap(!app.view.wrap); break;
    case CMD_ZOOM_IN:    zoom(1); break;
    case CMD_ZOOM_OUT:   zoom(-1); break;
    case CMD_ZOOM_RESET: zoom(0); break;
    case CMD_EOL_LF:
    case CMD_EOL_CRLF:
    case CMD_EOL_CR: {
        enum line_ending eol = command == CMD_EOL_LF ? EOL_LF
                             : command == CMD_EOL_CRLF ? EOL_CRLF : EOL_CR;
        selection_lines(&first, &last);
        int err = doc_set_line_ending(&app.doc, eol);
        if (err == 0)
            view_damage_all(&app.view);
        changed(first, last, err, true);
        break;
    }
    case CMD_BOM:
        doc_set_bom(&app.doc, !app.doc.bom);
        view_damage(&app.view, app.view.status);
        break;
    case CMD_AUTO_INDENT:
        app.auto_indent = !app.auto_indent;
        save_bool("edit", "auto_indent", app.auto_indent);
        break;
    case CMD_SPACES:
        app.insert_spaces = !app.insert_spaces;
        save_bool("edit", "insert_spaces", app.insert_spaces);
        break;
    case CMD_NONE:
        break;
    default:
        if (command >= CMD_RECENT_FIRST && command <= CMD_RECENT_LAST) {
            size_t i = (size_t)(command - CMD_RECENT_FIRST);
            if (i < recent_count) {
                strlcpy(recent_pending, recent[i], sizeof recent_pending);
                request(ACTION_OPEN_RECENT);
            }
        }
        break;
    }
}

/* ----------------------------------------------------------- keyboard -- */

/* The letter of a Ctrl/Alt shortcut, in any keyboard layout: the input
 * system gives the key's plain character in `codepoint` (see abi/input.h). */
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

static int delete_word_left(struct document *doc)
{
    if (doc_has_selection(doc))
        return doc_delete_selection(doc);
    return doc_replace(doc, doc_word_left(doc, doc->caret), doc->caret, "", 0, UNDO_OTHER);
}

static int delete_word_right(struct document *doc)
{
    if (doc_has_selection(doc))
        return doc_delete_selection(doc);
    return doc_replace(doc, doc->caret, doc_word_right(doc, doc->caret), "", 0, UNDO_OTHER);
}

static int newline_operation(struct document *doc)
{
    return doc_newline(doc, app.auto_indent);
}

/* Tab: on a selection of several lines, indent them; else a tab (or the
 * spaces to the next tab stop). */
static void tab_key(bool shift)
{
    struct document *doc = &app.doc;
    bool lines = doc_has_selection(doc) &&
                 tb_line_of(&doc->text, doc_sel_start(doc)) !=
                     tb_line_of(&doc->text, doc_sel_end(doc));
    if (shift) {
        edit(doc_unindent);
        return;
    }
    if (lines) {
        edit(indent_operation);
        return;
    }
    if (!app.insert_spaces) {
        type_text("\t", 1);
        return;
    }
    char spaces[TAB_WIDTH_MAX];
    size_t col = doc_column(doc, doc_sel_start(doc));
    size_t n = doc->tab_width - col % doc->tab_width;
    memset(spaces, ' ', n);
    type_text(spaces, n);
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (app.dialog.kind != DIALOG_NONE) {
        int button = dialog_key(e);
        if (button >= 0)
            dialog_answer(button);
        return;
    }
    if (app.menu_open >= 0) {
        execute(menu_key(e));
        return;
    }
    if (app.find.open && app.find.focus != FIND_NONE && e->key != KEY_F3 && find_key(e))
        return;

    struct document *doc = &app.doc;
    bool shift = e->modifiers & MOD_SHIFT;
    bool ctrl = e->modifiers & MOD_CTRL;
    bool alt = e->modifiers & MOD_LEFT_ALT;     /* (right Alt is AltGr: typing) */
    char letter = shortcut_letter(e);

    if (alt && !ctrl) {
        static const char titles[MENU_COUNT] = { 'f', 'e', 's', 'o', 'v' };
        for (int i = 0; i < MENU_COUNT; i++)
            if (letter == titles[i]) {
                menu_open(i, true);
                return;
            }
        if (letter == 'z') {
            execute(CMD_WORD_WRAP);
            return;
        }
    }
    if (ctrl && !alt) {
        switch (e->key) {
        case KEY_EQUAL:
        case KEY_KP_PLUS:  execute(CMD_ZOOM_IN); return;
        case KEY_MINUS:
        case KEY_KP_MINUS: execute(CMD_ZOOM_OUT); return;
        case KEY_0:
        case KEY_KP_0:     execute(CMD_ZOOM_RESET); return;
        default: break;
        }
        if (e->codepoint == '+' || e->codepoint == '=') {
            execute(CMD_ZOOM_IN);
            return;
        }
    }
    if (ctrl && !alt && letter != 0) {
        switch (letter) {
        case 'a': execute(CMD_SELECT_ALL); return;
        case 'l': execute(CMD_SELECT_LINE); return;
        case 'c': execute(CMD_COPY); return;
        case 'x': execute(CMD_CUT); return;
        case 'v': execute(CMD_PASTE); return;
        case 'z': execute(shift ? CMD_REDO : CMD_UNDO); return;
        case 'y': execute(CMD_REDO); return;
        case 's': execute(shift ? CMD_SAVE_AS : CMD_SAVE); return;
        case 'o': execute(CMD_OPEN); return;
        case 'n': execute(CMD_NEW); return;
        case 'f': execute(CMD_FIND); return;
        case 'h': execute(CMD_REPLACE); return;
        case 'g': execute(CMD_GO_TO); return;
        case 'q':
        case 'w': execute(CMD_EXIT); return;
        default: break;
        }
    }

    size_t caret = doc->caret;
    switch (e->key) {
    case KEY_LEFT:
        if (!shift && !ctrl && doc_has_selection(doc))
            move_to(doc_sel_start(doc), false, false);
        else
            move_to(ctrl ? doc_word_left(doc, caret) : doc_prev_char(doc, caret), shift, false);
        return;
    case KEY_RIGHT:
        if (!shift && !ctrl && doc_has_selection(doc))
            move_to(doc_sel_end(doc), false, false);
        else
            move_to(ctrl ? doc_word_right(doc, caret) : doc_next_char(doc, caret), shift, false);
        return;
    case KEY_UP:
    case KEY_DOWN: {
        int64_t step = e->key == KEY_UP ? -1 : 1;
        if (ctrl) {
            view_scroll_rows(&app.view, doc, step);
            return;
        }
        move_to(view_vertical(&app.view, doc, step), shift, true);
        return;
    }
    case KEY_PAGE_UP:
    case KEY_PAGE_DOWN: {
        int64_t page = app.view.rows > 1 ? app.view.rows - 1 : 1;
        if (e->key == KEY_PAGE_UP)
            page = -page;
        /* The view moves by a page and the caret with it, staying on the
         * same row of the screen - as in every editor. */
        size_t target = view_vertical(&app.view, doc, page);
        view_scroll_rows(&app.view, doc, page);
        move_to(target, shift, true);
        return;
    }
    case KEY_HOME:
        move_to(ctrl ? 0 : doc_smart_home(doc), shift, false);
        return;
    case KEY_END:
        move_to(ctrl ? doc_length(doc)
                     : tb_line_end(&doc->text, tb_line_of(&doc->text, caret)), shift, false);
        return;
    case KEY_BACKSPACE:
        edit(ctrl ? delete_word_left : doc_backspace);
        return;
    case KEY_DELETE:
        if (shift && !ctrl)
            execute(CMD_CUT);               /* the classic Shift+Delete */
        else
            edit(ctrl ? delete_word_right : doc_delete_forward);
        return;
    case KEY_INSERT:
        if (ctrl)
            execute(CMD_COPY);              /* the classic Ctrl+Insert */
        else if (shift)
            execute(CMD_PASTE);             /* and Shift+Insert */
        return;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        edit(newline_operation);
        return;
    case KEY_TAB:
        if (!ctrl && !alt)
            tab_key(shift);
        return;
    case KEY_F3:
        execute(shift ? CMD_FIND_PREVIOUS : CMD_FIND_NEXT);
        return;
    case KEY_F10:
        menu_open(0, true);
        return;
    case KEY_ESCAPE:
        if (app.find.open)
            find_close();
        else if (doc_has_selection(doc))
            move_to(caret, false, false);
        return;
    default:
        break;
    }

    /* A character to type (not with Ctrl or the left Alt: shortcuts). */
    if (e->codepoint >= 0x20 && e->codepoint != 0x7F && !ctrl && !alt) {
        char bytes[8];
        size_t n = 0;
        if (e->accent != 0)
            n += gfx_utf8_encode(e->accent, bytes);
        n += gfx_utf8_encode(e->codepoint, bytes + n);
        if (n > 0)
            type_text(bytes, n);
    }
}

/* -------------------------------------------------------------- mouse -- */

/* Scroll a scrollbar by a page, before or after its thumb. */
static void scroll_step(struct look_scrollbar *bar, enum look_scroll_part part)
{
    struct view *v = &app.view;
    int64_t page = bar->vertical ? (v->rows > 1 ? v->rows - 1 : 1) : v->text.w - 2 * fonts.cell;
    int64_t by = part == LOOK_SCROLL_PAGE_BACK ? -page
               : part == LOOK_SCROLL_PAGE_FORWARD ? page : 0;
    if (bar->vertical)
        view_scroll_rows(v, &app.doc, by);
    else
        view_scroll_to(v, &app.doc, (int64_t)v->top_line, v->scroll_x + by);
}

/* The selection a drag to `pos` makes, in characters, words or lines. */
static void drag_select(size_t pos)
{
    const struct text_buffer *tb = &app.doc.text;
    if (mouse.clicks == 1) {
        if (pos != app.doc.caret)
            move_to(pos, true, false);
        return;
    }
    size_t a, b;
    if (mouse.clicks == 2) {
        doc_word_at(&app.doc, pos, &a, &b);
    } else {
        size_t line = tb_line_of(tb, pos);
        a = tb_line_start(tb, line);
        b = line + 1 < tb_lines(tb) ? tb_line_start(tb, line + 1) : doc_length(&app.doc);
    }
    if (a < mouse.unit_from)
        select_range(mouse.unit_to, a);
    else
        select_range(mouse.unit_from, b > mouse.unit_to ? b : mouse.unit_to);
}

static void set_hot(struct look_scrollbar *bar, enum look_scroll_part part, bool pressed)
{
    if (bar->hot != part || bar->pressed != pressed) {
        bar->hot = part;
        bar->pressed = pressed;
        view_damage(&app.view, bar->rect);
    }
}

/* The pointer over the find bar; true if it was the bar's. */
static bool find_pointer(const struct input_event *e, bool pressed, bool released)
{
    struct find_bar *f = &app.find;
    if (!f->open)
        return false;
    int part = find_part_at(e->x, e->y);
    if (part != f->hover) {
        f->hover = part;
        view_damage(&app.view, app.view.find);
    }
    if (mouse.drag == DRAG_FIELD) {
        struct look_edit *field = f->focus == REPLACE_FIELD ? &f->with : &f->find;
        int which = f->focus == REPLACE_FIELD ? REPLACE_FIELD : FIND_FIELD;
        if (released)
            mouse.drag = DRAG_NONE;
        else if (e->buttons & BUTTON_LEFT)
            look_edit_click(field, find_part_rect(which), e->x, true);
        view_damage(&app.view, app.view.find);
        return true;
    }
    if (!gfx_rect_contains(app.view.find, e->x, e->y)) {
        if (released && f->pressed != FIND_NONE) {
            f->pressed = FIND_NONE;
            view_damage(&app.view, app.view.find);
        }
        return false;
    }
    if (pressed) {
        if (part == FIND_FIELD || part == REPLACE_FIELD) {
            f->focus = part;
            struct look_edit *field = part == REPLACE_FIELD ? &f->with : &f->find;
            look_edit_click(field, find_part_rect(part), e->x, (e->modifiers & MOD_SHIFT) != 0);
            mouse.drag = DRAG_FIELD;
        } else {
            f->pressed = part;
            if (f->focus == FIND_NONE)
                f->focus = FIND_FIELD;
        }
        view_damage(&app.view, app.view.find);
    } else if (released) {
        int was = f->pressed;
        f->pressed = FIND_NONE;
        view_damage(&app.view, app.view.find);
        if (was != FIND_NONE && was == part)
            find_press(part, (e->modifiers & MOD_SHIFT) != 0);
    }
    return true;
}

static void on_pointer(const struct input_event *e)
{
    struct view *v = &app.view;
    mouse.x = e->x;
    mouse.y = e->y;
    if (app.dialog.kind != DIALOG_NONE) {
        int button = dialog_pointer(e);
        if (button >= 0)
            dialog_answer(button);
        return;
    }
    bool consumed;
    enum command command = menu_pointer(e, &consumed);
    if (consumed) {
        execute(command);
        return;
    }

    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (mouse.drag == DRAG_NONE || mouse.drag == DRAG_FIELD)
        if (find_pointer(e, pressed, released))
            return;

    /* Hovering: menu titles, scrollbar parts. */
    int title = menu_title_at(e->x, e->y);
    if (title != app.menu_bar_hover) {
        app.menu_bar_hover = title;
        view_damage(v, v->menu_bar);
    }
    if (mouse.drag == DRAG_NONE) {
        set_hot(&v->vbar, look_scrollbar_hit(&v->vbar, e->x, e->y), false);
        set_hot(&v->hbar, look_scrollbar_hit(&v->hbar, e->x, e->y), false);
    }

    /* The wheel: scrolls; with Ctrl it zooms. */
    if (e->wheel != 0 || e->hwheel != 0) {
        if (e->modifiers & MOD_CTRL) {
            if (e->wheel != 0)
                zoom(e->wheel > 0 ? 1 : -1);
            return;
        }
        if ((e->modifiers & MOD_SHIFT) || e->hwheel != 0) {
            int64_t x = v->scroll_x;
            if (e->modifiers & MOD_SHIFT)
                x -= (int64_t)e->wheel * 6 * fonts.cell;
            x += (int64_t)e->hwheel * 6 * fonts.cell;
            view_scroll_to(v, &app.doc, (int64_t)v->top_line, x);
        } else {
            view_scroll_rows(v, &app.doc, -(int64_t)e->wheel * WHEEL_LINES);
        }
        if (mouse.drag == DRAG_TEXT)
            drag_select(view_pos_at(v, &app.doc, e->x, e->y));
    }

    if (pressed) {
        if (title >= 0) {
            menu_open(title, false);
            return;
        }
        struct look_scrollbar *bars[2] = { &v->vbar, &v->hbar };
        for (int i = 0; i < 2; i++) {
            enum look_scroll_part part = look_scrollbar_hit(bars[i], e->x, e->y);
            if (part == LOOK_SCROLL_NONE)
                continue;
            mouse.bar = bars[i];
            if (part == LOOK_SCROLL_THUMB) {
                struct gfx_rect thumb = look_scrollbar_thumb(bars[i]);
                mouse.drag = DRAG_THUMB;
                mouse.grab = bars[i]->vertical ? e->y - thumb.y : e->x - thumb.x;
            } else {
                mouse.drag = DRAG_REPEAT;
                mouse.part = part;
                mouse.next_repeat = uptime_ms() + REPEAT_DELAY_MS;
                scroll_step(bars[i], part);
            }
            set_hot(bars[i], part, true);
            return;
        }
        if (gfx_rect_contains(v->text, e->x, e->y)) {
            if (app.find.open && app.find.focus != FIND_NONE) {
                app.find.focus = FIND_NONE;     /* the keyboard back to the text */
                view_damage(v, v->find);
            }
            size_t pos = view_pos_at(v, &app.doc, e->x, e->y);
            int32_t dx = e->x - mouse.last_x, dy = e->y - mouse.last_y;
            if (e->time_ms - mouse.last_click < DOUBLE_CLICK_MS && dx * dx + dy * dy <= 16)
                mouse.clicks = mouse.clicks % 3 + 1;
            else
                mouse.clicks = 1;
            mouse.last_click = e->time_ms;
            mouse.last_x = e->x;
            mouse.last_y = e->y;
            mouse.drag = DRAG_TEXT;
            if (mouse.clicks == 1) {
                move_to(pos, (e->modifiers & MOD_SHIFT) != 0, false);
            } else {
                /* Remember the first word/line: dragging extends by
                 * whole words/lines, always keeping it selected. */
                const struct text_buffer *tb = &app.doc.text;
                if (mouse.clicks == 2) {
                    doc_word_at(&app.doc, pos, &mouse.unit_from, &mouse.unit_to);
                } else {
                    size_t line = tb_line_of(tb, pos);
                    mouse.unit_from = tb_line_start(tb, line);
                    mouse.unit_to = line + 1 < tb_lines(tb) ? tb_line_start(tb, line + 1)
                                                            : doc_length(&app.doc);
                }
                select_range(mouse.unit_from, mouse.unit_to);
            }
        }
        return;
    }

    if (released) {
        if (mouse.bar != NULL)
            set_hot(mouse.bar, look_scrollbar_hit(mouse.bar, e->x, e->y), false);
        mouse.drag = DRAG_NONE;
        mouse.bar = NULL;
        return;
    }

    /* Moving with the button held. */
    if (!(e->buttons & BUTTON_LEFT)) {
        mouse.drag = DRAG_NONE;             /* (a release we never saw) */
        return;
    }
    if (mouse.drag == DRAG_TEXT) {
        drag_select(view_pos_at(v, &app.doc, e->x, e->y));
    } else if (mouse.drag == DRAG_THUMB) {
        struct look_scrollbar *bar = mouse.bar;
        int64_t p = look_scrollbar_position_at(bar, (bar->vertical ? e->y : e->x) - mouse.grab);
        if (bar->vertical)
            view_scroll_to(v, &app.doc, p, v->scroll_x);
        else
            view_scroll_to(v, &app.doc, (int64_t)v->top_line, p);
    } else if (mouse.drag == DRAG_REPEAT) {
        /* Repeat only while the pointer stays on the part (Windows does
         * the same): show it un-pressed when it leaves. */
        enum look_scroll_part part = look_scrollbar_hit(mouse.bar, e->x, e->y);
        set_hot(mouse.bar, part == mouse.part ? part : LOOK_SCROLL_NONE, part == mouse.part);
    }
}

/* ---------------------------------------------------------- the clock -- */

/* How long to wait for the next event before tick() has work to do. */
static uint64_t next_timeout(void)
{
    struct view *v = &app.view;
    uint64_t now = uptime_ms();
    uint64_t wait = TIMEOUT_FOREVER;
#define SOONER(at) do { uint64_t at_ = (at); uint64_t w_ = at_ > now ? at_ - now : 0; \
                        if (w_ < wait) wait = w_; } while (0)
    if (mouse.drag == DRAG_TEXT &&
        (mouse.y < v->text.y || mouse.y >= v->text.y + v->text.h ||
         mouse.x < v->text.x || mouse.x >= v->text.x + v->text.w))
        SOONER(mouse.next_scroll);
    if (mouse.drag == DRAG_REPEAT)
        SOONER(mouse.next_repeat);
    if (app.doc.widest_stale)
        SOONER(last_input_ms + IDLE_MS);
    if (recovery_job.active)
        SOONER(now);
    else if (doc_modified(&app.doc) && !app.doc.read_only &&
             !(recovery_exists && recovery_generation == app.doc.generation))
        SOONER(recovery_last_ms == 0 ? last_input_ms + RECOVERY_IDLE_MS
               : (last_input_ms + RECOVERY_IDLE_MS > recovery_last_ms + RECOVERY_EVERY_MS
                      ? last_input_ms + RECOVERY_IDLE_MS
                      : recovery_last_ms + RECOVERY_EVERY_MS));
    else if (!doc_modified(&app.doc) && recovery_exists)
        SOONER(now);
    if (app.doc.disk.known && v->focused)
        SOONER(next_disk_check);
#undef SOONER
    return wait;
}

/* Timed work: auto-scrolling, repeating scrollbar buttons, and while the
 * user pauses: the widest-line count, the recovery file, the disk check. */
static void tick(void)
{
    struct view *v = &app.view;
    uint64_t now = uptime_ms();
    if (mouse.drag == DRAG_TEXT && now >= mouse.next_scroll &&
        (mouse.y < v->text.y || mouse.y >= v->text.y + v->text.h ||
         mouse.x < v->text.x || mouse.x >= v->text.x + v->text.w)) {
        /* Dragging past an edge scrolls, faster the farther away. */
        mouse.next_scroll = now + AUTOSCROLL_MS;
        int64_t rows = 0, x = v->scroll_x;
        int32_t lh = fonts.line;
        if (mouse.y < v->text.y)
            rows = -(1 + (v->text.y - mouse.y) / lh);
        else if (mouse.y >= v->text.y + v->text.h)
            rows = 1 + (mouse.y - v->text.y - v->text.h) / lh;
        if (mouse.x < v->text.x)
            x -= 2 * fonts.cell;
        else if (mouse.x >= v->text.x + v->text.w)
            x += 2 * fonts.cell;
        view_scroll_rows(v, &app.doc, rows);
        view_scroll_to(v, &app.doc, (int64_t)v->top_line, x);
        drag_select(view_pos_at(v, &app.doc, mouse.x, mouse.y));
    } else if (mouse.drag == DRAG_REPEAT && now >= mouse.next_repeat) {
        if (look_scrollbar_hit(mouse.bar, mouse.x, mouse.y) == mouse.part)
            scroll_step(mouse.bar, mouse.part);
        mouse.next_repeat = now + REPEAT_EVERY_MS;
    }
    if (app.doc.widest_stale && now >= last_input_ms + IDLE_MS)
        doc_recount_widest_step(&app.doc, WIDEST_SLICE);    /* refresh() fixes the bar */
    recovery_tick(now);
    if (app.doc.disk.known && v->focused && now >= next_disk_check) {
        next_disk_check = now + DISK_CHECK_MS;
        check_disk();
    }
}

/* ---------------------------------------------------------- the events -- */

static void on_event(const struct wm_event *e)
{
    struct view *v = &app.view;
    switch (e->type) {
    case WM_EVENT_KEY:
        last_input_ms = uptime_ms();
        on_key(&e->input);
        break;
    case WM_EVENT_POINTER:
        last_input_ms = uptime_ms();
        on_pointer(&e->input);
        break;
    case WM_EVENT_FOCUS:
        v->focused = e->on;
        if (!e->on) {
            menu_close();
            mouse.drag = DRAG_NONE;
        } else {
            next_disk_check = 0;            /* back from another program: look */
        }
        view_damage(v, v->text);            /* the caret and selection colour */
        break;
    case WM_EVENT_VISIBLE:
        v->visible = e->on;
        if (e->on)
            view_damage_all(v);
        break;
    case WM_EVENT_RESIZE:
        v->surface = wm_window_surface(window);
        v->width = v->surface->width;
        v->height = v->surface->height;
        update_layout();
        if (app.dialog.kind != DIALOG_NONE)
            dialog_layout();
        view_damage_all(v);
        break;
    case WM_EVENT_CLOSE:
        if (app.dialog.kind == DIALOG_NONE)
            request(ACTION_EXIT);
        break;
    case WM_EVENT_FRAME:        /* never asks for frames */
    case WM_EVENT_WINDOW_LIST:  /* nor watches the windows */
    case WM_EVENT_TRAY_MENU:     /* no tray menus */
    case WM_EVENT_SUMMON:        /* only Search is summoned */
    case WM_EVENT_DRAG_ENTER:    /* takes no drops: not answering */
    case WM_EVENT_DRAG_OVER:     /* refuses them (protocol.h)     */
    case WM_EVENT_DRAG_LEAVE:
    case WM_EVENT_DROP:
    case WM_EVENT_CHOSEN:
        chosen(&e->choose);
        break;
    case WM_EVENT_SAVED:
        saved(&e->choose);
        break;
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

/*
 * The desktop (or the screen) is gone and nothing can be asked any more.
 * Unsaved text is not thrown away: it goes into the recovery file - the
 * next Notepad offers it back - and the console, which is what the user
 * sees now, says so.
 */
static void rescue_unsaved(void)
{
    if (!doc_modified(&app.doc) || app.doc.read_only)
        return;
    if (recovery_job.active)
        recovery_job_cancel(&recovery_job);
    int err = recovery_write(&app.doc, recovery_file);
    if (err == 0) {
        printf("notepad: the window was closed from outside; your unsaved text was kept in "
               "%s and will be offered back the next time Notepad starts\n", recovery_file);
        return;
    }
    /* No room there: /tmp, as a plain file. */
    char path[FILE_PATH_MAX], detail[400];
    snprintf(path, sizeof path, "/tmp/notepad-recovered-%ld.txt", (long)getpid());
    if (doc_save(&app.doc, path, detail, sizeof detail) == 0)
        printf("notepad: the window was closed from outside; your unsaved text was saved "
               "to %s\n", path);
    else
        printf("notepad: the window was closed from outside and the unsaved text could not "
               "be saved: %s\n", detail);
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
            snprintf(text, sizeof text, "The file chooser failed: %s", np_error_text(c->status));
            notice(ICON_ERROR, what, text);
        }
        return;
    }
    char detail[400];
    if (choose_mode == WM_CHOOSE_OPEN) {
        choose_request = 0;
        int tab = (int)app.doc.tab_width;
        int err = doc_load_handle(&app.doc, c->handle, c->path, detail, sizeof detail);
        handle_close(c->handle);
        if (err < 0) {
            notice(ICON_ERROR, what, detail);
            return;
        }
        recovery_forget();
        doc_set_tab_width(&app.doc, (size_t)tab);
        reset_view();
        remember_file(app.doc.path);
        if (detail[0] != '\0')
            notice(app.doc.read_only ? ICON_WARNING : ICON_INFO, what, detail);
        return;
    }
    /* Save: the whole text into the file we were given, closed (it can't
     * be put in place while open), then "commit" - or "drop" if writing
     * failed, so the old file stays as it was. */
    strlcpy(saving_path, c->path, sizeof saving_path);
    saving_identity = doc_identity;
    saving_error = doc_write_contents(&app.doc, c->handle);
    handle_close(c->handle);
    if (saving_error == 0)
        doc_mark_written(&app.doc);
    int err = wm_save_finish(c->request, saving_error == 0);
    if (err < 0) {
        choose_request = 0;
        snprintf(detail, sizeof detail, "Notepad can't save %s. %s The file was not changed.",
                 path_base_name(saving_path), np_error_text(err));
        save_failed(err, detail);
        return;
    }
    set_status("Saving...", false);
}

/* The chosen file was put in place (or not). */
static void saved(const struct wm_choose_info *c)
{
    if (choose_request == 0 || c->request != choose_request)
        return;
    choose_request = 0;
    int err = saving_error < 0 ? saving_error : c->status;
    if (err < 0) {
        char detail[400];
        snprintf(detail, sizeof detail, "Notepad can't save %s. %s The file was not changed.",
                 path_base_name(saving_path), np_error_text(err));
        set_status("", false);
        save_failed(err, detail);
        return;
    }
    if (saving_identity != doc_identity) {
        /* Another document came meanwhile: the file is saved, but it is
         * not this one's, and what was waiting for it is stale. */
        char message[FILE_PATH_MAX + 16];
        snprintf(message, sizeof message, "Saved %s", saving_path);
        set_status(message, false);
        remember_file(saving_path);
        pending = ACTION_NONE;
        return;
    }
    strlcpy(app.doc.path, saving_path, sizeof app.doc.path);
    doc_mark_saved_written(&app.doc);
    app.doc.file_read_only = false;
    doc_disk_refresh(&app.doc);
    if (!doc_modified(&app.doc))
        recovery_forget();
    remember_file(app.doc.path);
    char message[FILE_PATH_MAX + 16];
    snprintf(message, sizeof message, "Saved %s", app.doc.path);
    set_status(message, false);
    view_damage_all(&app.view);
    enum action next = pending;
    pending = ACTION_NONE;
    perform(next);
}

/* -------------------------------------------------------------- start -- */


/* ---------------------------------------------------- the golden pictures -- */

/*
 * notepad_scene: the window as it looks, drawn into a surface of its own
 * size with a made-up document, so selftest.c can hash it (golden.h) and
 * `--golden-out` can save it. Nothing comes from the machine: no
 * settings, no clipboard (Paste is shown enabled), no full-screen title,
 * no window. Each scene starts from nothing and leaves nothing behind.
 */
static const char scene_text[] =
    "Shopping list\n"
    "\tbread, butter and two kinds of cheese\n"
    "\tcoffee (the dark roast), tea\n"
    "\n"
    "Notes from the meeting:\n"
    "- the release moves to Friday; the café booking stays\n"
    "- ask about the new printer on the third floor\n"
    "- the design review is after lunch\n"
    "\n"
    "Ideas: 1. a garden by the window  2. the old bike repaired\n";

static const char scene_wrap_text[] =
    "Word wrap breaks a long line at the window's edge, between words where it can, "
    "so a paragraph written as one line reads like a page. The caret moves through the "
    "rows the way the eye does, and Home and End go to the row's start and end.\n"
    "\n"
    "A second paragraph, shorter, to show the gap between them.\n"
    "\n"
    "averyveryverylongwordwithoutanyspacesatallthatcannotbebrokenbetweenwordssoitisbroken"
    "wherever_the_row_is_full_and_goes_on_to_the_next_row\n";

static void scene_reset(void)
{
    doc_free(&app.doc);
    memset(&app, 0, sizeof app);
    memset(&mouse, 0, sizeof mouse);
    pending = ACTION_NONE;
    title_shown[0] = '\0';
    menu_set_recent(NULL, 0);
}

int notepad_scene(int which, struct gfx_surface *out)
{
    if (which < 0 || which >= NOTEPAD_SCENE_COUNT)
        return -EINVAL;
    enum { W = WINDOW_W_DEFAULT, H = WINDOW_H_DEFAULT };
    int alloc = gfx_surface_alloc(out, W, H);
    if (alloc < 0)
        return alloc;
    scene_reset();
    app.scene = true;
    fonts.ui = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.ui_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    app.text_size = fonts_set_text_size(ZOOM_DEFAULT_SIZE);
    app.auto_indent = true;
    app.find.wrap = true;
    app.find.focus = FIND_NONE;
    app.find.hover = app.find.pressed = FIND_NONE;
    look_edit_init(&app.find.find, app.find.find_text, sizeof app.find.find_text, FIND_MAX, "");
    look_edit_init(&app.find.with, app.find.with_text, sizeof app.find.with_text, FIND_MAX, "");
    doc_init(&app.doc);
    app.menu_open = app.menu_hover = app.menu_bar_hover = -1;
    struct view *v = &app.view;
    v->doc = &app.doc;
    v->surface = out;
    v->width = W;
    v->height = H;
    v->focused = v->visible = true;

    const char *text = which == NOTEPAD_SCENE_WRAP ? scene_wrap_text : scene_text;
    size_t length = which == NOTEPAD_SCENE_WRAP ? sizeof scene_wrap_text - 1
                                                : sizeof scene_text - 1;
    int err = doc_type(&app.doc, text, length);
    if (err < 0) {
        scene_reset();
        gfx_surface_free(out);
        return err;
    }
    strlcpy(app.doc.path, which == NOTEPAD_SCENE_WRAP ? "/home/kovi/wrap.txt"
                                                      : "/home/kovi/notes.txt",
            sizeof app.doc.path);
    if (which != NOTEPAD_SCENE_SAVE)
        doc_mark_saved(&app.doc);
    if (which == NOTEPAD_SCENE_WRAP)
        view_set_wrap(v, &app.doc, true);
    update_layout();

    switch (which) {
    case NOTEPAD_SCENE_TEXT: {
        /* "coffee ... tea" and the start of the next lines selected */
        size_t a = tb_line_start(&app.doc.text, 2) + 1;
        size_t b = tb_line_start(&app.doc.text, 5) + 6;
        doc_select(&app.doc, a, b);
        break;
    }
    case NOTEPAD_SCENE_MENU: {
        static const char *const files[] = { "/home/kovi/notes.txt", "/home/kovi/todo.txt" };
        menu_set_recent(files, 2);
        doc_move(&app.doc, tb_line_start(&app.doc.text, 1) + 1, false, false);
        menu_open(0, true);
        break;
    }
    case NOTEPAD_SCENE_FIND:
        doc_move(&app.doc, 0, false, false);
        find_open(true);
        look_edit_set(&app.find.find, "the");
        look_edit_set(&app.find.with, "a");
        app.find.find.anchor = app.find.find.cursor = app.find.find.length;
        (void)find_from(0, false, true);
        break;
    case NOTEPAD_SCENE_SAVE:
        doc_move(&app.doc, length, false, false);
        request(ACTION_EXIT);
        break;
    case NOTEPAD_SCENE_WRAP:
        doc_move(&app.doc, 120, false, false);
        break;
    default:
        break;
    }
    update_layout();
    update_title();
    update_highlight();
    view_reveal_caret(v, &app.doc);
    update_layout();
    if (app.dialog.kind != DIALOG_NONE)
        dialog_layout();
    paint(gfx_rect_make(0, 0, W, H));
    scene_reset();
    return 0;
}

static int usage(void)
{
    printf("usage: notepad [FILE[:LINE]]   edit a text file (a new one if FILE doesn't exist)\n"
           "       notepad --selftest [--golden-out DIR]\n"
           "                               test the editor and exit (0 = passed); with\n"
           "                               --golden-out, save its pictures in DIR\n");
    return 2;
}

/* Open the file named on the command line, before the window exists:
 * any problem is shown once it does. "FILE:LINE" puts the caret there. */
static void open_argument(const char *argument, char *message, size_t size,
                          enum dialog_icon *icon, size_t *line)
{
    message[0] = '\0';
    *line = 0;
    char path[FILE_PATH_MAX];
    strlcpy(path, argument, sizeof path);
    struct file_info info;
    int err = file_stat(path, &info);
    const char *colon = strrchr(path, ':');
    if (err == -ENOENT && colon != NULL && colon[1] != '\0') {
        size_t l, c;
        char number[32];
        strlcpy(number, colon + 1, sizeof number);
        if (parse_line(number, &l, &c)) {
            path[colon - path] = '\0';
            *line = l;
            err = file_stat(path, &info);
        }
    }
    if (err == -ENOENT) {
        /* A new file: start empty, save under that name. */
        strlcpy(app.doc.path, path, sizeof app.doc.path);
        snprintf(app.status, sizeof app.status, "New file: %s is created when you save.",
                 path_base_name(path));
        return;
    }
    if (open_file(path, message, size)) {
        *icon = app.doc.read_only ? ICON_WARNING : ICON_INFO;
        return;
    }
    /* It exists but can't be opened (too big, a folder...): an empty
     * Untitled document, so a save can't overwrite what wasn't loaded. */
    *icon = ICON_ERROR;
}

int main(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "save") == 0)
        return notepad_save_only(argv[3], argv[4]);
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        /* --selftest [--golden-out DIR] */
        int i = 2;
        if (i < argc && golden_option(argc, argv, &i))
            i++;
        if (i != argc)
            return usage();
        return notepad_selftest();
    }
    if (argc > 2 || (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)))
        return usage();

    fonts.ui = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.ui_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    prefs = settings_open("notepad");   /* NULL: the defaults below */
    load_recent();
    app.text_size = fonts_set_text_size(
        (int32_t)settings_get_int_in(prefs, "view", "font_size", ZOOM_DEFAULT_SIZE, 8, 72));
    app.auto_indent = settings_get_bool(prefs, "edit", "auto_indent", true);
    app.insert_spaces = settings_get_bool(prefs, "edit", "insert_spaces", false);
    app.find.match_case = settings_get_bool(prefs, "find", "match_case", false);
    app.find.whole_word = settings_get_bool(prefs, "find", "whole_word", false);
    app.find.wrap = settings_get_bool(prefs, "find", "wrap", true);
    app.find.focus = FIND_NONE;
    app.find.hover = app.find.pressed = FIND_NONE;
    look_edit_init(&app.find.find, app.find.find_text, sizeof app.find.find_text, FIND_MAX, "");
    look_edit_init(&app.find.with, app.find.with_text, sizeof app.find.with_text, FIND_MAX, "");
    recovery_own_path(recovery_file, sizeof recovery_file);

    doc_init(&app.doc);
    doc_set_tab_width(&app.doc, (size_t)settings_get_int_in(prefs, "edit", "tab_width",
                                                            TAB_WIDTH_DEFAULT, 1, TAB_WIDTH_MAX));
    app.menu_open = -1;
    app.menu_hover = -1;
    app.menu_bar_hover = -1;
    struct view *v = &app.view;
    v->doc = &app.doc;
    v->wrap = settings_get_bool(prefs, "view", "word_wrap", false);
    char message[400] = "";
    enum dialog_icon icon = ICON_INFO;
    size_t start_line = 0;
    if (argc == 2)
        open_argument(argv[1], message, sizeof message, &icon, &start_line);

    int err = 0;
    int32_t width = (int32_t)settings_get_int_in(prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 320, 4096);
    int32_t height = (int32_t)settings_get_int_in(prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  200, 4096);
    window = wm_window_open("Notepad", width, height, WM_FLAG_RESIZABLE, "notepad", &err);
    if (window == NULL && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT))
        window = wm_window_open("Notepad", WINDOW_W_DEFAULT, WINDOW_H_DEFAULT,
                                WM_FLAG_RESIZABLE, "notepad", &err);   /* too big here */
    if (window == NULL) {
        printf("notepad: can't open a window: %s\n", error_name(err));
        settings_close(prefs);
        doc_free(&app.doc);
        return 1;
    }
    v->window = window;
    v->surface = wm_window_surface(window);
    v->width = v->surface->width;
    v->height = v->surface->height;
    v->focused = true;
    v->visible = true;
    update_layout();
    view_damage_all(v);
    if (start_line > 0)
        go_to(start_line, 1);
    if (message[0] != '\0')
        notice(icon, "Notepad", message);
    else
        offer_recovery();                   /* text a crashed Notepad left */

    bool gone = false;
    last_input_ms = uptime_ms();
    next_disk_check = last_input_ms + DISK_CHECK_MS;
    while (!quit && !gone) {
        if (refresh() < 0) {
            gone = true;
            break;
        }
        struct wm_event e;
        int r = wm_wait_event(&e, next_timeout());
        if (r < 0) {
            gone = true;
            break;
        }
        if (r == 0) {
            tick();
            continue;
        }
        /* Handle everything that is already waiting before drawing: a
         * fast typist or a key repeat costs one frame per batch. */
        for (int batch = 0; r > 0 && batch < 64; batch++) {
            if (e.type == WM_EVENT_GONE) {
                gone = true;
                break;
            }
            on_event(&e);
            if (quit)
                break;
            r = wm_wait_event(&e, 0);
        }
        if (r < 0)
            gone = true;
        else if (r > 0 && !gone && !quit) {
            /* The batch limit was hit with one event in hand: keep it. */
            if (e.type == WM_EVENT_GONE)
                gone = true;
            else
                on_event(&e);
        }
        tick();
    }

    if (gone) {
        rescue_unsaved();
    } else {
        recovery_forget();                  /* closed on purpose */
        remember_window(app.view.width, app.view.height);
    }
    settings_close(prefs);
    wm_window_close(window);
    doc_free(&app.doc);
    return 0;
}
