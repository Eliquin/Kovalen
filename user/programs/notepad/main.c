/*
 * notepad - the Kovalen plain-text editor.
 *
 *   notepad                 a new, empty document ("Untitled")
 *   notepad FILE            edit FILE (created when saved if it doesn't exist)
 *   notepad FILE:LINE       ...with the caret on that line
 *   notepad --json          the settings, the recent files and the unsaved
 *                           texts left behind, as JSON (kovalen.notepad/1)
 *   notepad --selftest      test the editing core and the window, and exit
 *                           (0 = all passed)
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
 *   F5                              the time and date
 *   Ctrl+N / O / S, Ctrl+Shift+S    new / open / save / save as
 *   Ctrl+Plus / Minus / 0           zoom in / out / back to 100 %
 *   Alt+Z                           word wrap on / off
 *   Ctrl+Q, Ctrl+W                  quit (asks about unsaved changes)
 *   Alt+F/E/S/O/V, F10              the menus; the Menu key or a right-
 *                                   click: the edit menu at the caret
 *
 * The mouse places the caret, drags a selection (the view scrolls when
 * dragging past an edge), double-click selects a word and triple-click a
 * line; the wheel scrolls (with Shift: sideways, with Ctrl: zooms); the
 * thin scroll bars' thumbs drag, and a click on the track pages.
 *
 * THIS FILE is the program around the editing core, on Kovalen UI (kui;
 * TK7): kui's messages come to notepad_update - the editor's raw keys
 * and pointer, the menus, the find bar, the dialogs' answers, the file
 * chooser's, the timers - and turn into document commands and File
 * actions; ui.c describes the window from the state they leave. Work
 * done while the person pauses (see "the clock": counting the widest
 * line, writing the recovery file, noticing the file changed on the
 * disk) runs from one kui timer, armed for the next thing due.
 */
#include "notepad.h"
#include "golden.h"
#include "gfx/system.h"

struct app app;
static bool quitting;                   /* Exit was chosen (not the desktop gone) */
/* `notepad --selftest terminate DIR` (src/proc/notepad_test.c): its folder. */
static char terminate_test_dir[FILE_PATH_MAX];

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
    PURPOSE_OVERWRITE,      /* Save, but another program changed the file:
                               Replace / Reload / Cancel (audit 18 M1)        */
};

/*
 * What to do once unsaved changes are dealt with. "New", "Open", "Exit"
 * and "Reload" all first ask about unsaved changes; if the person says
 * "Save" and the document has no name yet, that needs the Save as dialog
 * first - so the action waits here and runs when the save succeeded.
 */
enum action {
    ACTION_NONE, ACTION_NEW, ACTION_OPEN, ACTION_OPEN_RECENT, ACTION_RELOAD, ACTION_EXIT,
    ACTION_OPEN_CHOSEN,     /* the file the chooser handed over (chosen_handle) */
};
static enum action pending;
/* ACTION_OPEN_RECENT: which file. */
static char recent_pending[FILE_PATH_MAX];

/* The path waiting for "replace it?" (PURPOSE_REPLACE). */
static char replace_path[FILE_PATH_MAX];

/* The mouse in the editor (kui's KUI_TRACK messages, in its pixels). */
enum drag {
    DRAG_NONE,
    DRAG_TEXT,              /* selecting text                                 */
    DRAG_THUMB,             /* moving a scroll bar's thumb                    */
    DRAG_REPEAT,            /* holding a scroll bar's track                   */
};
static struct {
    enum drag          drag;
    struct scrollbar  *bar;         /* DRAG_THUMB / DRAG_REPEAT              */
    enum scroll_part   part;        /* DRAG_REPEAT: what repeats             */
    int32_t            grab;        /* DRAG_THUMB: pointer - thumb start     */
    uint64_t           next_repeat; /* DRAG_REPEAT: when, in ms              */
    uint64_t           next_scroll; /* DRAG_TEXT past an edge: when to scroll */
    int                clicks;      /* 1, 2 (word) or 3 (line)               */
    uint64_t           last_click;
    int32_t            last_x, last_y;
    size_t             unit_from, unit_to;  /* the first word/line selected  */
    int32_t            x, y;        /* where the pointer is now              */
} mouse;

static uint64_t last_input_ms;      /* for the idle-time work                */
static uint64_t next_disk_check;    /* when the file on the disk is looked at */
static char title_shown[KUI_TITLE_MAX];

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
/* Failed recovery writes in a row before the status bar says so (L5):
 * one can be a passing thing (a busy disk), three at least 30 s apart
 * are not. */
#define RECOVERY_FAILS_SAY 3
/* How often the file on the disk is checked for changes by others. */
#define DISK_CHECK_MS     2000
/* A field that appears with a dialog or the find bar is laid out a frame
 * later: the keys go there after this (tries, a millisecond apart). */
#define FOCUS_TRIES       8

uint64_t app_now(void)
{
    return app.scene ? app.scene_now : uptime_ms();
}

/* ----------------------------------------------------------- settings -- */

/*
 * Notepad's settings (settings.h; the defaults with their explanations are
 * in res/defaults/notepad.conf):
 *   view.font_size       the text's zoom step in points
 *   view.word_wrap       wrap long lines at the window's edge
 *   view.status_bar      show the status bar
 *   edit.tab_width       columns per tab stop
 *   edit.auto_indent     Enter keeps the line's indentation
 *   edit.insert_spaces   the Tab key types spaces
 *   find.match_case, find.whole_word, find.wrap   the find bar's toggles
 *   window.width/height  the window's size in points, remembered when
 *                        Notepad closes
 *   recent.files         the files opened or saved lately, newest first:
 *                        the File menu lists them, and Open / Save as start
 *                        in the folder of the newest
 * Settings are a convenience: if they can't be read or saved, Notepad
 * works the same, with the defaults. A scene has none (prefs NULL).
 */
static struct settings *prefs;
static char recent[RECENT_MAX][FILE_PATH_MAX];
static size_t recent_count;

#define WINDOW_W_DEFAULT 760
#define WINDOW_H_DEFAULT 540

/* Write a changed setting at once (a failure only loses the setting). */
static void save_bool(const char *section, const char *key, bool value)
{
    if (prefs != NULL && settings_set_bool(prefs, section, key, value) == 0)
        settings_save(prefs);
}

static void save_int(const char *section, const char *key, int64_t value)
{
    if (prefs != NULL && settings_set_int(prefs, section, key, value) == 0)
        settings_save(prefs);
}

/* recent[] from the settings (the File menu lists them: app_recent). */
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
}

size_t app_recent(const char *const **paths)
{
    static const char *list[RECENT_MAX];
    for (size_t i = 0; i < recent_count; i++)
        list[i] = recent[i];
    *paths = list;
    return recent_count;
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
 * may have added files meanwhile: the list is read again first. (A scene
 * keeps its list in memory: nothing is written.) */
static void remember_file(const char *path)
{
    char full[FILE_PATH_MAX];
    absolute_path(path, full, sizeof full);
    if (prefs != NULL) {
        settings_refresh(prefs);
        load_recent();
    }
    static char list_text[RECENT_MAX][FILE_PATH_MAX];
    const char *list[RECENT_MAX];
    size_t n = 0;
    strlcpy(list_text[n], full, FILE_PATH_MAX);
    list[n] = list_text[n];
    n++;
    for (size_t i = 0; i < recent_count && n < RECENT_MAX; i++)
        if (strcmp(recent[i], full) != 0) {
            strlcpy(list_text[n], recent[i], FILE_PATH_MAX);
            list[n] = list_text[n];
            n++;
        }
    if (prefs != NULL && settings_set_list(prefs, "recent", "files", list, n) == 0)
        settings_save(prefs);
    for (size_t i = 0; i < n; i++)
        strlcpy(recent[i], list[i], FILE_PATH_MAX);
    recent_count = n;
}

void app_remember_file(const char *path)
{
    remember_file(path);
}

/* Remember the window's size (points) if it changed. */
static void remember_window(int32_t width, int32_t height)
{
    if (prefs == NULL || width <= 0 || height <= 0)
        return;
    if (width == settings_get_int(prefs, "window", "width", WINDOW_W_DEFAULT) &&
        height == settings_get_int(prefs, "window", "height", WINDOW_H_DEFAULT))
        return;
    settings_set_int(prefs, "window", "width", width);
    settings_set_int(prefs, "window", "height", height);
    settings_save(prefs);
}

/* ------------------------------------------------------------ helpers -- */

/* A passing message in the status bar ("" none). */
static void set_status(const char *text, bool error)
{
    strlcpy(app.status, text, sizeof app.status);
    app.status_is_error = error;
}

const char *app_status_text(bool *error)
{
    const struct document *doc = &app.doc;
    *error = false;
    if (app.status[0] != '\0') {
        *error = app.status_is_error;
        return app.status;
    }
    if (doc_modified(doc) && app.recovery_problem[0] != '\0') {
        /* L5: until a recovery write succeeds again */
        static char line[sizeof app.status];
        snprintf(line, sizeof line, "Modified - not kept for recovery: %s",
                 app.recovery_problem);
        *error = true;
        return line;
    }
    return doc->read_only ? "Read-only"
         : doc->file_read_only ? (doc_modified(doc) ? "Modified - the file is read-only"
                                                    : "The file is read-only")
         : doc_modified(doc) ? "Modified" : "";
}

static void dialog_message(int purpose, enum dialog_icon icon, const char *title,
                           const char *text, const char *const *buttons, int count, int focus,
                           int cancel);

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

/* --selftest terminate: no recovery file but the one the end writes. */
static bool recovery_paused;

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
    if (recovery_file[0] == '\0' || recovery_paused)
        return false;                   /* (a scene keeps none) */
    if (!doc_modified(&app.doc) || app.doc.read_only || recovery_job.active)
        return false;
    if (recovery_exists && recovery_generation == app.doc.generation)
        return false;
    return now >= last_input_ms + RECOVERY_IDLE_MS &&
           (recovery_last_ms == 0 || now >= recovery_last_ms + RECOVERY_EVERY_MS);
}

/* A recovery write ended (audit 18 L5): after RECOVERY_FAILS_SAY
 * failures in a row the status bar says the text is not kept, and why,
 * until one succeeds; the log has each failure. -EAGAIN (an edit
 * cancelled it) is neither. */
static void recovery_result(int err)
{
    if (err == -EAGAIN)
        return;
    if (err >= 0) {
        app.recovery_fails = 0;
        app.recovery_problem[0] = '\0';
        return;
    }
    (void)program_log(LOG_PROBLEM, "notepad: the recovery file %s can't be written: %s",
                      recovery_file, error_name(-err));
    if (++app.recovery_fails >= RECOVERY_FAILS_SAY)
        strlcpy(app.recovery_problem, np_error_text(err), sizeof app.recovery_problem);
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
        int err = recovery_job_start(&recovery_job, &app.doc, recovery_file);
        if (err < 0) {
            recovery_result(err);       /* try again later */
            return;
        }
    }
    if (recovery_job.active) {
        int r = recovery_job_step(&recovery_job, &app.doc, RECOVERY_SLICE);
        if (r == 1) {
            recovery_exists = true;
            recovery_generation = app.doc.generation;
        }
        if (r != 0)
            recovery_result(r == 1 ? 0 : r);
    }
}
/* ------------------------------------------------------------ the frame -- */

