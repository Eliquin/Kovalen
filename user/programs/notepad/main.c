/*
 * notepad - the Kovalen plain-text editor.
 *
 *   notepad                 a new, empty document ("Untitled")
 *   notepad FILE            edit FILE (created when saved if it doesn't exist)
 *   notepad --selftest      test the editing core and exit (0 = all passed)
 *
 * On the desktop it is a normal resizable window; from the console (no
 * desktop running) it takes the whole screen. Keys, Windows style:
 *
 *   arrows, Home/End, PgUp/PgDn     move (with Shift: select)
 *   Ctrl+Left/Right, Ctrl+Home/End  by word / to the start or end
 *   Ctrl+Up/Down                    scroll without moving the caret
 *   Ctrl+A / X / C / V              select all / cut / copy / paste
 *   Ctrl+Z / Ctrl+Y                 undo / redo (also Ctrl+Shift+Z)
 *   Ctrl+Backspace / Ctrl+Delete    delete a word
 *   Ctrl+N / O / S, Ctrl+Shift+S    new / open / save / save as
 *   Ctrl+Q                          quit (asks about unsaved changes)
 *   Alt+F, Alt+E, F10               the menus
 *
 * The mouse places the caret, drags a selection (the view scrolls when
 * dragging past an edge), double-click selects a word and triple-click a
 * line; the wheel scrolls (with Shift: sideways); the slim scrollbars'
 * thumbs drag, and a click on the track pages (repeating while held).
 *
 * THIS FILE is the program around the editing core: it turns input into
 * document commands, runs the File actions and the dialogs they need,
 * and drives painting (see "the frame" below). The core is in
 * buffer.c / document.c / fileio.c, the drawing in view.c / chrome.c.
 */
#include "notepad.h"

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
};

/*
 * What to do once unsaved changes are dealt with. "New", "Open" and
 * "Exit" all first ask about unsaved changes; if the user says "Save" and
 * the document has no name yet, that needs the Save as dialog first - so
 * the action waits here and runs when the save succeeded.
 */
enum action { ACTION_NONE, ACTION_NEW, ACTION_OPEN, ACTION_OPEN_RECENT, ACTION_EXIT };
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

/* ----------------------------------------------------------- settings -- */

/*
 * Notepad's settings (settings.h; the defaults with their explanations are
 * in res/defaults/notepad.conf):
 *   view.font_size      the text's size in pixels
 *   window.width/height the window's size, remembered when Notepad closes
 *   recent.files        the files opened or saved lately, newest first:
 *                       the File menu lists them, and Open / Save as start
 *                       in the folder of the newest
 * Settings are a convenience: if they can't be read or saved, Notepad
 * works the same, with the defaults.
 */
static struct settings *prefs;
static char recent[RECENT_MAX][FILE_PATH_MAX];
static size_t recent_count;

#define WINDOW_W_DEFAULT 760
#define WINDOW_H_DEFAULT 540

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
        settings_save(prefs);           /* a failure only loses the list */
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
    view_layout(v, &app.doc);
    if (memcmp(&text, &v->text, sizeof text) != 0 || memcmp(&vbar, &v->vbar.rect, sizeof vbar) != 0 ||
        memcmp(&hbar, &v->hbar.rect, sizeof hbar) != 0) {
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
    wm_window_set_title(window, title);
    view_damage(&app.view, app.view.menu_bar);  /* full screen, the title is there */
}