/*
 * Recompute the layout; if the areas moved, everything must be repainted,
 * and if only the scroll bars' ranges changed, just they.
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
}

/* The window's title: "*notes.txt - Notepad" (the name cut to fit). */
static void update_title(void)
{
    char name[KUI_TITLE_MAX];
    const char *base = doc_name(&app.doc);
    size_t room = KUI_TITLE_MAX - 1 - strlen(" - Notepad") - 1;
    size_t length = strlen(base);
    if (length > room) {
        length = room - 3;
        while (length > 0 && ((uint8_t)base[length] & 0xC0) == 0x80)
            length--;                       /* not in the middle of a letter */
        snprintf(name, sizeof name, "%.*s...", (int)length, base);
    } else {
        strlcpy(name, base, sizeof name);
    }
    char title[KUI_TITLE_MAX];
    snprintf(title, sizeof title, "%s%s - Notepad", doc_modified(&app.doc) ? "*" : "", name);
    if (strcmp(title, title_shown) == 0)
        return;
    strlcpy(title_shown, title, sizeof title_shown);
    if (app.kui != NULL && kui_set_title(app.kui, title) < 0)
        (void)kui_set_title(app.kui, "Notepad");    /* (a name it refused) */
}

/* What the find bar highlights in the text (a copy, so a change of the
 * text at the same length is seen too). */
static void update_highlight(void)
{
    static char shown[FIND_MAX + 1];
    struct view *v = &app.view;
    bool on = app.find.open && app.find.find_length > 0;
    unsigned flags = (app.find.match_case ? FIND_CASE : 0) | (app.find.whole_word ? FIND_WORD : 0);
    size_t length = on ? app.find.find_length : 0;
    if ((v->highlight != NULL) == on && v->highlight_length == length &&
        v->highlight_flags == flags && memcmp(shown, app.find.find, length) == 0)
        return;
    memcpy(shown, app.find.find, length);
    shown[length] = '\0';
    v->highlight = on ? shown : NULL;
    v->highlight_length = length;
    v->highlight_flags = flags;
    view_damage(v, v->text);
}

/* After every message: the layout, the title and the highlight follow
 * the state (ui.c draws the rest from it). */
static void refresh(void)
{
    update_layout();
    update_title();
    update_highlight();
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
 * paths of files copied in Files - can be pasted here. A scene (the
 * window's self-test) has its own, so a test never changes the person's.
 */
static char  *scene_clip;
static size_t scene_clip_length;

static int clip_put(const char *text, size_t n)
{
    if (!app.scene)
        return clipboard_put_text(text, n);
    if (memchr(text, '\0', n) != NULL)
        return -EINVAL;                 /* as the system's: text has no NULs */
    char *copy = malloc(n + 1);
    if (copy == NULL)
        return -ENOMEM;
    memcpy(copy, text, n);
    copy[n] = '\0';
    free(scene_clip);
    scene_clip = copy;
    scene_clip_length = n;
    return 0;
}

static char *clip_get(size_t *n, int *err)
{
    if (!app.scene)
        return clipboard_get_text(n, err);
    if (scene_clip == NULL) {
        *err = -ENOENT;
        return NULL;
    }
    char *copy = malloc(scene_clip_length + 1);
    if (copy == NULL) {
        *err = -ENOMEM;
        return NULL;
    }
    memcpy(copy, scene_clip, scene_clip_length + 1);
    *n = scene_clip_length;
    *err = 0;
    return copy;
}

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
    int err = clip_put(text, n);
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
    paste_text = clip_get(&paste_length, &err);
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

/* ------------------------------------------------------------- dialogs -- */

/* Questions that decide about the person's files or unsaved work: only
 * the person answers them (KUI_PERSON_ONLY; docs/AI.md 3.1). An agent may
 * answer a notice's OK and type a line number. */
static bool purpose_person_only(int purpose)
{
    return purpose != PURPOSE_NOTICE && purpose != PURPOSE_GO_TO;
}

static void dialog_open_common(int purpose, const char *title, const char *text)
{
    struct dialog *d = &app.dialog;
    d->generation++;                    /* a new layer: kui gives it the keys */
    d->purpose = purpose;
    d->person_only = purpose_person_only(purpose);
    strlcpy(d->title, title, sizeof d->title);
    strlcpy(d->text, text, sizeof d->text);
    d->error[0] = '\0';
    d->field[0] = '\0';
    app.menu_open = -1;
    app.want_focus = FOCUS_DIALOG;
    app.focus_tries = 0;
}

static void dialog_message(int purpose, enum dialog_icon icon, const char *title,
                           const char *text, const char *const *buttons, int count, int focus,
                           int cancel)
{
    dialog_open_common(purpose, title, text);
    struct dialog *d = &app.dialog;
    d->kind = DIALOG_MESSAGE;
    d->icon = icon;
    if (count > DIALOG_BUTTONS)
        count = DIALOG_BUTTONS;
    for (int i = 0; i < count; i++)
        d->buttons[i] = buttons[i];
    d->button_count = count;
    d->focus = focus >= 0 && focus < count ? focus : 0;
    d->cancel = cancel >= 0 && cancel < count ? cancel : count - 1;
}

/* A line to type, `value` in it all selected (typing replaces it), or
 * with `caret_at_end` the caret after it (Open: only the folder). */
static void dialog_prompt(int purpose, const char *title, const char *text, const char *value,
                          bool caret_at_end)
{
    dialog_open_common(purpose, title, text);
    struct dialog *d = &app.dialog;
    d->kind = DIALOG_PROMPT;
    d->icon = ICON_INFO;
    d->buttons[0] = "OK";
    d->buttons[1] = "Cancel";
    d->button_count = 2;
    d->focus = 0;
    d->cancel = 1;
    strlcpy(d->field, value, sizeof d->field);
    app.select_field = !caret_at_end;
}

static void dialog_close(void)
{
    app.dialog.kind = DIALOG_NONE;
    if (app.want_focus == FOCUS_DIALOG)
        app.want_focus = FOCUS_NONE;
}

/* Copy a dialog field's text without spaces around it. */
static void field_text(const char *text, char *out, size_t size)
{
    while (*text == ' ')
        text++;
    strlcpy(out, text, size);
    size_t n = strlen(out);
    while (n > 0 && out[n - 1] == ' ')
        out[--n] = '\0';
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
    return 0;
}

static void perform(enum action action);
static bool open_file(const char *path, char *detail, size_t size);
static void open_chosen(int handle, const char *path);

/*
 * THE SYSTEM FILE CHOOSER (TK5; kui_choose). Open and Save as ask the
 * desktop, whose chooser hands back the file the person chose: for Open,
 * opened for reading; for Save, an empty file to write, which is put in
 * the chosen place (synced, the old file whole until then) once we say
 * so (kui_save_finish). One request at a time. Without a desktop (the
 * whole screen is Notepad's: -ENOSYS) the typed-path dialogs below are
 * used instead. A scene (the self-test) with scene_chooser set stands in
 * for the desktop: it notes the request, and the test answers it.
 */
#define CHOOSER_TYPES "txt"

static uint32_t choose_request;         /* the one open, or 0           */
static unsigned choose_mode;
static int      saving_error;           /* writing the chosen file failed */
static char     saving_path[FILE_PATH_MAX];
static uint32_t saving_identity;        /* the document being saved     */
/* The document when the chooser was asked (audit 18; Paint's M1 twin):
 * the chooser is not modal, so the person may go on typing while it is
 * up. An Open answer then must not replace text changed meanwhile
 * unasked. */
static uint32_t choose_identity;
static uint64_t choose_generation;
static bool     choose_modified;
/* An Open answer waiting for "Save changes?" (ACTION_OPEN_CHOSEN): the
 * file handed over, kept open until then; closed when nothing waits. */
static int      chosen_handle = -1;
static char     chosen_path[FILE_PATH_MAX];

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
    int r;
    if (app.scene) {
        if (!app.scene_chooser)
            return false;
        r = (int)++app.scene_requests;
        snprintf(app.scene_log, sizeof app.scene_log, "choose %s in %s as %s",
                 mode == WM_CHOOSE_SAVE ? "save" : "open", start != NULL ? start : "-",
                 name != NULL ? name : "-");
    } else {
        if (app.kui == NULL)
            return false;
        r = kui_choose(app.kui, MSG_CHOOSER, mode, start, name, CHOOSER_TYPES);
    }
    if (r == -ENOSYS)
        return false;
    if (r < 0) {
        char text[200];
        snprintf(text, sizeof text, "The file chooser can't be shown: %s", np_error_text(r));
        pending = ACTION_NONE;
        notice(ICON_ERROR, mode == WM_CHOOSE_SAVE ? "Save as" : "Open", text);
        return true;
    }
    choose_request = (uint32_t)r;
    choose_mode = mode;
    choose_identity = doc_identity;
    choose_generation = app.doc.generation;
    choose_modified = doc_modified(&app.doc);
    return true;
}

static void open_save_as(const char *value)
{
    /* Asked afresh (not back from a typed path that failed): the
     * chooser, starting at the file (or in the last folder used, with
     * "untitled.txt"). */
    if (value == NULL) {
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
                  suggestion, false);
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

/* Save, but another program changed the file since Notepad loaded or
 * last saved it (audit 18 M1, M2, M3): the person decides - replace it
 * with this text, take theirs (this text is lost), or neither. Only the
 * person: an agent's answer is refused (purpose_person_only). What was
 * pending (New, Open, Exit after "Save") waits for a replace. */
static void ask_overwrite(void)
{
    char text[600];
    snprintf(text, sizeof text, "%s was changed by another program after Notepad opened or "
             "last saved it. Replace it with your text (theirs is lost), reload theirs (your "
             "changes are lost), or cancel?", doc_name(&app.doc));
    static const char *const buttons[] = { "Replace", "Reload", "Cancel" };
    dialog_message(PURPOSE_OVERWRITE, ICON_WARNING, "File changed", text, buttons, 3, 2, 2);
}

/* Ctrl+S: save under the current name, or ask for one. True if saved. */
static bool save_command(void)
{
    if (app.doc.path[0] == '\0') {
        open_save_as(NULL);
        return false;                       /* continues in the dialog */
    }
    /* Whatever the poll saw or missed (the window inactive, a dialog
     * open, a change in the last 2 s): is it still our version? */
    if (doc_disk_check(&app.doc) == DISK_CHANGED) {
        ask_overwrite();
        return false;                       /* continues in the dialog */
    }
    char detail[400];
    int err = save_to(app.doc.path, detail, sizeof detail);
    if (err == 0)
        return true;
    if (err == -ESTALE) {
        ask_overwrite();                    /* changed between the look and the save */
        return false;
    }
    save_failed(err, detail);
    return false;
}

/* Save as `path` from the dialog; keep the dialog open with the error if
 * it fails, so the person can fix the path. */
static void save_as(const char *path)
{
    char detail[400];
    if (save_to(path, detail, sizeof detail) < 0) {
        if (app.dialog.kind != DIALOG_PROMPT || app.dialog.purpose != PURPOSE_SAVE_AS)
            open_save_as(path);
        strlcpy(app.dialog.error, detail, sizeof app.dialog.error);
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
    int tab = (int)app.doc.tab_width;
    if (doc_load(&app.doc, path, detail, size) < 0)
        return false;
    recovery_forget();
    doc_set_tab_width(&app.doc, (size_t)tab);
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

static size_t tab_width_setting(void)
{
    return (size_t)settings_get_int_in(prefs, "edit", "tab_width", TAB_WIDTH_DEFAULT, 1,
                                       TAB_WIDTH_MAX);
}

static void perform(enum action action)
{
    switch (action) {
    case ACTION_NEW:
        recovery_forget();
        doc_free(&app.doc);
        doc_init(&app.doc);
        doc_set_tab_width(&app.doc, tab_width_setting());
        reset_view();
        break;
    case ACTION_OPEN: {
        char start[FILE_PATH_MAX];
        chooser_folder(start, sizeof start);
        if (ask_chooser(WM_CHOOSE_OPEN, start[0] != '\0' ? start : NULL, NULL))
            break;
        char folder[FILE_PATH_MAX];
        current_folder(folder, sizeof folder);
        /* Only the folder is typed in: the caret after it. */
        dialog_prompt(PURPOSE_OPEN, "Open", "Open the file (a path, e.g. /disk/notes.txt):",
                      folder, true);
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
    case ACTION_OPEN_CHOSEN: {
        int handle = chosen_handle;
        chosen_handle = -1;
        if (handle >= 0)
            open_chosen(handle, chosen_path);   /* closes it */
        break;
    }
    case ACTION_EXIT:
        quitting = true;
        recovery_forget();              /* saved, or "Don't save": decided */
        if (app.kui != NULL)
            kui_quit(app.kui, 0);
        break;
    case ACTION_NONE:
        break;
    }
}

/* Load `path` (from the Open dialog, a recent file or the command line). */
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

bool app_open_file(const char *path, char *detail, size_t size)
{
    bool ok = open_file(path, detail, size);
    if (ok)
        refresh();
    return ok;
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
    doc_set_tab_width(&app.doc, tab_width_setting());
    reset_view();
    /* Keep it safe as OUR recovery file before the old one goes. */
    if (recovery_write(&app.doc, recovery_file) == 0) {
        recovery_exists = true;
        recovery_generation = app.doc.generation;
        recovery_delete(offered.file);
    }
    /* M3: the file may have moved on since Notepad stopped. Save asks
     * then (save_command), and the disk check offers Reload. */
    if (doc_disk_check(&app.doc) == DISK_CHANGED) {
        char text[sizeof app.status];
        snprintf(text, sizeof text, "The unsaved text was restored. %s changed on the disk "
                 "since: saving asks before it replaces it.", doc_name(&app.doc));
        set_status(text, false);
        next_disk_check = 0;            /* the question, at the next look */
        return;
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
        field_text(app.dialog.field, path, sizeof path);
        if (path[0] == '\0' || path[strlen(path) - 1] == '/') {
            strlcpy(app.dialog.error, "Type a file name.", sizeof app.dialog.error);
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
        field_text(app.dialog.field, path, sizeof path);
        if (path[0] == '\0') {
            strlcpy(app.dialog.error, "Type the path of a file.", sizeof app.dialog.error);
        } else if (!open_file(path, detail, sizeof detail)) {
            strlcpy(app.dialog.error, detail, sizeof app.dialog.error);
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
        field_text(app.dialog.field, path, sizeof path);
        if (!parse_line(path, &line, &column)) {
            snprintf(app.dialog.error, sizeof app.dialog.error,
                     "Type a line number from 1 to %lu (or line:column).",
                     (unsigned long)tb_lines(&app.doc.text));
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
    case PURPOSE_OVERWRITE:
        dialog_close();
        if (button == 0) {
            /* Replace: the file as it is now is the one to replace (the
             * save still refuses one changed again meanwhile: asks again). */
            doc_disk_refresh(&app.doc);
            if (save_command()) {
                enum action next = pending;
                pending = ACTION_NONE;
                perform(next);
            }
        } else if (button == 1) {
            pending = ACTION_NONE;
            perform(ACTION_RELOAD);
        } else {
            pending = ACTION_NONE;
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
        if (app.doc.disk.gone)
            return;                         /* still gone: said already */
        /* Keep the text, and make sure closing asks to save it. The path
         * is still watched (audit 18 M2): a file that appears there again
         * is another program's, and a question before Save replaces it. */
        doc_disk_gone(&app.doc);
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

/* Find from `from` (forwards or backwards) and select the match. */
static bool find_from(size_t from, bool backward, bool quiet)
{
    struct find_bar *f = &app.find;
    if (f->find_length == 0)
        return false;
    size_t s, e;
    bool wrapped;
    bool found = doc_find(&app.doc, f->find, f->find_length, from,
                          find_flags() | (backward ? FIND_BACKWARD : 0), &s, &e, &wrapped);
    f->not_found = !found;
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
    if (app.find.find_length == 0) {
        find_open(app.find.replace);        /* nothing to find yet: ask */
        return;
    }
    find_from(backward ? doc_sel_start(&app.doc) : doc_sel_end(&app.doc), backward, false);
}

static void set_find_text(const char *text, size_t length)
{
    struct find_bar *f = &app.find;
    if (length > FIND_MAX) {
        length = FIND_MAX;
        while (length > 0 && ((uint8_t)text[length] & 0xC0) == 0x80)
            length--;                   /* not in the middle of a letter */
    }
    memcpy(f->find, text, length);
    f->find[length] = '\0';
    f->find_length = strlen(f->find);   /* (a NUL typed ends it) */
}

/* Open the find bar (with the Replace row when `replace`); a short
 * selection on one line becomes the text to find, all selected in the
 * field so typing replaces it. */
static void find_open(bool replace)
{
    struct find_bar *f = &app.find;
    f->replace = replace;
    f->open = true;
    size_t a = doc_sel_start(&app.doc), b = doc_sel_end(&app.doc);
    if (b > a && b - a < FIND_MAX &&
        tb_line_of(&app.doc.text, a) == tb_line_of(&app.doc.text, b)) {
        char text[FIND_MAX + 1];
        tb_copy(&app.doc.text, a, b - a, text);
        set_find_text(text, b - a);
    }
    f->origin = a;
    f->not_found = false;
    app.want_focus = FOCUS_FIND;
    app.select_field = true;
    app.focus_tries = 0;
}

static void find_close(void)
{
    if (!app.find.open)
        return;
    app.find.open = false;
    app.want_focus = FOCUS_TEXT;
    app.focus_tries = 0;
}

/* Agents change the text only through these: say so, and how to undo. */
static void agent_changed(const struct kui_msg *m)
{
    if (m != NULL && m->source == KUI_SOURCE_AGENT)
        set_status("An agent changed the text. Ctrl+Z takes it back.", false);
}

/* Replace the selection if it is a match, then find the next one. */
static void replace_one(const struct kui_msg *m)
{
    struct find_bar *f = &app.find;
    if (f->find_length == 0)
        return;
    if (app.doc.read_only) {
        edit_failed(-EROFS);
        return;
    }
    size_t a = doc_sel_start(&app.doc), b = doc_sel_end(&app.doc), e;
    bool replaced = false;
    if (b > a && doc_match_at(&app.doc, f->find, f->find_length, a, find_flags(), &e) &&
        e == b) {
        size_t first, last;
        selection_lines(&first, &last);
        int err = doc_replace(&app.doc, a, b, f->with, f->with_length, UNDO_OTHER);
        doc_seal(&app.doc);
        changed(first, last, err, true);
        if (err < 0)
            return;
        replaced = true;
    }
    find_from(doc_sel_end(&app.doc), false, false);
    if (replaced)
        agent_changed(m);
}

static void replace_all(const struct kui_msg *m)
{
    struct find_bar *f = &app.find;
    if (f->find_length == 0)
        return;
    if (app.doc.read_only) {
        edit_failed(-EROFS);
        return;
    }
    size_t count, first, last;
    selection_lines(&first, &last);
    int err = doc_replace_all(&app.doc, f->find, f->find_length, f->with, f->with_length,
                              find_flags(), 0, doc_length(&app.doc), &count);
    if (err < 0) {
        edit_failed(err);
        return;
    }
    if (count > 0) {
        view_damage_all(&app.view);
        changed(first, last, 0, true);
    }
    char text[120];
    if (count == 0)
        snprintf(text, sizeof text, "Not found.");
    else
        snprintf(text, sizeof text, "%s %lu match%s.%s",
                 m != NULL && m->source == KUI_SOURCE_AGENT ? "An agent replaced" : "Replaced",
                 (unsigned long)count, count == 1 ? "" : "es",
                 m != NULL && m->source == KUI_SOURCE_AGENT ? " Ctrl+Z takes it back." : "");
    set_status(text, count == 0);
}

enum find_toggle { TOGGLE_CASE, TOGGLE_WORD, TOGGLE_WRAP };

static void toggle_find_option(enum find_toggle which)
{
    struct find_bar *f = &app.find;
    if (which == TOGGLE_CASE) {
        f->match_case = !f->match_case;
        save_bool("find", "match_case", f->match_case);
    } else if (which == TOGGLE_WORD) {
        f->whole_word = !f->whole_word;
        save_bool("find", "whole_word", f->whole_word);
    } else {
        f->wrap = !f->wrap;
        save_bool("find", "wrap", f->wrap);
    }
    /* The result may change: search again from where typing began. */
    if (f->find_length > 0 && which != TOGGLE_WRAP)
        find_from(f->origin, false, true);
}

/* The Find field's text changed: search as you type, from where it began. */
static void find_typed(const struct kui_msg *m)
{
    struct find_bar *f = &app.find;
    char old[FIND_MAX + 1];
    size_t old_length = f->find_length;
    memcpy(old, f->find, old_length);
    set_find_text(m->text != NULL ? m->text : "", m->text != NULL ? m->text_len : 0);
    if (f->find_length == old_length && memcmp(old, f->find, old_length) == 0)
        return;
    if (f->find_length == 0) {
        f->not_found = false;
        move_to(f->origin, false, false);
    } else {
        find_from(f->origin, false, true);
    }
}

static void with_typed(const struct kui_msg *m)
{
    struct find_bar *f = &app.find;
    size_t length = m->text != NULL ? m->text_len : 0;
    if (length > FIND_MAX)
        length = FIND_MAX;
    if (length > 0)
        memcpy(f->with, m->text, length);
    f->with[length] = '\0';
    f->with_length = strlen(f->with);
}

/* ---------------------------------------------------------- view things -- */

static void set_wrap(bool wrap)
{
    view_set_wrap(&app.view, &app.doc, wrap);
    save_bool("view", "word_wrap", wrap);
    set_status(wrap ? "Word wrap on." : "Word wrap off.", false);
}

/* The document font for the zoom step and the window's scale. */
static void apply_font(void)
{
    app.text_size = fonts_set_text_size(app.text_size, app.scale);
    update_layout();
    view_damage_all(&app.view);
}

/* Zoom by `step` zoom steps (0: back to 100 %). */
static void zoom(int step)
{
    int i = 0;
    while (i + 1 < ZOOM_STEPS && zoom_sizes[i] < app.text_size)
        i++;
    int32_t size = step == 0 ? app.font_size : zoom_sizes[i];
    if (step > 0 && i + 1 < ZOOM_STEPS)
        size = zoom_sizes[i + 1];
    else if (step < 0 && i > 0)
        size = zoom_sizes[i - 1];
    if (size == app.text_size)
        return;
    app.text_size = size;
    apply_font();
    save_int("view", "font_size", app.text_size);
    view_reveal_caret(&app.view, &app.doc);
    char text[40];
    snprintf(text, sizeof text, "Zoom %d%%", (int)(app.text_size * 100 / app.font_size));
    set_status(text, false);
}

/* Format > Font: the dialog shows what is in force; OK applies it. */
static void font_open(void)
{
    app.menu_open = -1;
    app.context_open = false;
    app.font.open = true;
    app.font.size = app.font_size;
    app.font.wrap = app.view.wrap;
    app.font.generation++;
    app.want_focus = FOCUS_FONT;        /* on OK: Enter takes the choice */
}

/* The font chosen: the base size (zoom stays on top of it, as the same
 * number of steps) and word wrap; both saved. */
static void font_apply(void)
{
    int32_t size = fonts_nearest_size(app.font.size);
    int base = 0, zoomed = 0, chosen = 0;
    for (int i = 0; i < ZOOM_STEPS; i++) {
        if (zoom_sizes[i] == app.font_size)
            base = i;
        if (zoom_sizes[i] == fonts_nearest_size(app.text_size))
            zoomed = i;
        if (zoom_sizes[i] == size)
            chosen = i;
    }
    int step = chosen + (zoomed - base);
    step = step < 0 ? 0 : step >= ZOOM_STEPS ? ZOOM_STEPS - 1 : step;
    app.font.open = false;
    if (app.font.wrap != app.view.wrap)
        set_wrap(app.font.wrap);
    if (size != app.font_size || zoom_sizes[step] != app.text_size) {
        app.font_size = size;
        app.text_size = zoom_sizes[step];
        apply_font();
        save_int("font", "size", app.font_size);
        save_int("view", "font_size", app.text_size);
        view_reveal_caret(&app.view, &app.doc);
        char text[60];
        snprintf(text, sizeof text, "Font: Mono %d", (int)app.font_size);
        set_status(text, false);
    }
    app.want_focus = FOCUS_TEXT;
}

/* Edit > Time/date (F5): the local time and date, as Windows' Notepad
 * types it ("14:05 23/12/2026" there; here the ISO order, which reads
 * the same everywhere). */
static void time_date(void)
{
    char text[40];
    int64_t now = 1798034700;           /* (a scene: 23 Dec 2026, 14:05 UTC) */
    if (!app.scene && (unix_time(&now) < 0 || now <= 0)) {
        set_status("The clock is not set, so there is no time to type.", true);
        return;
    }
    struct clock_zone zone;
    if (!app.scene && clock_zone(&zone) == 0)
        now += (int64_t)zone.offset_minutes * 60;
    int64_t days = now / 86400, secs = now % 86400;
    int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int64_t day = doy - (153 * mp + 2) / 5 + 1, month = mp < 10 ? mp + 3 : mp - 9;
    int64_t year = yoe + era * 400 + (month <= 2);
    snprintf(text, sizeof text, "%02ld:%02ld %04ld-%02ld-%02ld", (long)(secs / 3600),
             (long)(secs / 60 % 60), (long)year, (long)month, (long)day);
    type_text(text, strlen(text));
}

/* ------------------------------------------------------------ commands -- */

bool command_enabled(enum command c)
{
    const struct document *doc = &app.doc;
    switch (c) {
    case CMD_UNDO:   return doc_can_undo(doc) && !doc->read_only;
    case CMD_REDO:   return doc_can_redo(doc) && !doc->read_only;
    case CMD_CUT:
    case CMD_DELETE: return doc_has_selection(doc) && !doc->read_only;
    case CMD_COPY:   return doc_has_selection(doc);
    case CMD_PASTE:  return (app.scene || clipboard_has(CLIPBOARD_TEXT)) && !doc->read_only;
    case CMD_RELOAD: return doc->path[0] != '\0' && doc->disk.known;
    case CMD_FIND_NEXT:
    case CMD_FIND_PREVIOUS: return app.find.find_length > 0;
    case CMD_REPLACE:
    case CMD_INDENT:
    case CMD_UNINDENT:
    case CMD_EOL_LF:
    case CMD_EOL_CRLF:
    case CMD_EOL_CR:
    case CMD_ENC_UTF8:
    case CMD_ENC_UTF8_BOM:
    case CMD_ENC_UTF16LE:
    case CMD_ENC_UTF16BE:
    case CMD_ENC_CP1252:
    case CMD_TIME_DATE: return !doc->read_only;
    case CMD_ZOOM_IN:  return app.text_size < zoom_sizes[ZOOM_STEPS - 1];
    case CMD_ZOOM_OUT: return app.text_size > zoom_sizes[0];
    default:
        if (c >= CMD_RECENT_FIRST && c <= CMD_RECENT_LAST)
            return (size_t)(c - CMD_RECENT_FIRST) < recent_count;
        return c > CMD_NONE && c < CMD_COUNT;
    }
}

/* Menu items that show a check mark when on. */
bool command_checked(enum command c)
{
    const struct document *doc = &app.doc;
    switch (c) {
    case CMD_WORD_WRAP:   return app.view.wrap;
    case CMD_STATUS_BAR:  return app.status_bar;
    case CMD_EOL_LF:      return doc->eol == EOL_LF;
    case CMD_EOL_CRLF:    return doc->eol == EOL_CRLF;
    case CMD_EOL_CR:      return doc->eol == EOL_CR;
    case CMD_ENC_UTF8:
    case CMD_ENC_UTF8_BOM:
    case CMD_ENC_UTF16LE:
    case CMD_ENC_UTF16BE:
    case CMD_ENC_CP1252:  return doc->encoding == (enum text_encoding)(c - CMD_ENC_UTF8);
    case CMD_AUTO_INDENT: return app.auto_indent;
    case CMD_SPACES:      return app.insert_spaces;
    default:              return false;
    }
}

/* Run a command. `m` is the message that asked for it (NULL: a key in
 * the text), so what an agent did can be said. */
static void execute(enum command command, const struct kui_msg *m)
{
    if (m != NULL && m->source == KUI_SOURCE_AGENT && command_person_only(command)) {
        set_status("That is for the person only: an agent can't do it.", true);
        return;                         /* (kui refuses it first; twice safe) */
    }
    if (!command_enabled(command)) {
        if (command == CMD_PASTE && app.doc.read_only)
            edit_failed(-EROFS);
        if (command != CMD_PASTE && command != CMD_CUT && command != CMD_COPY &&
            command != CMD_DELETE)
            return;
    }
    size_t first, last;
    uint64_t generation = app.doc.generation;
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
        dialog_prompt(PURPOSE_GO_TO, "Go to line", text, value, false);
        break;
    }
    case CMD_WORD_WRAP:  set_wrap(!app.view.wrap); break;
    case CMD_FONT:
        font_open();
        break;
    case CMD_STATUS_BAR:
        app.status_bar = !app.status_bar;
        save_bool("view", "status_bar", app.status_bar);
        break;
    case CMD_ZOOM_IN:    zoom(1); break;
    case CMD_ZOOM_OUT:   zoom(-1); break;
    case CMD_ZOOM_RESET: zoom(0); break;
    case CMD_TIME_DATE:  time_date(); break;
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
    case CMD_ENC_UTF8:
    case CMD_ENC_UTF8_BOM:
    case CMD_ENC_UTF16LE:
    case CMD_ENC_UTF16BE:
    case CMD_ENC_CP1252:
        /* The text stays as it is; the next save writes it this way
         * (refused, with the place, if the encoding can't hold it). */
        doc_set_encoding(&app.doc, (enum text_encoding)(command - CMD_ENC_UTF8));
        view_damage_all(&app.view);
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
    case CMD_COUNT:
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
    if (app.doc.generation != generation)
        agent_changed(m);
}

/* Open menu `menu` (-1: close them). */
static void menu_open(int menu)
{
    if (menu == app.menu_open)
        return;
    app.menu_open = menu;
    app.menu_generation++;
}

/* The edit menu at (x, y) in the window (a right-click, the Menu key). */
static void context_open(int32_t x, int32_t y)
{
    menu_open(-1);
    app.context_open = true;
    app.context_x = x;
    app.context_y = y;
    app.menu_generation++;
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


/* The edit menu at the caret (the Menu key, Shift+F10), in the window. */
static void context_at_caret(void)
{
    struct gfx_rect editor = gfx_rect_make(0, 0, app.view.width, app.view.height);
    if (app.kui != NULL)
        (void)kui_rect_of(kui_app_ui(app.kui), ui_editor_id(), &editor);
    int32_t x, y, h;
    if (!view_caret_point(&app.view, &app.doc, &x, &y, &h)) {
        x = app.view.text.x + app.view.text.w / 2;
        y = app.view.text.y + app.view.text.h / 2;
        h = 0;
    }
    context_open(editor.x + x, editor.y + y + h);
}

/* A key while the text has the keyboard (kui hands the editor the
 * platform's own key events: KUI_RAW_KEYS), so every key does exactly
 * what it did before kui. Menus, dialogs and the find bar's fields get
 * their keys from kui itself. */
static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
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
                menu_open(i);
                return;
            }
        if (letter == 'z') {
            execute(CMD_WORD_WRAP, NULL);
            return;
        }
    }
    if (ctrl && !alt) {
        switch (e->key) {
        case KEY_EQUAL:
        case KEY_KP_PLUS:  execute(CMD_ZOOM_IN, NULL); return;
        case KEY_MINUS:
        case KEY_KP_MINUS: execute(CMD_ZOOM_OUT, NULL); return;
        case KEY_0:
        case KEY_KP_0:     execute(CMD_ZOOM_RESET, NULL); return;
        default: break;
        }
        if (e->codepoint == '+' || e->codepoint == '=') {
            execute(CMD_ZOOM_IN, NULL);
            return;
        }
    }
    if (ctrl && !alt && letter != 0) {
        static const struct { char letter; enum command plain, shifted; } keys[] = {
            { 'a', CMD_SELECT_ALL, CMD_SELECT_ALL }, { 'l', CMD_SELECT_LINE, CMD_SELECT_LINE },
            { 'c', CMD_COPY, CMD_COPY },             { 'x', CMD_CUT, CMD_CUT },
            { 'v', CMD_PASTE, CMD_PASTE },           { 'z', CMD_UNDO, CMD_REDO },
            { 'y', CMD_REDO, CMD_REDO },             { 's', CMD_SAVE, CMD_SAVE_AS },
            { 'o', CMD_OPEN, CMD_OPEN },             { 'n', CMD_NEW, CMD_NEW },
            { 'f', CMD_FIND, CMD_FIND },             { 'h', CMD_REPLACE, CMD_REPLACE },
            { 'g', CMD_GO_TO, CMD_GO_TO },           { 'q', CMD_EXIT, CMD_EXIT },
            { 'w', CMD_EXIT, CMD_EXIT },
        };
        for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
            if (keys[i].letter == letter) {
                execute(shift ? keys[i].shifted : keys[i].plain, NULL);
                return;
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
            execute(CMD_CUT, NULL);         /* the classic Shift+Delete */
        else
            edit(ctrl ? delete_word_right : doc_delete_forward);
        return;
    case KEY_INSERT:
        if (ctrl)
            execute(CMD_COPY, NULL);        /* the classic Ctrl+Insert */
        else if (shift)
            execute(CMD_PASTE, NULL);       /* and Shift+Insert */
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
        execute(shift ? CMD_FIND_PREVIOUS : CMD_FIND_NEXT, NULL);
        return;
    case KEY_F5:
        if (!shift && !ctrl && !alt)
            execute(CMD_TIME_DATE, NULL);
        return;
    case KEY_F10:
        if (shift)
            context_at_caret();
        else
            menu_open(0);
        return;
    case KEY_MENU:
        context_at_caret();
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

/* Scroll a scroll bar by a page, before or after its thumb. */
static void scroll_step(struct scrollbar *bar, enum scroll_part part)
{
    struct view *v = &app.view;
    int64_t page = bar->vertical ? (v->rows > 1 ? v->rows - 1 : 1) : v->text.w - 2 * fonts.cell;
    int64_t by = part == SCROLL_PAGE_BACK ? -page : part == SCROLL_PAGE_FORWARD ? page : 0;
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

static void set_hot(struct scrollbar *bar, enum scroll_part part, bool pressed)
{
    if (bar->hot != part || bar->pressed != pressed) {
        bar->hot = part;
        bar->pressed = pressed;
        view_damage(&app.view, bar->rect);
    }
}

/* Is the pointer outside the text (dragging past an edge scrolls)? */
static bool pointer_outside_text(void)
{
    const struct gfx_rect t = app.view.text;
    return mouse.y < t.y || mouse.y >= t.y + t.h || mouse.x < t.x || mouse.x >= t.x + t.w;
}

static void pointer_down(int32_t x, int32_t y, bool shift)
{
    struct view *v = &app.view;
    struct scrollbar *bars[2] = { &v->vbar, &v->hbar };
    for (int i = 0; i < 2; i++) {
        enum scroll_part part = scrollbar_hit(bars[i], x, y);
        if (part == SCROLL_NONE)
            continue;
        mouse.bar = bars[i];
        if (part == SCROLL_THUMB) {
            struct gfx_rect thumb = scrollbar_thumb(bars[i]);
            mouse.drag = DRAG_THUMB;
            mouse.grab = bars[i]->vertical ? y - thumb.y : x - thumb.x;
        } else {
            mouse.drag = DRAG_REPEAT;
            mouse.part = part;
            mouse.next_repeat = app_now() + REPEAT_DELAY_MS;
            scroll_step(bars[i], part);
        }
        set_hot(bars[i], part, true);
        return;
    }
    if (!gfx_rect_contains(v->text, x, y))
        return;
    size_t pos = view_pos_at(v, &app.doc, x, y);
    /* Double and triple clicks counted here (kui counts to two). */
    uint64_t now = app_now();
    int32_t dx = x - mouse.last_x, dy = y - mouse.last_y;
    if (mouse.last_click != 0 && now - mouse.last_click < DOUBLE_CLICK_MS &&
        dx * dx + dy * dy <= 16)
        mouse.clicks = mouse.clicks % 3 + 1;
    else
        mouse.clicks = 1;
    mouse.last_click = now;
    mouse.last_x = x;
    mouse.last_y = y;
    mouse.drag = DRAG_TEXT;
    if (mouse.clicks == 1) {
        move_to(pos, shift, false);
        return;
    }
    /* Remember the first word/line: dragging extends by whole words or
     * lines, always keeping it selected. */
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

static void pointer_drag(int32_t x, int32_t y)
{
    struct view *v = &app.view;
    if (mouse.drag == DRAG_TEXT) {
        drag_select(view_pos_at(v, &app.doc, x, y));
    } else if (mouse.drag == DRAG_THUMB) {
        struct scrollbar *bar = mouse.bar;
        int64_t p = scrollbar_position_at(bar, (bar->vertical ? y : x) - mouse.grab);
        if (bar->vertical)
            view_scroll_to(v, &app.doc, p, v->scroll_x);
        else
            view_scroll_to(v, &app.doc, (int64_t)v->top_line, p);
    } else if (mouse.drag == DRAG_REPEAT) {
        /* Repeat only while the pointer stays on the part (Windows does
         * the same): show it un-pressed when it leaves. */
        enum scroll_part part = scrollbar_hit(mouse.bar, x, y);
        set_hot(mouse.bar, part == mouse.part ? part : SCROLL_NONE, part == mouse.part);
    }
}

static void pointer_up(int32_t x, int32_t y)
{
    if (mouse.bar != NULL)
        set_hot(mouse.bar, scrollbar_hit(mouse.bar, x, y), false);
    mouse.drag = DRAG_NONE;
    mouse.bar = NULL;
}

/* The wheel: scrolls (with Shift, or a sideways wheel: sideways); with
 * Ctrl it zooms. `lines` + is down (or right). */
static void wheel(int64_t lines, bool sideways, uint32_t modifiers)
{
    struct view *v = &app.view;
    if (lines == 0)
        return;
    if (modifiers & KUI_MOD_CTRL) {
        if (!sideways)
            zoom(lines < 0 ? 1 : -1);
        return;
    }
    if (sideways || (modifiers & KUI_MOD_SHIFT))
        view_scroll_to(v, &app.doc, (int64_t)v->top_line, v->scroll_x + lines * 6 * fonts.cell);
    else
        view_scroll_rows(v, &app.doc, lines * WHEEL_LINES);
    if (mouse.drag == DRAG_TEXT)
        drag_select(view_pos_at(v, &app.doc, mouse.x, mouse.y));
}

/* The editor's messages: its size, its raw keys, the pointer. */
static void on_editor(const struct kui_msg *m)
{
    struct view *v = &app.view;
    switch (m->what) {
    case KUI_WHAT_SIZE:
        v->width = (int32_t)m->value;
        v->height = (int32_t)m->last;
        update_layout();
        view_damage_all(v);
        view_reveal_caret(v, &app.doc);
        if (app.kui != NULL)
            kui_frame_points(kui_app_ui(app.kui), &app.window_w, &app.window_h);
        if (app.start_line > 0 && v->width > 0 && v->height > 0) {
            go_to(app.start_line, 1);   /* notepad FILE:LINE */
            app.start_line = 0;
        }
        if (app.want_focus == FOCUS_NONE && app.kui != NULL &&
            kui_focused(kui_app_ui(app.kui)) == 0)
            app.want_focus = FOCUS_TEXT;
        return;
    case KUI_WHAT_RAW_KEY:
        if (m->raw != NULL && m->raw_size == sizeof(struct input_event))
            on_key(m->raw);
        return;
    case KUI_WHAT_HOVER:
        mouse.x = m->x;
        mouse.y = m->y;
        if (mouse.drag == DRAG_NONE) {
            set_hot(&v->vbar, scrollbar_hit(&v->vbar, m->x, m->y), false);
            set_hot(&v->hbar, scrollbar_hit(&v->hbar, m->x, m->y), false);
        }
        return;
    case KUI_WHAT_LEAVE:
        if (mouse.drag == DRAG_NONE) {
            set_hot(&v->vbar, SCROLL_NONE, false);
            set_hot(&v->hbar, SCROLL_NONE, false);
        }
        return;
    case KUI_WHAT_DOWN:
        mouse.x = m->x;
        mouse.y = m->y;
        pointer_down(m->x, m->y, (m->modifiers & KUI_MOD_SHIFT) != 0);
        return;
    case KUI_WHAT_DRAG:
        mouse.x = m->x;
        mouse.y = m->y;
        pointer_drag(m->x, m->y);
        return;
    case KUI_WHAT_UP:
        pointer_up(m->x, m->y);
        return;
    case KUI_WHAT_WHEEL:
        wheel(m->value, m->last == KUI_WHEEL_SIDEWAYS, m->modifiers);
        return;
    case KUI_WHAT_MENU:
        /* a right-click: the caret goes there first unless it is in the
         * selection (as in every editor), then the edit menu */
        if (m->source == KUI_SOURCE_PERSON && app.kui != NULL) {
            struct gfx_rect r;
            if (kui_rect_of(kui_app_ui(app.kui), ui_editor_id(), &r) &&
                gfx_rect_contains(v->text, m->x - r.x, m->y - r.y)) {
                size_t pos = view_pos_at(v, &app.doc, m->x - r.x, m->y - r.y);
                if (pos < doc_sel_start(&app.doc) || pos > doc_sel_end(&app.doc) ||
                    !doc_has_selection(&app.doc))
                    move_to(pos, false, false);
            }
        }
        context_open(m->x, m->y);
        return;
    default:
        return;
    }
}

/* ---------------------------------------------------------- the clock -- */

/* How long until tick() has work to do (UINT64_MAX: nothing waits). */
static uint64_t next_timeout(uint64_t now)
{
    uint64_t wait = UINT64_MAX;
#define SOONER(at) do { uint64_t at_ = (at); uint64_t w_ = at_ > now ? at_ - now : 0; \
                        if (w_ < wait) wait = w_; } while (0)
    if (mouse.drag == DRAG_TEXT && pointer_outside_text())
        SOONER(mouse.next_scroll);
    if (mouse.drag == DRAG_REPEAT)
        SOONER(mouse.next_repeat);
    if (app.doc.widest_stale)
        SOONER(last_input_ms + IDLE_MS);
    if (recovery_job.active)
        SOONER(now);
    else if (recovery_file[0] != '\0' && !recovery_paused && doc_modified(&app.doc) &&
             !app.doc.read_only &&
             !(recovery_exists && recovery_generation == app.doc.generation))
        SOONER(recovery_last_ms == 0 ? last_input_ms + RECOVERY_IDLE_MS
               : (last_input_ms + RECOVERY_IDLE_MS > recovery_last_ms + RECOVERY_EVERY_MS
                      ? last_input_ms + RECOVERY_IDLE_MS
                      : recovery_last_ms + RECOVERY_EVERY_MS));
    else if (!doc_modified(&app.doc) && recovery_exists)
        SOONER(now);
    if ((app.doc.disk.known || app.doc.disk.gone) && app.window_active)
        SOONER(next_disk_check);
#undef SOONER
    return wait;
}

/* Timed work: auto-scrolling, repeating scroll bar parts, and while the
 * person pauses: the widest-line count, the recovery file, the disk check. */
static void tick(uint64_t now)
{
    struct view *v = &app.view;
    if (mouse.drag == DRAG_TEXT && now >= mouse.next_scroll && pointer_outside_text()) {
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
        if (scrollbar_hit(mouse.bar, mouse.x, mouse.y) == mouse.part)
            scroll_step(mouse.bar, mouse.part);
        mouse.next_repeat = now + REPEAT_EVERY_MS;
    }
    if (app.doc.widest_stale && now >= last_input_ms + IDLE_MS)
        doc_recount_widest_step(&app.doc, WIDEST_SLICE);    /* refresh() fixes the bar */
    recovery_tick(now);
    if ((app.doc.disk.known || app.doc.disk.gone) && app.window_active &&
        now >= next_disk_check) {
        next_disk_check = now + DISK_CHECK_MS;
        check_disk();
    }
}

/* One kui timer, armed for whatever is due first (re-armed after every
 * message: the state may have changed what waits). */
static int      tick_timer;
static uint64_t tick_at;                /* when it fires (0: not running) */

static void arm_timer(void)
{
    if (app.kui == NULL)
        return;
    uint64_t now = app_now();
    uint64_t wait = next_timeout(now);
    if (wait == UINT64_MAX) {
        if (tick_timer > 0)
            kui_timer_stop(app.kui, tick_timer);
        tick_timer = 0;
        tick_at = 0;
        return;
    }
    if (wait > 24u * 3600 * 1000)
        wait = 24u * 3600 * 1000;
    if (wait == 0)
        wait = 1;                       /* (kui's shortest: next turn) */
    if (tick_timer > 0 && tick_at == now + wait)
        return;                         /* already set for that */
    if (tick_timer > 0)
        kui_timer_stop(app.kui, tick_timer);
    int id = kui_timer_start(app.kui, MSG_TICK, (uint32_t)wait, false);
    tick_timer = id > 0 ? id : 0;
    tick_at = id > 0 ? now + wait : 0;
}

/* -------------------------------------------------------------- focus -- */

/* Give the keys to what wants them (a field that just appeared is laid
 * out a frame later: tried again a millisecond on). */
static void apply_focus(void)
{
    if (app.want_focus == FOCUS_NONE || app.kui == NULL)
        return;
    kui_ui *ui = kui_app_ui(app.kui);
    kui_id id = app.want_focus == FOCUS_TEXT   ? ui_editor_id()
              : app.want_focus == FOCUS_FIND   ? ui_find_field_id()
              : app.want_focus == FOCUS_WITH   ? ui_with_field_id()
              : app.want_focus == FOCUS_FONT   ? ui_font_ok_id()
              : app.dialog.kind == DIALOG_PROMPT ? ui_dialog_field_id()
                                                 : ui_dialog_button_id(app.dialog.focus);
    int r = kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    if (r == -ENOENT && app.focus_tries++ < FOCUS_TRIES) {
        if (kui_timer_start(app.kui, MSG_FOCUS, 1, false) > 0)
            return;
    }
    /* A field's text all selected, so typing replaces it. */
    if (r == 0 && app.select_field && (app.want_focus == FOCUS_FIND ||
                                       app.want_focus == FOCUS_DIALOG))
        (void)kui_text_select(ui, id, 0, SIZE_MAX);
    app.want_focus = FOCUS_NONE;
    app.select_field = false;
    app.focus_tries = 0;
}

/* ------------------------------------------- the chooser's answers -- */

/* Load the file the chooser handed over for Open (`handle`, closed here). */
static void open_chosen(int handle, const char *path)
{
    char detail[400];
    int tab = (int)app.doc.tab_width;
    int err = doc_load_handle(&app.doc, handle, path, detail, sizeof detail);
    handle_close(handle);
    if (err < 0) {
        notice(ICON_ERROR, "Open", detail);
        return;
    }
    recovery_forget();
    doc_set_tab_width(&app.doc, (size_t)tab);
    reset_view();
    remember_file(app.doc.path);
    if (detail[0] != '\0')
        notice(app.doc.read_only ? ICON_WARNING : ICON_INFO, "Open", detail);
}

/* The chooser answered (ask_chooser): KUI_WHAT_CHOSEN. */
static void chosen(const struct kui_msg *m)
{
    int handle = m->value >= 0 && m->value <= INT32_MAX ? (int)m->value : -1;
    int status = m->value < 0 ? (int)m->value : 0;
    if (choose_request == 0 || (uint64_t)m->last != choose_request) {
        if (handle >= 0 && !app.scene)
            handle_close(handle);       /* not ours to keep */
        return;
    }
    const char *what = choose_mode == WM_CHOOSE_SAVE ? "Save as" : "Open";
    char path[FILE_PATH_MAX];
    if (status == 0 && (m->text == NULL || m->text_len == 0 || m->text_len >= sizeof path ||
                        memchr(m->text, '\0', m->text_len) != NULL)) {
        status = -ENAMETOOLONG;         /* (the desktop's path: never so) */
        if (handle >= 0)
            handle_close(handle);
        handle = -1;
    }
    if (status != 0) {
        choose_request = 0;
        pending = ACTION_NONE;
        if (status != -ECANCELED) {
            char text[200];
            snprintf(text, sizeof text, "The file chooser failed: %s", np_error_text(status));
            notice(ICON_ERROR, what, text);
        }
        return;
    }
    memcpy(path, m->text, m->text_len);
    path[m->text_len] = '\0';
    char detail[400];
    if (choose_mode == WM_CHOOSE_OPEN) {
        choose_request = 0;
        /* Typed into (or replaced) while the chooser was up: the person
         * is asked about those changes first (audit 18; the question
         * asked before the chooser was about what was there then). */
        bool changed_since = choose_identity != doc_identity ||
                             choose_generation != app.doc.generation ||
                             (!choose_modified && doc_modified(&app.doc));
        if (doc_modified(&app.doc) && changed_since) {
            if (chosen_handle >= 0)
                handle_close(chosen_handle);
            chosen_handle = handle;
            strlcpy(chosen_path, path, sizeof chosen_path);
            request(ACTION_OPEN_CHOSEN);
            return;
        }
        open_chosen(handle, path);
        return;
    }
    /* Save: the whole text into the file we were given, closed (it can't
     * be put in place while open), then "commit" - or "drop" if writing
     * failed, so the old file stays as it was. */
    strlcpy(saving_path, path, sizeof saving_path);
    saving_identity = doc_identity;
    saving_error = doc_write_contents(&app.doc, handle);
    handle_close(handle);
    if (saving_error == 0)
        doc_mark_written(&app.doc);
    int err = 0;
    if (app.scene)
        snprintf(app.scene_log, sizeof app.scene_log, "save finish %s",
                 saving_error == 0 ? "commit" : "drop");
    else
        err = kui_save_finish(app.kui, choose_request, saving_error == 0);
    if (err < 0) {
        choose_request = 0;
        snprintf(detail, sizeof detail, "Notepad can't save %s. %s The file was not changed.",
                 path_base_name(saving_path), np_error_text(err));
        save_failed(err, detail);
        return;
    }
    set_status("Saving...", false);
}

/* The chosen file was put in place (or not): KUI_WHAT_SAVED. */
static void saved(const struct kui_msg *m)
{
    if (choose_request == 0 || (uint64_t)m->last != choose_request ||
        choose_mode != WM_CHOOSE_SAVE)
        return;
    choose_request = 0;
    int err = saving_error < 0 ? saving_error : m->value < 0 ? (int)m->value : 0;
    if (err < 0) {
        char detail[400];
        if (err == -EILSEQ && saving_error == -EILSEQ) {
            char where[160];
            doc_encode_problem(&app.doc, where, sizeof where);
            snprintf(detail, sizeof detail, "Notepad can't save %s as %s: %s. Choose another "
                     "encoding in the Format menu (UTF-8 holds everything). The file was not "
                     "changed.", path_base_name(saving_path), encoding_name(app.doc.encoding),
                     where);
        } else {
            snprintf(detail, sizeof detail, "Notepad can't save %s. %s The file was not "
                     "changed.", path_base_name(saving_path), np_error_text(err));
        }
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
    /* Typed while the chooser's file was put in place: what was saved is
     * not all of it, so New, Open or Exit asks again (audit 18; Paint's
     * M1 twin) instead of dropping the newer text. */
    if (next != ACTION_NONE && doc_modified(&app.doc))
        request(next);
    else
        perform(next);
}

/* ------------------------------------------------------ the messages -- */

/* Keys no element took (kui_app_def.keys_msg): in a dialog, a button's
 * first letter presses it and Left/Right move between the buttons; in
 * the find bar, Esc closes it and Alt+C/W/R toggle its options. */
/* Is m for the dialog open now, from someone allowed to answer it? Each
 * dialog is a new layer (its generation in its ids), so a message queued
 * for an older one - its element gone - can't answer this one (an old
 * "Save" pressing a newer question's Save); and a person-only question
 * takes no agent's answer, whatever kui let through. */
static bool dialog_message_ok(const struct kui_msg *m, kui_id expected)
{
    if (app.dialog.kind == DIALOG_NONE || m->element != expected)
        return false;
    return !(app.dialog.person_only && m->source == KUI_SOURCE_AGENT);
}

static void on_keys(const struct kui_msg *m)
{
    kui_ui *ui = app.kui != NULL ? kui_app_ui(app.kui) : NULL;
    struct dialog *d = &app.dialog;
    if (app.font.open) {                /* Enter: OK (Esc is kui's: Cancel) */
        if (m->what == KUI_WHAT_KEY && m->last == 0 && m->value == KUI_KEY_ENTER)
            font_apply();
        return;
    }
    if (d->kind == DIALOG_MESSAGE) {
        if (m->what == KUI_WHAT_TEXT && m->text != NULL && m->text_len == 1) {
            uint32_t c = (uint32_t)m->text[0] | 0x20;
            for (int i = 0; i < d->button_count; i++)
                if (c >= 'a' && c <= 'z' && ((uint32_t)d->buttons[i][0] | 0x20) == c) {
                    dialog_answer(i);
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
        return;
    }
    if (d->kind != DIALOG_NONE || !app.find.open || m->what != KUI_WHAT_KEY)
        return;
    if (m->value == KUI_KEY_ESCAPE && m->last == 0) {
        find_close();
        return;
    }
    if (m->last == KUI_MOD_ALT) {
        if (m->value == 'c')
            toggle_find_option(TOGGLE_CASE);
        else if (m->value == 'w')
            toggle_find_option(TOGGLE_WORD);
        else if (m->value == 'r')
            toggle_find_option(TOGGLE_WRAP);
    }
}

static void on_find_field(const struct kui_msg *m, bool with)
{
    if (m->value == KUI_EDIT_SUBMIT) {
        bool shift = (m->modifiers & KUI_MOD_SHIFT) != 0;
        if (with)
            (m->modifiers & KUI_MOD_CTRL) ? replace_all(m) : replace_one(m);
        else
            find_from(shift ? doc_sel_start(&app.doc) : doc_sel_end(&app.doc), shift, false);
        return;
    }
    if (with)
        with_typed(m);
    else
        find_typed(m);
}

static void ended_from_outside(void);
static void terminate_test_ready(void);

void notepad_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    app.kui = a;
    if (m->source == KUI_SOURCE_PERSON && m->msg != MSG_TICK && m->msg != MSG_FOCUS)
        last_input_ms = app_now();
    switch (m->msg) {
    case MSG_CLOSE:
        /* the window's X (or Alt+F4): as File > Exit. A simple dialog (a
         * notice, Go to line) is closed first, as Windows does; a question
         * about the person's work stays and comes first (as before kui) */
        if (app.dialog.kind != DIALOG_NONE && !app.dialog.person_only)
            dialog_answer(app.dialog.cancel);
        app.font.open = false;          /* (a choice not made: as Cancel) */
        if (app.dialog.kind == DIALOG_NONE)
            request(ACTION_EXIT);
        break;
    case MSG_KEYS:
        on_keys(m);
        break;
    case MSG_CHOICES: {
        uint32_t scale = kui_scale(kui_app_ui(a));
        if (scale != app.scale) {
            app.scale = scale;
            apply_font();
        }
        view_damage_all(&app.view);         /* (the theme's colours too) */
        break;
    }
    case MSG_SHOWN:
        app.window_active = m->value != 0;
        if (app.window_active)
            next_disk_check = 0;            /* back from another program: look */
        else
            pointer_up(-1, -1);
        view_damage(&app.view, app.view.text);
        break;
    case MSG_EDITOR:
        on_editor(m);
        break;
    case MSG_MENU_TITLE: {
        /* a title: which one by its id; .value 1 opens it, 0 closes it */
        int which = -1;
        for (int i = 0; i < MENU_COUNT; i++)
            if (m->element == ui_menu_title_id(i))
                which = i;
        if (which >= 0)
            menu_open(m->value != 0 ? which : -1);
        app.context_open = false;
        break;
    }
    case MSG_MENU_CLOSE:
        menu_open(-1);
        app.context_open = false;
        break;
    case MSG_COMMAND:
        menu_open(-1);
        app.context_open = false;
        if (m->value > CMD_NONE && m->value < CMD_COUNT)
            execute((enum command)m->value, m);
        break;
    case MSG_FIND_TEXT:
        on_find_field(m, false);
        break;
    case MSG_WITH_TEXT:
        on_find_field(m, true);
        break;
    case MSG_FIND_CASE:     toggle_find_option(TOGGLE_CASE); break;
    case MSG_FIND_WORD:     toggle_find_option(TOGGLE_WORD); break;
    case MSG_FIND_WRAP:     toggle_find_option(TOGGLE_WRAP); break;
    case MSG_FIND_PREVIOUS: find_from(doc_sel_start(&app.doc), true, false); break;
    case MSG_FIND_NEXT:     find_from(doc_sel_end(&app.doc), false, false); break;
    case MSG_FIND_CLOSE:    find_close(); break;
    case MSG_REPLACE_ONE:   replace_one(m); break;
    case MSG_REPLACE_ALL:   replace_all(m); break;
    case MSG_FONT:                      /* Esc, or the layer's close */
        if (app.font.open && m->element == ui_font_dialog_id() && m->what == KUI_WHAT_CLOSE) {
            app.font.open = false;
            app.want_focus = FOCUS_TEXT;
        }
        break;
    case MSG_FONT_SIZE:
        /* which size by the segment's id (a segment's .value is 1): only
         * the sizes the font pack has are there to be pressed */
        for (int i = 0; app.font.open && i < ZOOM_STEPS; i++)
            if (m->element == ui_font_size_id(zoom_sizes[i]))
                app.font.size = zoom_sizes[i];
        break;
    case MSG_FONT_WRAP:
        if (app.font.open && m->element == ui_font_wrap_id())
            app.font.wrap = m->value != 0;
        break;
    case MSG_FONT_OK:
        if (app.font.open && m->element == ui_font_ok_id())
            font_apply();
        break;
    case MSG_FONT_CANCEL:
        if (app.font.open) {
            app.font.open = false;
            app.want_focus = FOCUS_TEXT;
        }
        break;
    case MSG_DIALOG:
        /* Esc, or the layer's close: the dialog's Cancel */
        if (dialog_message_ok(m, ui_dialog_id()) && m->what == KUI_WHAT_CLOSE)
            dialog_answer(app.dialog.cancel);
        break;
    case MSG_DIALOG_BUTTON:
        if (m->value >= 0 && m->value < app.dialog.button_count &&
            dialog_message_ok(m, ui_dialog_button_id((int)m->value)))
            dialog_answer((int)m->value);
        break;
    case MSG_DIALOG_FIELD:
        if (app.dialog.kind != DIALOG_PROMPT || !dialog_message_ok(m, ui_dialog_field_id()))
            break;
        if (m->value == KUI_EDIT_SUBMIT) {
            dialog_answer(app.dialog.focus);
        } else {
            size_t n = m->text != NULL ? m->text_len : 0;
            if (n >= sizeof app.dialog.field)
                n = sizeof app.dialog.field - 1;
            if (n > 0)
                memcpy(app.dialog.field, m->text, n);
            app.dialog.field[n] = '\0';
            app.dialog.error[0] = '\0';     /* typing makes the old error moot */
        }
        break;
    case MSG_CHOOSER:
        if (m->what == KUI_WHAT_CHOSEN)
            chosen(m);
        else if (m->what == KUI_WHAT_SAVED)
            saved(m);
        break;
    case MSG_TICK:
        if (m->value == tick_timer) {
            tick_timer = 0;
            tick_at = 0;
        }
        tick(app_now());
        break;
    case MSG_FOCUS:
        break;                              /* apply_focus, below */
    case MSG_TERMINATE:
        if (m->what == KUI_WHAT_TERMINATE && m->source == KUI_SOURCE_PROGRAM)
            ended_from_outside();           /* kui ends the app after this */
        break;
    case MSG_TEST_READY:
        if (m->source == KUI_SOURCE_PROGRAM)
            terminate_test_ready();
        break;
    default:
        break;
    }
    /* An Open answer kept for "Save changes?" that nothing waits for any
     * more (Cancel, another action): its file is let go. */
    if (chosen_handle >= 0 && pending != ACTION_OPEN_CHOSEN) {
        handle_close(chosen_handle);
        chosen_handle = -1;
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
    app.scale = kui_scale(ui);
    apply_font();
    /* --selftest terminate: the kernel test may send SIGTERM once the
     * loop runs - which a timer's message proves */
    if (terminate_test_dir[0] != '\0' && kui_timer_start(a, MSG_TEST_READY, 100, false) <= 0)
        return -EIO;
    /* kui 1.15: ended from outside, the text is kept (audit 18 H1) */
    return kui_on_terminate(a, MSG_TERMINATE);
}

struct kui_app_def notepad_app_def(int32_t width, int32_t height)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "Notepad", .icon = "notepad",
        .width = width, .height = height, .resizable = true, .state = &app,
        .view = notepad_view, .update = notepad_update, .close_msg = MSG_CLOSE,
        .keys_msg = MSG_KEYS, .choices_msg = MSG_CHOICES, .shown_msg = MSG_SHOWN,
        .setup = setup,
    };
}

/* --------------------------------------------------- the desktop gone -- */

/*
 * The desktop (or the screen) went away, or the program is asked to end
 * (the shutdown, Task Manager's End: SIGTERM), and nothing can be asked
 * any more. Unsaved text is not thrown away: it goes into the recovery
 * file - the next Notepad offers it back - at once and whole (the
 * shutdown kills a program still running about 5 s after asking), and
 * the console and the log say so. `why` starts the sentence.
 */
static bool rescued;                    /* done: main doesn't do it again */

static void rescue_unsaved(const char *why)
{
    rescued = true;
    if (!doc_modified(&app.doc) || app.doc.read_only) {
        recovery_forget();              /* nothing unsaved: none left behind */
        return;
    }
    if (recovery_job.active)
        recovery_job_cancel(&recovery_job);
    int err = recovery_file[0] != '\0' ? recovery_write(&app.doc, recovery_file) : -ENOENT;
    if (err == 0) {
        recovery_exists = true;
        recovery_generation = app.doc.generation;
        printf("notepad: %s; your unsaved text was kept in %s and will be offered back the "
               "next time Notepad starts\n", why, recovery_file);
        (void)program_log(LOG_INFO, "notepad: %s; the unsaved text was kept in %s", why,
                          recovery_file);
        return;
    }
    (void)program_log(LOG_PROBLEM, "notepad: %s; the recovery file %s can't be written (%s)",
                      why, recovery_file, error_name(-err));
    /* No room there: /tmp, as a plain file. */
    char path[FILE_PATH_MAX], detail[400];
    snprintf(path, sizeof path, "/tmp/notepad-recovered-%ld.txt", (long)getpid());
    if (doc_save(&app.doc, path, detail, sizeof detail) == 0) {
        printf("notepad: %s; your unsaved text was saved to %s\n", why, path);
        (void)program_log(LOG_PROBLEM, "notepad: the unsaved text was saved to %s", path);
    } else {
        printf("notepad: %s and the unsaved text could not be saved: %s\n", why, detail);
        (void)program_log(LOG_PROBLEM, "notepad: the unsaved text could not be saved: %s",
                          detail);
    }
}

/* kui 1.15 (audit 18 H1): the program is asked to end - the system shuts
 * down or restarts, or the person chose End in Task Manager. No question
 * can be answered now: the text is kept for recovery, then kui ends the
 * app. (The shutdown's "X has unsaved changes" prompt is the desktop's
 * own step: audit 15 r3 F2.) */
static void ended_from_outside(void)
{
    dialog_close();
    rescue_unsaved("Notepad was ended from outside (shut down, restart or End task)");
    if (terminate_test_dir[0] != '\0') {
        /* --selftest terminate: say what was done, for the kernel test */
        char done[FILE_PATH_MAX + 16];
        snprintf(done, sizeof done, "%s/terminated", terminate_test_dir);
        int h = file_open(done, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        if (h >= 0)
            handle_close(h);
    }
}

/* ------------------------------------------------------------ the state -- */

/* Notepad's state before a window: from the settings (prefs NULL: the
 * defaults). */
static void init_state(void)
{
    app.menu_open = -1;
    app.status_bar = settings_get_bool(prefs, "view", "status_bar", true);
    /* the font's own size and the zoom's: read as hostile data, clamped,
     * then to the sizes the font pack has */
    app.font_size = fonts_nearest_size((int32_t)settings_get_int_in(prefs, "font", "size",
                                                                    ZOOM_DEFAULT_SIZE, 8, 72));
    app.text_size = (int32_t)settings_get_int_in(prefs, "view", "font_size", app.font_size,
                                                 8, 72);
    app.auto_indent = settings_get_bool(prefs, "edit", "auto_indent", true);
    app.insert_spaces = settings_get_bool(prefs, "edit", "insert_spaces", false);
    app.find.match_case = settings_get_bool(prefs, "find", "match_case", false);
    app.find.whole_word = settings_get_bool(prefs, "find", "whole_word", false);
    app.find.wrap = settings_get_bool(prefs, "find", "wrap", true);
    app.scale = 100;
    app.window_active = true;
    doc_init(&app.doc);
    doc_set_tab_width(&app.doc, tab_width_setting());
    app.view.doc = &app.doc;
    app.view.wrap = settings_get_bool(prefs, "view", "word_wrap", false);
    app.text_size = fonts_set_text_size(app.text_size, app.scale);
}

/* ---------------------------------------------------- the golden pictures -- */

/*
 * THE SCENES: Notepad headless (kui_app_create, no window), with a
 * made-up document, for the golden pictures (selftest.c hashes them;
 * `--golden-out` saves them) and the window's self-test, which drives
 * the same app with keys, clicks and agents' actions. Nothing comes from
 * the machine: no settings, no clipboard of the person's (a scene has
 * its own), no full-screen title, a clock that moves only when told.
 */
static const char scene_text[] =
    "Shopping list\n"
    "\tbread, butter and two kinds of cheese\n"
    "\tcoffee (the dark roast), tea\n"
    "\n"
    "Notes from the meeting:\n"
    "- the release moves to Friday; the caf\xC3\xA9 booking stays\n"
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

const char *notepad_scene_text(size_t *length)
{
    *length = sizeof scene_text - 1;
    return scene_text;
}

/* Everything back to nothing (a scene's start and end). */
static void scene_reset(void)
{
    doc_free(&app.doc);
    free(scene_clip);
    scene_clip = NULL;
    scene_clip_length = 0;
    memset(&app, 0, sizeof app);
    memset(&mouse, 0, sizeof mouse);
    pending = ACTION_NONE;
    quitting = false;
    title_shown[0] = '\0';
    recent_count = 0;
    choose_request = 0;
    tick_timer = 0;
    tick_at = 0;
    last_input_ms = 0;
    next_disk_check = 0;
    recovery_exists = false;
    recovery_last_ms = 0;
    recovery_file[0] = '\0';
    recovery_paused = false;
    rescued = false;
    if (chosen_handle >= 0)
        handle_close(chosen_handle);
    chosen_handle = -1;
    choose_identity = 0;
    choose_generation = 0;
    choose_modified = false;
}

void notepad_scene_step(kui_app *a, uint64_t now)
{
    if (now > app.scene_now)
        app.scene_now = now;
    struct kui_event none = { .size = sizeof none, .time_ms = app.scene_now };
    kui_app_tick(a, app.scene_now);
    kui_app_event(a, &none);
    kui_app_frame(a, WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
}

/* Describe the window again for state a scene set from outside. */
void notepad_scene_poke(kui_app *a)
{
    struct kui_msg m = { .size = sizeof m, .msg = MSG_FOCUS, .source = KUI_SOURCE_PROGRAM };
    kui_app_deliver(a, &m);
    notepad_scene_step(a, app.scene_now);
}

int notepad_scene_open(kui_app **out, const char *text, size_t length, const char *path)
{
    *out = NULL;
    scene_reset();
    app.scene = true;
    app.scene_now = 1000;
    init_state();
    if (length > 0) {
        int err = doc_type(&app.doc, text, length);
        if (err < 0) {
            scene_reset();
            return err;
        }
        doc_clear_undo(&app.doc);
    }
    if (path != NULL)
        strlcpy(app.doc.path, path, sizeof app.doc.path);
    doc_mark_saved(&app.doc);
    doc_move(&app.doc, 0, false, false);
    struct kui_app_def def = notepad_app_def(WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
    int r = kui_app_create(&def, out);
    if (r < 0) {
        *out = NULL;
        scene_reset();
        return r;
    }
    r = kui_app_frame(*out, WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
    if (r < 0) {
        notepad_scene_close(*out);
        *out = NULL;
        return r;
    }
    notepad_scene_step(*out, app.scene_now);
    return 0;
}

void notepad_scene_recovery_file(const char *file)
{
    strlcpy(recovery_file, file, sizeof recovery_file);
}

void notepad_scene_close(kui_app *a)
{
    if (a != NULL)
        kui_app_destroy(a);
    scene_reset();
}

int notepad_scene(int which, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    if (which < 0 || which >= NOTEPAD_SCENE_COUNT)
        return -EINVAL;
    int alloc = gfx_surface_alloc(out, WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
    if (alloc < 0) {
        memset(out, 0, sizeof *out);
        return alloc;
    }
    bool wrap = which == NOTEPAD_SCENE_WRAP;
    const char *text = wrap ? scene_wrap_text : scene_text;
    size_t length = wrap ? sizeof scene_wrap_text - 1 : sizeof scene_text - 1;
    kui_app *a = NULL;
    int r = notepad_scene_open(&a, text, length, wrap ? "/home/kovi/wrap.txt"
                                                      : "/home/kovi/notes.txt");
    if (r < 0) {
        gfx_surface_free(out);
        return r;
    }
    kui_ui *ui = kui_app_ui(a);
    struct document *doc = &app.doc;
    switch (which) {
    case NOTEPAD_SCENE_TEXT:
        /* "coffee ... tea" and the start of the next lines selected */
        doc_select(doc, tb_line_start(&doc->text, 2) + 1, tb_line_start(&doc->text, 5) + 6);
        break;
    case NOTEPAD_SCENE_MENU:
        remember_file("/home/kovi/todo.txt");
        remember_file("/home/kovi/notes.txt");
        doc_move(doc, tb_line_start(&doc->text, 1) + 1, false, false);
        menu_open(0);
        break;
    case NOTEPAD_SCENE_FIND:
        find_open(true);
        set_find_text("the", 3);
        memcpy(app.find.with, "a", 2);
        app.find.with_length = 1;
        (void)find_from(0, false, true);
        break;
    case NOTEPAD_SCENE_SAVE:
        doc_move(doc, length, false, false);
        app.doc.save_point_lost = true;     /* modified */
        request(ACTION_EXIT);
        break;
    case NOTEPAD_SCENE_WRAP:
        view_set_wrap(&app.view, doc, true);
        doc_move(doc, 120, false, false);
        break;
    case NOTEPAD_SCENE_CONTEXT:
        doc_select(doc, tb_line_start(&doc->text, 4), tb_line_start(&doc->text, 4) + 5);
        context_at_caret();
        break;
    case NOTEPAD_SCENE_GO_TO:
        doc_move(doc, tb_line_start(&doc->text, 6), false, false);
        execute(CMD_GO_TO, NULL);
        break;
    case NOTEPAD_SCENE_FONT:            /* Format > Font, 16 chosen */
        execute(CMD_FONT, NULL);
        app.font.size = 16;
        break;
    default:
        break;
    }
    if (which != NOTEPAD_SCENE_WRAP)
        view_reveal_caret(&app.view, doc);
    notepad_scene_poke(a);
    notepad_scene_step(a, app.scene_now + 1);
    notepad_scene_step(a, app.scene_now + 1);
    kui_paint(ui, out, true);
    notepad_scene_close(a);
    return 0;
}

/* -------------------------------------------------------- notepad --json -- */

/*
 * `notepad --json`: what Notepad keeps, for a program or an agent to read
 * without a window (docs/AI.md 3.1: honest machine-readable state). The
 * format is "kovalen.notepad/1": the settings in force, the recent files,
 * and the unsaved texts that Notepads which ended without saving left
 * behind (recovery files: which document, how many bytes, when) - read
 * only, nothing is changed or opened. Strings are escaped as JSON wants;
 * a byte that isn't UTF-8 becomes U+FFFD, so the output is always valid.
 */
struct json {
    char  *out;
    size_t size, used;
    bool   full;                        /* it didn't fit: refused whole */
};

static void json_raw(struct json *j, const char *text, size_t n)
{
    if (j->full || n >= j->size - j->used) {
        j->full = true;
        return;
    }
    memcpy(j->out + j->used, text, n);
    j->used += n;
    j->out[j->used] = '\0';
}

static void json_text(struct json *j, const char *text)
{
    json_raw(j, text, strlen(text));
}

static void json_string(struct json *j, const char *text, size_t n)
{
    json_raw(j, "\"", 1);
    size_t i = 0;
    while (i < n && !j->full) {
        uint8_t c = (uint8_t)text[i];
        char esc[8];
        if (c == '"' || c == '\\') {
            esc[0] = '\\';
            esc[1] = (char)c;
            json_raw(j, esc, 2);
            i++;
        } else if (c < 0x20 || c == 0x7F) {
            snprintf(esc, sizeof esc, "\\u%04x", c);
            json_raw(j, esc, 6);
            i++;
        } else if (c < 0x80) {
            json_raw(j, (const char *)&text[i], 1);
            i++;
        } else {
            size_t size;
            uint32_t cp = utf8_decode(text + i, n - i, &size);
            if (cp == 0xFFFD && !(size == 3 && c == 0xEF))
                json_raw(j, "\xEF\xBF\xBD", 3);
            else
                json_raw(j, text + i, size);
            i += size;
        }
    }
    json_raw(j, "\"", 1);
}

int notepad_json(char *out, size_t size)
{
    if (out == NULL || size < 2)
        return -EINVAL;
    struct json j = { .out = out, .size = size };
    out[0] = '\0';
    char number[64];
    json_text(&j, "{\"format\":\"kovalen.notepad/1\",\"settings\":{");
    snprintf(number, sizeof number, "\"font\":{\"family\":\"mono\",\"style\":\"regular\",");
    json_text(&j, number);
    snprintf(number, sizeof number, "\"size\":%d},",
             (int)fonts_nearest_size((int32_t)settings_get_int_in(prefs, "font", "size",
                                                                  ZOOM_DEFAULT_SIZE, 8, 72)));
    json_text(&j, number);
    snprintf(number, sizeof number, "\"font_size\":%ld,\"tab_width\":%ld,",
             (long)settings_get_int_in(prefs, "view", "font_size", ZOOM_DEFAULT_SIZE, 8, 72),
             (long)tab_width_setting());
    json_text(&j, number);
    static const struct { const char *section, *key; bool fallback; } flags[] = {
        { "view", "word_wrap", false },    { "view", "status_bar", true },
        { "edit", "auto_indent", true },   { "edit", "insert_spaces", false },
        { "find", "match_case", false },   { "find", "whole_word", false },
        { "find", "wrap", true },
    };
    for (size_t i = 0; i < sizeof flags / sizeof flags[0]; i++) {
        snprintf(number, sizeof number, "%s\"%s\":%s", i > 0 ? "," : "", flags[i].key,
                 settings_get_bool(prefs, flags[i].section, flags[i].key, flags[i].fallback)
                     ? "true" : "false");
        json_text(&j, number);
    }
    json_text(&j, "},\"recent\":[");
    for (size_t i = 0; i < recent_count; i++) {
        if (i > 0)
            json_text(&j, ",");
        json_string(&j, recent[i], strlen(recent[i]));
    }
    json_text(&j, "],\"unsaved\":[");
    static struct recovery_info found[RECOVERY_MAX];
    size_t n = recovery_find(found, RECOVERY_MAX);
    for (size_t i = 0; i < n; i++) {
        json_text(&j, i > 0 ? ",{\"document\":" : "{\"document\":");
        if (found[i].path[0] != '\0')
            json_string(&j, found[i].path, strnlen(found[i].path, sizeof found[i].path));
        else
            json_text(&j, "null");
        snprintf(number, sizeof number, ",\"bytes\":%lu,\"saved\":%ld}",
                 (unsigned long)found[i].length, (long)found[i].saved);
        json_text(&j, number);
    }
    json_text(&j, "]}");
    if (j.full) {
        out[0] = '\0';
        return -E2BIG;
    }
    return (int)j.used;
}

/* -------------------------------------------------------------- start -- */

static int usage(void)
{
    printf("usage: notepad [FILE[:LINE]]   edit a text file (a new one if FILE doesn't exist)\n"
           "       notepad --json          the settings, the recent files and unsaved\n"
           "                               texts left behind, as JSON (kovalen.notepad/1)\n"
           "       notepad --selftest [--golden-out DIR]\n"
           "                               test the editor and its window and exit (0 =\n"
           "                               passed); with --golden-out, save its pictures\n"
           "                               in DIR\n");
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


/*
 * `notepad --selftest terminate DIR` (src/proc/notepad_test.c; audit 18
 * H1): the real window with typed, unsaved text, its recovery files in
 * DIR and none written on the way (recovery_paused). Once kui_run's loop
 * runs it writes DIR/ready; the kernel test sends SIGTERM. The text must
 * then be in a recovery file in DIR, written as the program ended
 * (ended_from_outside also writes DIR/terminated), and the exit code 0 -
 * before kui 1.15 SIGTERM ended Notepad at once, the text lost.
 */
#define TERMINATE_TEST_TEXT "Typed just before the shutdown, never saved.\n"

static void terminate_test_ready(void)
{
    if (terminate_test_dir[0] == '\0')
        return;
    char ready[FILE_PATH_MAX + 16];
    snprintf(ready, sizeof ready, "%s/ready", terminate_test_dir);
    int h = file_open(ready, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h >= 0)
        handle_close(h);
}

static int terminate_test(const char *dir)
{
    if (strlen(dir) + 16 >= sizeof terminate_test_dir)
        return 2;
    strlcpy(terminate_test_dir, dir, sizeof terminate_test_dir);
    recovery_dir = terminate_test_dir;
    recovery_paused = true;
    init_state();                       /* the defaults: prefs stays NULL */
    recovery_own_path(recovery_file, sizeof recovery_file);
    if (doc_type(&app.doc, TERMINATE_TEST_TEXT, sizeof TERMINATE_TEST_TEXT - 1) != 0)
        return 1;
    last_input_ms = uptime_ms();
    struct kui_app_def def = notepad_app_def(WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
    int r = kui_run_app(&def);
    app.kui = NULL;
    bool ok = r == 0 && rescued && recovery_exists;
    printf("notepad: terminate test %s (kui_run %d, kept %d)\n", ok ? "passed" : "failed",
           r, recovery_exists);
    doc_free(&app.doc);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "save") == 0)
        return notepad_save_only(argv[3], argv[4]);
    if (argc == 4 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "terminate") == 0)
        return terminate_test(argv[3]);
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
    if (argc == 2 && strcmp(argv[1], "--json") == 0) {
        prefs = settings_open("notepad");
        load_recent();
        static char json[64 * 1024];
        int n = notepad_json(json, sizeof json);
        settings_close(prefs);
        if (n < 0) {
            printf("notepad: --json: %s\n", error_name(-n));
            return 1;
        }
        printf("%s\n", json);
        return 0;
    }

    prefs = settings_open("notepad");   /* NULL: the defaults */
    load_recent();
    init_state();
    recovery_own_path(recovery_file, sizeof recovery_file);
    char message[400] = "";
    enum dialog_icon icon = ICON_INFO;
    size_t start_line = 0;
    if (argc == 2)
        open_argument(argv[1], message, sizeof message, &icon, &start_line);
    app.start_line = start_line;        /* (once the editor has its size) */
    if (message[0] != '\0')
        notice(icon, "Notepad", message);
    else
        offer_recovery();               /* text a Notepad that crashed left */
    last_input_ms = uptime_ms();
    next_disk_check = last_input_ms + DISK_CHECK_MS;

    int32_t width = (int32_t)settings_get_int_in(prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 320, 4096);
    int32_t height = (int32_t)settings_get_int_in(prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  200, 4096);
    struct kui_app_def def = notepad_app_def(width, height);
    int r = kui_run_app(&def);
    if (r < 0 && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT)) {
        def = notepad_app_def(WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);   /* too big here */
        r = kui_run_app(&def);
    }
    app.kui = NULL;
    if (r < 0) {
        printf("notepad: can't open the window: %s\n", error_name(-r));
        rescue_unsaved("Notepad's window could not be opened");
    } else if (rescued) {
        /* ended from outside: kept already (ended_from_outside) */
    } else if (!quitting) {
        /* the desktop went: nothing could be asked */
        rescue_unsaved("the window was closed from outside");
    } else {
        recovery_forget();              /* closed on purpose */
        remember_window(app.window_w, app.window_h);
    }
    settings_close(prefs);
    doc_free(&app.doc);
    return r < 0 ? 1 : 0;
}