/* Paint one damaged rectangle: every layer, bottom to top, clipped to it. */
static void paint(struct gfx_rect r)
{
    struct gfx_surface *s = app.view.surface;
    gfx_set_clip(s, r);
    menu_bar_paint(s);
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
        notice(ICON_WARNING, "Notepad", "The document can't grow beyond 4 MB, so this "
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
                          app.doc.change_multiline ? SIZE_MAX / 2 : app.doc.change_line);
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
static void reset_view(void)
{
    app.view.top_line = 0;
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

/* --------------------------------------------------------------- files -- */

/* Save to `path`; on failure *detail says why. */
static bool save_to(const char *path, char *detail, size_t size)
{
    int err = doc_save(&app.doc, path, detail, size);
    if (err < 0)
        return false;
    remember_file(app.doc.path);
    char message[FILE_PATH_MAX + 16];
    snprintf(message, sizeof message, "Saved %s", app.doc.path);
    set_status(message, false);
    view_damage(&app.view, app.view.menu_bar);
    return true;
}

static void perform(enum action action);
static bool open_file(const char *path, char *detail, size_t size);

static void open_save_as(const char *value)
{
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

/* Ctrl+S: save under the current name, or ask for one. True if saved. */
static bool save_command(void)
{
    if (app.doc.path[0] == '\0') {
        open_save_as(NULL);
        return false;                       /* continues in the dialog */
    }
    char detail[400];
    if (save_to(app.doc.path, detail, sizeof detail))
        return true;
    pending = ACTION_NONE;
    notice(ICON_ERROR, "Save", detail);
    return false;
}

/* Save as `path` from the dialog; keep the dialog open with the error if
 * it fails, so the user can fix the path. */
static void save_as(const char *path)
{
    char detail[400];
    if (!save_to(path, detail, sizeof detail)) {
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

/* "New", "Open", "Exit": first deal with unsaved changes. */
static void request(enum action action)
{
    if (!doc_modified(&app.doc)) {
        perform(action);
        return;
    }
    pending = action;
    char text[300];
    snprintf(text, sizeof text, "Do you want to save the changes to %s?", doc_name(&app.doc));
    static const char *const buttons[] = { "Save", "Don't save", "Cancel" };
    dialog_message(PURPOSE_ASK_SAVE, ICON_QUESTION, "Notepad", text, buttons, 3, 0, 2);
}

static void perform(enum action action)
{
    switch (action) {
    case ACTION_NEW:
        doc_free(&app.doc);
        doc_init(&app.doc);
        reset_view();
        break;
    case ACTION_OPEN: {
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
    int err = doc_load(&app.doc, path, detail, size);
    if (err < 0)
        return false;
    reset_view();
    remember_file(app.doc.path);
    return true;
}

/* Copy a dialog field's text without spaces around it. */
static void field_text(char *out, size_t size)
{
    const char *t = app.dialog.field.text;
    while (*t == ' ')
        t++;
    strlcpy(out, t, size);
    size_t n = strlen(out);
    while (n > 0 && out[n - 1] == ' ')
        out[--n] = '\0';
}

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
        field_text(path, sizeof path);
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
        if (button == 0) {
            save_as(replace_path);
        } else {
            open_save_as(replace_path);     /* back to choosing a name */
        }
        break;
    case PURPOSE_OPEN:
        if (button != 0) {
            dialog_close();
            break;
        }
        field_text(path, sizeof path);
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
    default:
        dialog_close();
        break;
    }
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
    case CMD_EXIT:       request(ACTION_EXIT); break;
    case CMD_UNDO:
    case CMD_REDO: {
        selection_lines(&first, &last);
        int r = command == CMD_UNDO ? doc_undo(&app.doc) : doc_redo(&app.doc);
        if (r == 1)
            set_status(command == CMD_UNDO ? "Nothing to undo." : "Nothing to redo.", false);
        else
            changed(first, last, r, true);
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

/* Home: to the first non-blank character of the line; again: column 0. */
static size_t smart_home(void)
{
    const struct text_buffer *tb = &app.doc.text;
    size_t line = tb_line_of(tb, app.doc.caret);
    size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line), p = start;
    while (p < end && (tb_byte(tb, p) == ' ' || tb_byte(tb, p) == '\t'))
        p++;
    return app.doc.caret == p ? start : p;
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

    struct document *doc = &app.doc;
    bool shift = e->modifiers & MOD_SHIFT;
    bool ctrl = e->modifiers & MOD_CTRL;
    bool alt = e->modifiers & MOD_LEFT_ALT;     /* (right Alt is AltGr: typing) */
    char letter = shortcut_letter(e);

    if (alt && !ctrl && (letter == 'f' || letter == 'e')) {
        menu_open(letter == 'f' ? 0 : 1, true);
        return;
    }
    if (ctrl && !alt && letter != 0) {
        switch (letter) {
        case 'a': execute(CMD_SELECT_ALL); return;
        case 'c': execute(CMD_COPY); return;
        case 'x': execute(CMD_CUT); return;
        case 'v': execute(CMD_PASTE); return;
        case 'z': execute(shift ? CMD_REDO : CMD_UNDO); return;
        case 'y': execute(CMD_REDO); return;
        case 's': execute(shift ? CMD_SAVE_AS : CMD_SAVE); return;
        case 'o': execute(CMD_OPEN); return;
        case 'n': execute(CMD_NEW); return;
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
            view_scroll_to(&app.view, doc, (int64_t)app.view.top_line + step, app.view.scroll_x);
            return;
        }
        move_to(doc_vertical(doc, step), shift, true);
        return;
    }
    case KEY_PAGE_UP:
    case KEY_PAGE_DOWN: {
        int64_t page = app.view.rows > 1 ? app.view.rows - 1 : 1;
        if (e->key == KEY_PAGE_UP)
            page = -page;
        /* The view moves by a page and the caret with it, staying on the
         * same row of the screen - as in every editor. */
        view_scroll_to(&app.view, doc, (int64_t)app.view.top_line + page, app.view.scroll_x);
        move_to(doc_vertical(doc, page), shift, true);
        return;
    }
    case KEY_HOME:
        move_to(ctrl ? 0 : smart_home(), shift, false);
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
        type_text("\n", 1);
        return;
    case KEY_TAB:
        if (!ctrl && !alt)
            type_text("\t", 1);
        return;
    case KEY_F10:
        menu_open(0, true);
        return;
    case KEY_ESCAPE:
        if (doc_has_selection(doc))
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
    int64_t top = (int64_t)v->top_line, x = v->scroll_x;
    int64_t page = bar->vertical ? (v->rows > 1 ? v->rows - 1 : 1) : v->text.w - 2 * fonts.cell;
    int64_t by = part == LOOK_SCROLL_PAGE_BACK ? -page
               : part == LOOK_SCROLL_PAGE_FORWARD ? page : 0;
    if (bar->vertical)
        top += by;
    else
        x += by;
    view_scroll_to(v, &app.doc, top, x);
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

    /* The wheel. */
    if (e->wheel != 0 || e->hwheel != 0) {
        int64_t top = (int64_t)v->top_line, x = v->scroll_x;
        if (e->modifiers & MOD_SHIFT)
            x -= (int64_t)e->wheel * 6 * fonts.cell;
        else
            top -= (int64_t)e->wheel * WHEEL_LINES;
        x += (int64_t)e->hwheel * 6 * fonts.cell;
        view_scroll_to(v, &app.doc, top, x);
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
    if (mouse.drag == DRAG_TEXT &&
        (mouse.y < v->text.y || mouse.y >= v->text.y + v->text.h ||
         mouse.x < v->text.x || mouse.x >= v->text.x + v->text.w))
        return mouse.next_scroll > now ? mouse.next_scroll - now : 0;
    if (mouse.drag == DRAG_REPEAT)
        return mouse.next_repeat > now ? mouse.next_repeat - now : 0;
    if (app.doc.widest_stale) {
        uint64_t idle_at = last_input_ms + IDLE_MS;
        return idle_at > now ? idle_at - now : 0;
    }
    return TIMEOUT_FOREVER;
}

/* Timed work: auto-scrolling, repeating scrollbar buttons, and the
 * full widest-line recount once the user pauses. */
static void tick(void)
{
    struct view *v = &app.view;
    uint64_t now = uptime_ms();
    if (mouse.drag == DRAG_TEXT && now >= mouse.next_scroll) {
        /* Dragging past an edge scrolls, faster the farther away. */
        mouse.next_scroll = now + AUTOSCROLL_MS;
        int64_t top = (int64_t)v->top_line, x = v->scroll_x;
        int32_t lh = fonts.line;
        if (mouse.y < v->text.y)
            top -= 1 + (v->text.y - mouse.y) / lh;
        else if (mouse.y >= v->text.y + v->text.h)
            top += 1 + (mouse.y - v->text.y - v->text.h) / lh;
        if (mouse.x < v->text.x)
            x -= 2 * fonts.cell;
        else if (mouse.x >= v->text.x + v->text.w)
            x += 2 * fonts.cell;
        view_scroll_to(v, &app.doc, top, x);
        drag_select(view_pos_at(v, &app.doc, mouse.x, mouse.y));
    } else if (mouse.drag == DRAG_REPEAT && now >= mouse.next_repeat) {
        if (look_scrollbar_hit(mouse.bar, mouse.x, mouse.y) == mouse.part)
            scroll_step(mouse.bar, mouse.part);
        mouse.next_repeat = now + REPEAT_EVERY_MS;
    }
    if (app.doc.widest_stale && now >= last_input_ms + IDLE_MS)
        doc_recount_widest(&app.doc);       /* refresh() fixes the scrollbar */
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
 * Unsaved text is not thrown away: it goes into a file in /tmp, and the
 * console - which is what the user sees now - says where.
 */
static void rescue_unsaved(void)
{
    if (!doc_modified(&app.doc) || doc_length(&app.doc) == 0)
        return;
    char path[FILE_PATH_MAX], detail[400];
    snprintf(path, sizeof path, "/tmp/notepad-recovered-%ld.txt", (long)getpid());
    if (doc_save(&app.doc, path, detail, sizeof detail) == 0)
        printf("notepad: the window was closed from outside; your unsaved text was saved "
               "to %s\n", path);
    else
        printf("notepad: the window was closed from outside and the unsaved text could not "
               "be saved: %s\n", detail);
}

/* -------------------------------------------------------------- start -- */

static int usage(void)
{
    printf("usage: notepad [FILE]      edit a text file (a new one if FILE doesn't exist)\n"
           "       notepad --selftest  test the editor and exit (0 = passed)\n");
    return 2;
}

/* Open the file named on the command line, before the window exists:
 * any problem is shown once it does. */
static void open_argument(const char *path, char *message, size_t size, enum dialog_icon *icon)
{
    message[0] = '\0';
    struct file_info info;
    int err = file_stat(path, &info);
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
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
        return notepad_selftest();
    if (argc > 2 || (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)))
        return usage();

    fonts.ui = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.ui_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    prefs = settings_open("notepad");   /* NULL: the defaults below */
    load_recent();
    fonts.text = gfx_font_get(GFX_FONT_MONO,
                              (int32_t)settings_get_int_in(prefs, "view", "font_size", 14, 8, 72));
    /* One cell = the advance of a space (fonts measure in 1/16 pixels),
     * rounded up so neighbouring letters never touch. */
    fonts.cell = (gfx_font_glyph(fonts.text, ' ')->advance + 15) / 16;
    if (fonts.cell < 1)
        fonts.cell = 1;
    fonts.line = fonts.text->line_height + LINE_GAP;

    doc_init(&app.doc);
    app.menu_open = -1;
    app.menu_hover = -1;
    app.menu_bar_hover = -1;
    char message[400] = "";
    enum dialog_icon icon = ICON_INFO;
    if (argc == 2)
        open_argument(argv[1], message, sizeof message, &icon);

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
    struct view *v = &app.view;
    v->window = window;
    v->surface = wm_window_surface(window);
    v->width = v->surface->width;
    v->height = v->surface->height;
    v->focused = true;
    v->visible = true;
    update_layout();
    view_damage_all(v);
    if (message[0] != '\0')
        notice(icon, "Notepad", message);

    bool gone = false;
    last_input_ms = uptime_ms();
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

    if (gone)
        rescue_unsaved();
    else
        remember_window(app.view.width, app.view.height);
    settings_close(prefs);
    wm_window_close(window);
    doc_free(&app.doc);
    return 0;
}
