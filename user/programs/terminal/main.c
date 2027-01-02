/*
 * main.c - the Terminal window: a Kovalen UI app (app.h; the view is
 * ui.c). This file is its update - what keys, the pointer, the shells'
 * output and the timers do - and its start. See terminal.h for the models.
 *
 *     terminal              a shell in your home folder
 *     terminal /disk/docs   ... starting in that folder
 *     terminal --selftest   check the models and the window (selftest.c;
 *                           --golden-out DIR saves its pictures)
 *     terminal --flood [N]  print N lines fast (bench.c; for measuring)
 *     terminal --bench      measure parsing and drawing (bench.c)
 *
 * KEYS
 *   everything typed goes to the shell of the tab shown (or the program
 *   it runs), except:
 *   Ctrl+Shift+T / Ctrl+Shift+W       new tab / close the tab
 *   Ctrl+Tab, Ctrl+Shift+Tab          next / previous tab (also
 *   Ctrl+Page Down / Page Up)         ... Ctrl+1..9: that tab (9: last)
 *   Ctrl+C                            copy when text is selected, else stop
 *                                     the running program (Windows Terminal)
 *                                     - or, for a program that reads keys
 *                                     raw without signals, the byte 3
 *   Ctrl+Shift+C                      copy
 *   Ctrl+V, Ctrl+Shift+V, Shift+Insert   paste (Ctrl+V: not while a program
 *                                     reads keys raw - an editor gets it;
 *                                     the other two still paste)
 *   Ctrl+Shift+A                      select all
 *   Ctrl+Shift+F                      find (Enter: the match above, Up and
 *                                     Down; Esc closes)
 *   Ctrl+= / Ctrl+- / Ctrl+0          bigger / smaller / default text
 *   Ctrl+,                            preferences
 *   Menu key, Shift+F10               the menu
 *   Shift+Page Up / Down              scroll back / forward by a page
 *   Shift+Home / End                  to the oldest line / back to the end
 *   Ctrl+Shift+Up / Down              scroll by a line
 *
 * RAW KEYS: the text area takes the keyboard raw (KUI_RAW_KEYS), so the
 * kernel's key events reach the shell untouched and the terminal's
 * console mode (proc/console_mode.h) decides what they become: arrows and
 * function keys as escape sequences, Enter as '\r' or '\n', Ctrl+C as an
 * interrupt or a byte. The window only needs the mode for Ctrl+V
 * (reads_raw). The shortcuts above are checked first, by the key kui
 * would make of the event (kui_key_of_event), the same way as when the
 * find bar has the keys and kui hands over the keys it didn't use.
 *
 * MOUSE
 *   wheel                             scroll back
 *   drag                              select (past the top or bottom: the
 *                                     text scrolls along)
 *   double-click / triple-click       a word / a line (drag on: more)
 *   Shift+click                       extend the selection to there
 *   right-click                       the menu (or, in Preferences: copy
 *                                     the selection, or paste)
 *   on a tab: click shows it, middle-click or its x closes it, the wheel
 *   goes through them; "+" or a double-click on the strip opens one
 *
 * `exit` (or closing the tab) ends that tab's shell, and its programs are
 * stopped; the window closes with its last tab.
 *
 * KEEPING UP WITH A FLOOD of output: each shell is watched (kui_watch);
 * when it is readable, up to READ_BUDGET bytes are taken, then the frame
 * is drawn and the shell watched again, so keys, scrolling and closing
 * get their turn while a program prints as fast as it can. Only the rows
 * that changed are drawn (ui.c, view.c).
 */
#include "app.h"
#include "clipboard.h"
#include "appconf.h"

#define WHEEL_LINES   3
#define READ_BUDGET   (256 * 1024)  /* shell output taken before a redraw  */
#define READ_CHUNK    (64 * 1024)   /* per read (the kernel gives at most that) */
#define BLINK_MS      530
#define FLASH_MS      150
#define NOTICE_MS     3500
#define AUTOSCROLL_MS 50
#define FIND_EVERY_MS 250           /* re-search while output streams in   */
#define REAP_MS       2000          /* collect Files windows that ended    */
#define DOUBLE_CLICK_MS 400
#define BEEP_FRAMES   (48000 / 12)  /* about 80 ms                         */
#define DEFAULT_COLS  90
#define DEFAULT_ROWS  28
#define PASTE_RETRY_MS 20           /* a paste waiting for room in the
                                       shell's input ring tries again      */

struct app app;

static char start_folder[GRID_PATH_MAX];
static char start_command[GRID_PATH_MAX + 32];   /* typed in at the start */

/* `terminal --app=NAME` (the desktop's menu entry for a command-line
 * app): the command its own app.conf names (`terminal = ...`, appconf.h),
 * read here again rather than taken from whoever started us, so only
 * what the installed app says is ever typed. False if it isn't one. */
static bool installed_app_command(const char *name)
{
    if (!appconf_name_ok(name))
        return false;
    char path[GRID_PATH_MAX];
    snprintf(path, sizeof path, "/InstalledApps/%s/app.conf", name);
    static char text[APPCONF_MAX + 1];
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    long n = file_read(h, text, sizeof text);
    handle_close(h);
    struct appconf conf;
    if (n < 0 || (size_t)n > APPCONF_MAX ||
        appconf_parse(text, (size_t)n, &conf, NULL, 0) < 0 ||
        strcmp(conf.name, name) != 0 || conf.terminal[0] == '\0')
        return false;
    /* kosh starts an installed app by its name (K655), with the very
     * checks a start by its path gets. */
    snprintf(start_command, sizeof start_command, "%s\n", conf.terminal);
    return true;
}

/* ------------------------------------------------------------ timers -- */

/* (Re)start a timer kept in *id: stopped first, so there is one. */
static void timer(int *id, uint32_t msg, uint32_t ms, bool repeat)
{
    if (app.kui == NULL)
        return;
    if (*id > 0)
        kui_timer_stop(app.kui, *id);
    int r = kui_timer_start(app.kui, msg, ms, repeat);
    *id = r > 0 ? r : 0;
}

static void timer_stop(int *id)
{
    if (*id > 0 && app.kui != NULL)
        kui_timer_stop(app.kui, *id);
    *id = 0;
}

/* The cursor shows, and blinks from now (if it blinks). */
static void blink_restart(void)
{
    app.view.cursor_on = true;
    struct tab *t = tabs_active(&app.tabs);
    if (app.focused && app.prefs.cursor_blink && t != NULL && !t->ended && !app.scene)
        timer(&app.blink_timer, MSG_BLINK, BLINK_MS, true);
    else
        timer_stop(&app.blink_timer);
}

static void app_notice(const char *text)
{
    strlcpy(app.notice, text, sizeof app.notice);
    timer(&app.notice_timer, MSG_NOTICE_END, NOTICE_MS, false);
}

/* ----------------------------------------------------------- helpers -- */

/* The grid that fits the text area now (a typical one before it is laid
 * out). */
static void grid_size(int32_t *cols, int32_t *rows)
{
    *cols = DEFAULT_COLS;
    *rows = DEFAULT_ROWS;
    if (app.area_w > 0 && app.area_h > 0) {
        *cols = (app.area_w - 2 * PAD) / app.view.cell_w;
        *rows = (app.area_h - 2 * PAD) / app.view.cell_h;
    }
    if (*cols < 1)
        *cols = 1;
    if (*rows < 1)
        *rows = 1;
}

static void fit_tab(struct tab *t)
{
    int32_t cols, rows;
    grid_size(&cols, &rows);
    if (cols != t->grid.cols || rows != t->grid.rows)
        grid_resize(&t->grid, cols, rows);
}

static void fit_all(void)
{
    for (int i = 0; i < app.tabs.count; i++)
        fit_tab(app.tabs.tabs[i]);
    view_invalidate(&app.view);
}

static uint64_t max_back(const struct tab *t)
{
    return grid_top(&t->grid) - grid_oldest(&t->grid);
}

uint64_t app_view_top(struct tab *t)
{
    if (t->back > max_back(t))
        t->back = max_back(t);
    return grid_top(&t->grid) - t->back;
}

static void scroll_by(struct tab *t, int64_t lines)
{
    if (lines > 0) {                    /* back, into the history */
        t->back += (uint64_t)lines;
        if (t->back > max_back(t))
            t->back = max_back(t);
    } else {
        uint64_t forward = (uint64_t)-lines;
        t->back = t->back > forward ? t->back - forward : 0;
    }
}

/* Show `line` (a find match): scroll so it is a third of the way down. */
static void scroll_to_line(struct tab *t, uint64_t line)
{
    uint64_t top = app_view_top(t);
    if (line >= top && line < top + (uint64_t)t->grid.rows)
        return;
    uint64_t want = line > (uint64_t)t->grid.rows / 3 ? line - (uint64_t)t->grid.rows / 3 : 0;
    if (want < grid_oldest(&t->grid))
        want = grid_oldest(&t->grid);
    t->back = want < grid_top(&t->grid) ? grid_top(&t->grid) - want : 0;
    app_view_top(t);                    /* (clamps) */
}

/* The cell under a point of the text area (clamped to the text).
 * `round`: to the nearest cell edge (where a character selection
 * starts), else the cell the point is in. */
static struct grid_pos cell_at(struct tab *t, int32_t x, int32_t y, bool round)
{
    int32_t dx = x - PAD + (round ? app.view.cell_w / 2 : 0);
    int32_t col = dx < 0 ? 0 : dx / app.view.cell_w;
    int32_t dy = y - PAD;
    int32_t row = dy < 0 ? 0 : dy / app.view.cell_h;
    if (col > t->grid.cols)
        col = t->grid.cols;
    if (!round && col >= t->grid.cols)
        col = t->grid.cols - 1;
    if (row >= t->grid.rows)
        row = t->grid.rows - 1;
    return (struct grid_pos){ app_view_top(t) + (uint64_t)row, col };
}

static void update_title(void)
{
    struct tab *t = tabs_active(&app.tabs);
    /* The program's part is cut so " - Terminal" always fits (audit 17
     * L2): a program can't push the marker out of the taskbar and
     * Alt+Tab. tab_label keeps it valid UTF-8, without controls. */
    static const char suffix[] = " \xE2\x80\x94 Terminal";
    char label[KUI_TITLE_MAX - sizeof suffix + 1], title[KUI_TITLE_MAX];
    if (t == NULL) {
        strlcpy(title, "Terminal", sizeof title);
    } else {
        tab_label(t, label, sizeof label);
        if (strcmp(label, "Terminal") == 0)
            strlcpy(title, "Terminal", sizeof title);
        else
            snprintf(title, sizeof title, "%s%s", label, suffix);
    }
    if (app.kui != NULL && kui_set_title(app.kui, title) < 0)
        kui_set_title(app.kui, "Terminal");     /* a program's odd title */
}

/* Give the keyboard to the text or the find field. One that isn't in the
 * last frame yet (the find bar just opened) gets it once it is laid out:
 * the text area changes size with the bar, and that message does it
 * (on_text). */
static void focus(int what)
{
    if (app.kui == NULL)
        return;
    kui_id id = what == FOCUS_FIND ? ui_find_field_id() : ui_text_id();
    int r = kui_act(kui_app_ui(app.kui), id, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    app.want_focus = r == -ENOENT ? what : -1;
}

/* ------------------------------------------------------------- tabs -- */

static void watch(struct tab *t)
{
    if (app.kui != NULL && t->shell >= 0 && !t->ended)
        kui_watch(app.kui, t->shell, MSG_SHELL);
}

static void paste_question_end(void);

static void tab_destroy(struct tab *t)
{
    if (t == NULL)
        return;
    if (app.paste_tab == t)
        paste_question_end();           /* asked for this tab: it is gone */
    free(t->paste);
    /* Closing the handle hangs up: the shell ends, its programs stop. */
    if (t->shell >= 0) {
        if (app.kui != NULL)
            kui_unwatch(app.kui, t->shell);
        handle_close(t->shell);
    }
    grid_free(&t->grid);
    finder_free(&t->find);
    free(t);
}

static void new_tab(const char *folder)
{
    if (app.tabs.count >= TABS_MAX) {
        char text[80];
        snprintf(text, sizeof text, "A window holds at most %d tabs.", TABS_MAX);
        app_notice(text);
        return;
    }
    struct tab *t = calloc(1, sizeof *t);
    if (t == NULL) {
        app_notice("No memory for another tab.");
        return;
    }
    t->shell = -1;
    finder_init(&t->find);
    int32_t cols, rows;
    grid_size(&cols, &rows);
    if (grid_init(&t->grid, cols, rows, app.prefs.scrollback) < 0) {
        free(t);
        app_notice("No memory for another tab.");
        return;
    }
    t->shell = terminal_open(folder != NULL && folder[0] != '\0' ? folder : NULL);
    if (t->shell < 0) {
        char text[120];
        if (t->shell == -EAGAIN)
            snprintf(text, sizeof text, "Too many terminals are open; close one first.");
        else
            snprintf(text, sizeof text, "The shell could not be started: %s",
                     error_name(t->shell));
        tab_destroy(t);
        if (app.tabs.count == 0) {
            /* The first tab: show why in it rather than nothing. */
            struct tab *shown = calloc(1, sizeof *shown);
            if (shown != NULL && grid_init(&shown->grid, cols, rows, GRID_HISTORY_MIN) == 0) {
                shown->shell = -1;
                shown->ended = true;
                finder_init(&shown->find);
                char line[160];
                snprintf(line, sizeof line, "\x1b[91m%s\x1b[0m", text);
                grid_feed(&shown->grid, line, strlen(line));
                tabs_add(&app.tabs, shown);
            } else {
                free(shown);
            }
        } else {
            app_notice(text);
        }
        return;
    }
    tabs_add(&app.tabs, t);
    watch(t);
    view_invalidate(&app.view);
    update_title();
    blink_restart();
    focus(FOCUS_TEXT);
}

/* A new tab starts where the shown one's shell is. */
static void new_tab_here(void)
{
    struct tab *t = tabs_active(&app.tabs);
    new_tab(t != NULL && t->grid.cwd[0] == '/' ? t->grid.cwd : start_folder);
}

static void close_tab(int index)
{
    struct tab *t = tabs_remove(&app.tabs, index);
    if (t == NULL)
        return;
    tab_destroy(t);
    app.tab_hot = app.tab_pressed = -1;
    app.text_held = false;
    if (app.tabs.count == 0) {
        app.quit = true;
        if (app.kui != NULL)
            kui_quit(app.kui, 0);
        return;
    }
    view_invalidate(&app.view);
    update_title();
    blink_restart();
    struct tab *now = tabs_active(&app.tabs);
    focus(now != NULL && now->find_open ? FOCUS_FIND : FOCUS_TEXT);
}

static void activate(int index)
{
    if (index < 0 || index >= app.tabs.count || index == app.tabs.active)
        return;
    tabs_activate(&app.tabs, index);
    struct tab *t = tabs_active(&app.tabs);
    fit_tab(t);                         /* the window may have changed */
    view_invalidate(&app.view);
    update_title();
    blink_restart();
    /* its find bar (and so the text area's size) comes with it */
    focus(t->find_open ? FOCUS_FIND : FOCUS_TEXT);
}

/* ---------------------------------------------------------- clipboard -- */

static void copy_selection(struct tab *t, bool keep)
{
    struct grid_pos from, to;
    if (!tab_selection(t, &from, &to))
        return;
    size_t length = grid_text(&t->grid, from.line, from.col, to.line, to.col, NULL, 0);
    char *text = malloc(length + 1);
    if (text == NULL) {
        app_notice("No memory to copy that much text.");
        return;
    }
    grid_text(&t->grid, from.line, from.col, to.line, to.col, text, length + 1);
    int err = length > 0 ? clipboard_put_text(text, length) : 0;
    free(text);
    if (err == -EFBIG)
        app_notice("That is too much text for the clipboard.");
    else if (err < 0)
        app_notice("The text could not be copied.");
    if (!keep)
        t->selected = false;
}

/* The window's own short text to the shell (the installed app's command
 * typed in at the start: far under the 1 KB input ring). Not for pastes:
 * they go through paste() below. */
static void send_text(struct tab *t, const char *text, size_t length)
{
    while (length > 0 && t->shell >= 0) {
        long taken = terminal_write(t->shell, text, length, TERMINAL_INPUT_TEXT);
        if (taken <= 0)
            return;
        text += taken;
        length -= (size_t)taken;
    }
}

/* Does a program in this tab read keys raw (it set a mode without line
 * mode: an editor)? The shell's own default - keys as typed, edited by
 * the shell - is not that: nobody set it (depth 0). */
static bool reads_raw(const struct tab *t)
{
    struct console_mode mode;
    if (t->shell < 0 || terminal_mode(t->shell, &mode) != 0)
        return false;
    return mode.depth > 0 && !(mode.flags & CONSOLE_LINE_MODE);
}

/* ------------------------------------------------------------ paste -- */

/* Audit 17 F2, F3. A paste is made safe (paste.c), asked about when it
 * has several lines or is large (the question, ui.c), then FED to the
 * shell as its input ring (1 KB, proc/terminal.h) has room: after each of
 * the shell's outputs and on a short timer, never cut, never dropped. A
 * key the person types while it goes in stops what is left (the person
 * wins), and says how much wasn't sent. */

static bool any_paste(void)
{
    for (int i = 0; i < app.tabs.count; i++)
        if (app.tabs.tabs[i]->paste != NULL)
            return true;
    return false;
}

static void paste_timer_update(void)
{
    if (any_paste()) {
        if (app.paste_timer == 0)
            timer(&app.paste_timer, MSG_PASTE_MORE, PASTE_RETRY_MS, true);
    } else {
        timer_stop(&app.paste_timer);
    }
}

static void paste_drop(struct tab *t)
{
    free(t->paste);
    t->paste = NULL;
    t->paste_length = t->paste_sent = 0;
}

/* What is left is not sent; the person hears how much. */
static void paste_stop(struct tab *t, const char *why)
{
    if (t->paste == NULL)
        return;
    /* The character begun is finished first (audit 17 review L-5, K1697):
     * a lone lead byte before the person's key would be invalid UTF-8 in
     * the shell's line. A ring with no room for these few bytes has none
     * for the key either. */
    size_t tail = paste_char_tail(t->paste, t->paste_length, t->paste_sent);
    if (tail > 0 && !t->ended && t->shell >= 0) {
        long n = terminal_write(t->shell, t->paste + t->paste_sent, tail, TERMINAL_INPUT_TEXT);
        if (n > 0)
            t->paste_sent += (size_t)n < tail ? (size_t)n : tail;
    }
    char text[160];
    snprintf(text, sizeof text, "%s %zu of %zu bytes were not pasted.", why,
             t->paste_length - t->paste_sent, t->paste_length);
    paste_drop(t);
    app_notice(text);
    paste_timer_update();
}

static void paste_feed(struct tab *t)
{
    while (t->paste != NULL && t->paste_sent < t->paste_length) {
        if (t->ended || t->shell < 0) {
            paste_stop(t, "The shell ended.");
            return;
        }
        long n = terminal_write(t->shell, t->paste + t->paste_sent,
                                t->paste_length - t->paste_sent, TERMINAL_INPUT_TEXT);
        if (n == 0)
            break;                      /* full: more when there is room */
        if (n < 0) {
            char why[96];
            snprintf(why, sizeof why, "The paste stopped: %s.", error_name((int)n));
            paste_stop(t, why);
            return;
        }
        t->paste_sent += (size_t)n > t->paste_length - t->paste_sent
                             ? t->paste_length - t->paste_sent : (size_t)n;
    }
    if (t->paste != NULL && t->paste_sent >= t->paste_length)
        paste_drop(t);
    paste_timer_update();
}

static void paste_start(struct tab *t, char *text, size_t length)
{
    t->paste = text;                    /* ours now */
    t->paste_length = length;
    t->paste_sent = 0;
    t->back = 0;
    t->selected = false;
    paste_feed(t);
}

static void paste_question_end(void)
{
    free(app.paste_text);
    app.paste_text = NULL;
    app.paste_length = 0;
    app.paste_lines = 0;
    app.paste_tab = NULL;
}

static bool tab_alive(const struct tab *t)
{
    for (int i = 0; i < app.tabs.count; i++)
        if (app.tabs.tabs[i] == t)
            return true;
    return false;
}

/* The person's answer to the question: paste it, or not. */
static void paste_answer(bool yes)
{
    struct tab *t = app.paste_tab;
    char *text = app.paste_text;
    size_t length = app.paste_length;
    app.paste_text = NULL;              /* taken */
    paste_question_end();
    if (!yes || t == NULL || !tab_alive(t) || t->ended || t->shell < 0 || t->paste != NULL) {
        free(text);
        return;
    }
    paste_start(t, text, length);
}

static void paste(struct tab *t)
{
    if (t->ended || t->shell < 0)
        return;
    if (t->paste != NULL || app.paste_tab != NULL) {
        app_notice("The last paste is still going in: wait for it, or type a key to stop it.");
        return;
    }
    size_t length;
    char *text = clipboard_get_text(&length, NULL);
    if (text == NULL)
        return;
    if (length > PASTE_MAX) {
        free(text);
        char why[120];
        snprintf(why, sizeof why, "That is too much text to paste (more than %u KB).",
                 PASTE_MAX / 1024u);
        app_notice(why);
        return;
    }
    length = paste_clean(text, length);
    if (length == 0) {
        free(text);
        app_notice("Nothing to paste: the text held only control characters.");
        return;
    }
    if (app.prefs.paste_warning && paste_should_ask(text, length)) {
        app.paste_tab = t;              /* the question (ui.c) asks first */
        app.paste_text = text;
        app.paste_length = length;
        app.paste_lines = paste_lines(text, length);
        app.paste_generation++;
        return;
    }
    paste_start(t, text, length);
}

/* ------------------------------------------------------------- find -- */

static void find_search(struct tab *t, bool pick)
{
    finder_run(&t->find, &t->grid);
    app.last_search_ms = uptime_ms();
    if (pick) {
        /* Start from the bottom of what is shown, going up. */
        finder_pick_near(&t->find, app_view_top(t) + (uint64_t)t->grid.rows - 1, t->grid.cols);
        if (t->find.current >= 0)
            scroll_to_line(t, finder_current_line(&t->find, t->grid.cols));
    }
    view_invalidate(&app.view);         /* the matches are marked */
}

static void find_open(struct tab *t)
{
    if (!t->find_open) {
        t->find_open = true;
        if (t->find.query[0] != '\0')
            find_search(t, true);
    }
    view_invalidate(&app.view);
    focus(FOCUS_FIND);                  /* (asked again once it is there) */
}

static void find_close(struct tab *t)
{
    t->find_open = false;
    view_invalidate(&app.view);
    focus(FOCUS_TEXT);
}

static void find_step(struct tab *t, int direction)
{
    if (finder_stale(&t->find, &t->grid))
        finder_run(&t->find, &t->grid);
    finder_step(&t->find, direction);
    if (t->find.current >= 0)
        scroll_to_line(t, finder_current_line(&t->find, t->grid.cols));
    view_invalidate(&app.view);
}

/* While output streams in, the count is kept up to date a few times a
 * second (not on every chunk). */
static void find_keep_up(struct tab *t)
{
    if (t == NULL || !t->find_open || t->find.query[0] == '\0' ||
        !finder_stale(&t->find, &t->grid))
        return;
    uint64_t now = uptime_ms();
    if (now - app.last_search_ms >= FIND_EVERY_MS)
        find_search(t, false);
    else if (app.research_timer == 0)
        timer(&app.research_timer, MSG_RESEARCH,
              (uint32_t)(FIND_EVERY_MS - (now - app.last_search_ms)), false);
}

/* ---------------------------------------------------------- commands -- */

static void app_apply_prefs(const struct prefs *p);

static void set_font(int32_t size)
{
    if (size == app.prefs.font_size)
        return;
    struct prefs p = app.prefs;
    p.font_size = size;
    app_apply_prefs(&p);
}

static void reap_children(void)
{
    for (int i = 0; i < app.child_count;) {
        int code;
        if (wait_child_no_hang(app.children[i], &code) != 0) {
            app.children[i] = app.children[--app.child_count];
            continue;
        }
        i++;
    }
    if (app.child_count == 0)
        timer_stop(&app.reap_timer);
}

static void open_files_here(struct tab *t)
{
    if (t->grid.cwd[0] != '/' || app.scene)
        return;
    reap_children();
    if (app.child_count == MAX_CHILDREN) {
        app_notice("Too many Files windows were opened from here; close some first.");
        return;
    }
    const char *argv[2] = { "files", t->grid.cwd };
    int64_t pid = spawn("files", argv, 2);
    if (pid < 0) {
        char text[120];
        snprintf(text, sizeof text, "Files could not be started: %s", error_name((int)pid));
        app_notice(text);
        return;
    }
    app.children[app.child_count++] = pid;
    if (app.reap_timer == 0)
        timer(&app.reap_timer, MSG_REAP, REAP_MS, true);
}

static void open_menu(int32_t x, int32_t y)
{
    app.menu_open = true;
    app.menu_x = x;
    app.menu_y = y;
    app.menu_generation++;
}

static void app_command(enum command command)
{
    struct tab *t = tabs_active(&app.tabs);
    switch (command) {
    case CMD_COPY:
        if (t != NULL)
            copy_selection(t, false);
        break;
    case CMD_PASTE:
        if (t != NULL)
            paste(t);
        break;
    case CMD_SELECT_ALL:
        if (t != NULL)
            tab_select_all(t);
        break;
    case CMD_FIND:
        if (t != NULL)
            find_open(t);
        break;
    case CMD_CLEAR:
        if (t != NULL) {
            grid_clear(&t->grid);
            t->back = 0;
            t->selected = false;
            if (t->find_open)
                find_search(t, false);
            view_invalidate(&app.view);
        }
        break;
    case CMD_NEW_TAB:
        new_tab_here();
        break;
    case CMD_CLOSE_TAB:
        close_tab(app.tabs.active);
        break;
    case CMD_OPEN_FILES:
        if (t != NULL)
            open_files_here(t);
        break;
    case CMD_FONT_BIGGER:
        set_font(PREFS_FONT_LARGE);
        break;
    case CMD_FONT_SMALLER:
        set_font(PREFS_FONT_SMALL);
        break;
    case CMD_FONT_RESET: {
        struct prefs defaults;
        prefs_defaults(&defaults);
        set_font(defaults.font_size);
        break;
    }
    case CMD_PREFERENCES:
        app.menu_open = false;
        app.prefs_open = true;
        app.prefs_generation++;
        break;
    }
}

/* ------------------------------------------------------- preferences -- */

static void save_prefs(const struct prefs *was)
{
    if (app.settings == NULL)
        return;
    int err = prefs_store(&app.prefs, was, app.settings);
    if (err == 0)
        err = settings_save(app.settings);
    if (err < 0) {
        char text[120];
        snprintf(text, sizeof text, "The preferences could not be saved: %s", error_name(err));
        app_notice(text);
    }
}

/* New preferences: applied at once, in every tab, and saved. */
static void app_apply_prefs(const struct prefs *p)
{
    struct prefs was = app.prefs;
    app.prefs = *p;
    if (strcmp(was.scheme, p->scheme) != 0)
        view_set_scheme(&app.view, scheme_find(p->scheme));
    if (was.font_size != p->font_size) {
        view_set_font(&app.view, p->font_size);
        fit_all();
    }
    app.view.cursor = p->cursor;
    if (was.scrollback != p->scrollback) {
        for (int i = 0; i < app.tabs.count; i++) {
            struct tab *t = app.tabs.tabs[i];
            if (grid_set_history(&t->grid, p->scrollback) < 0) {
                app_notice("No memory for that much scrollback in every tab.");
                app.prefs.scrollback = was.scrollback;
            }
            t->selected = false;
            t->find.searched = false;
        }
    }
    if (p->bell_sound && !app.has_audio)
        app.prefs.bell_sound = false;
    view_invalidate(&app.view);
    blink_restart();
    save_prefs(&was);
}

/* A choice in Preferences (MSG_SCHEME_0 ... MSG_CHOICES_END). */
static void pref_choice(uint32_t msg)
{
    struct prefs p = app.prefs;
    if (msg >= MSG_SCHEME_0 && msg < MSG_SCHEME_0 + SCHEME_COUNT)
        strlcpy(p.scheme, schemes[msg - MSG_SCHEME_0].id, sizeof p.scheme);
    else if (msg == MSG_FONT_0 || msg == MSG_FONT_0 + 1)
        p.font_size = msg == MSG_FONT_0 ? PREFS_FONT_SMALL : PREFS_FONT_LARGE;
    else if (msg >= MSG_CURSOR_0 && msg <= MSG_CURSOR_0 + CURSOR_UNDERLINE)
        p.cursor = (enum cursor_shape)(msg - MSG_CURSOR_0);
    else if (msg >= MSG_SCROLLBACK_0 && msg < MSG_SCROLLBACK_0 + PREFS_SCROLLBACK_CHOICES)
        p.scrollback = prefs_scrollback_choices[msg - MSG_SCROLLBACK_0];
    else if (msg == MSG_CLICK_0 || msg == MSG_CLICK_0 + 1)
        p.right_click = msg == MSG_CLICK_0 ? RIGHT_CLICK_MENU : RIGHT_CLICK_COPY_PASTE;
    else
        return;
    app_apply_prefs(&p);
}

/* -------------------------------------------------------------- bell -- */

static int16_t beep[BEEP_FRAMES * 2];
static bool beep_made;

static void ring(void)
{
    uint64_t now = uptime_ms();
    if (app.prefs.bell_flash) {
        app.flashing = true;
        app.text_version++;             /* the flash covers all of the text */
        app.bands_all = true;
        timer(&app.flash_timer, MSG_FLASH_END, FLASH_MS, false);
    }
    if (app.prefs.bell_sound && app.has_audio && now - app.last_beep > 250) {
        if (!beep_made) {
            audio_make_tone(beep, BEEP_FRAMES, 880, 6000);
            beep_made = true;
        }
        audio_play(beep, sizeof beep);  /* never waits; a full buffer: no beep */
        app.last_beep = now;
    }
}

/* ------------------------------------------------------------- keys -- */

/* The menu at the cursor (Menu key, Shift+F10): in the window. */
static void menu_at_cursor(struct tab *t)
{
    struct gfx_rect text;
    if (app.kui == NULL || !kui_rect_of(kui_app_ui(app.kui), ui_text_id(), &text))
        text = gfx_rect_make(0, 0, app.area_w, app.area_h);
    int32_t x = text.x + PAD + t->grid.col * app.view.cell_w;
    int64_t row = (int64_t)(grid_top(&t->grid) + (uint64_t)t->grid.row) -
                  (int64_t)app_view_top(t);
    if (row < 0 || row >= t->grid.rows)
        row = t->grid.rows / 2;
    open_menu(x, text.y + PAD + (int32_t)(row + 1) * app.view.cell_h);
}

/* The window's shortcuts, by kui's key (KUI_KEY_..., 'a'-'z', '0'-'9',
 * '=', '+', '-', ',') and modifiers. `raw`: from the text area (Ctrl+V
 * then pastes only when no program reads keys raw; from the find field
 * kui pastes itself). True if it was one. */
static bool shortcut(struct tab *t, uint32_t key, uint32_t mods, bool raw)
{
    bool ctrl = (mods & KUI_MOD_CTRL) != 0, shift = (mods & KUI_MOD_SHIFT) != 0;
    bool alt = (mods & KUI_MOD_ALT) != 0;
    /* Tabs. */
    if (ctrl && shift && !alt && key == 't') {
        app_command(CMD_NEW_TAB);
        return true;
    }
    if (ctrl && shift && !alt && key == 'w') {
        app_command(CMD_CLOSE_TAB);
        return true;
    }
    if (ctrl && !alt && key == KUI_KEY_TAB) {
        int index = (app.tabs.active + (shift ? -1 : 1) + app.tabs.count) % app.tabs.count;
        activate(index);
        return true;
    }
    if (ctrl && !shift && !alt && (key == KUI_KEY_PAGE_UP || key == KUI_KEY_PAGE_DOWN)) {
        int index = app.tabs.active + (key == KUI_KEY_PAGE_DOWN ? 1 : -1);
        activate((index + app.tabs.count) % app.tabs.count);
        return true;
    }
    if (ctrl && !shift && !alt && key >= '1' && key <= '9') {
        activate(key == '9' ? app.tabs.count - 1 : (int)(key - '1'));
        return true;
    }
    /* Copy, paste, select, find. */
    if (raw && ctrl && !alt && key == 'c' && (shift || t->selected)) {
        copy_selection(t, false);
        return true;
    }
    if (raw && ctrl && !alt && key == 'v' && (shift || !reads_raw(t))) {
        paste(t);
        return true;
    }
    if (ctrl && shift && !alt && key == 'a') {
        app_command(CMD_SELECT_ALL);
        return true;
    }
    if (ctrl && shift && !alt && key == 'f') {
        find_open(t);
        return true;
    }
    /* Text size, preferences, the menu. */
    if (ctrl && !alt && (key == '=' || key == '+')) {
        app_command(CMD_FONT_BIGGER);
        return true;
    }
    if (ctrl && !alt && key == '-') {
        app_command(CMD_FONT_SMALLER);
        return true;
    }
    if (ctrl && !shift && !alt && key == '0') {
        app_command(CMD_FONT_RESET);
        return true;
    }
    if (ctrl && !alt && key == ',') {
        app_command(CMD_PREFERENCES);
        return true;
    }
    if (key == KUI_KEY_MENU || (shift && !ctrl && key == KUI_KEY_F10)) {
        menu_at_cursor(t);
        return true;
    }
    /* Scrolling. */
    int64_t page = t->grid.rows > 1 ? t->grid.rows - 1 : 1;
    if (shift && !ctrl && (key == KUI_KEY_PAGE_UP || key == KUI_KEY_PAGE_DOWN)) {
        scroll_by(t, key == KUI_KEY_PAGE_UP ? page : -page);
        return true;
    }
    if (shift && !ctrl && (key == KUI_KEY_HOME || key == KUI_KEY_END)) {
        t->back = key == KUI_KEY_HOME ? max_back(t) : 0;
        return true;
    }
    if (ctrl && shift && (key == KUI_KEY_UP || key == KUI_KEY_DOWN)) {
        scroll_by(t, key == KUI_KEY_UP ? 1 : -1);
        return true;
    }
    return false;
}

static bool is_modifier(uint16_t key)
{
    return key == KEY_LEFT_SHIFT || key == KEY_RIGHT_SHIFT || key == KEY_LEFT_CTRL ||
           key == KEY_RIGHT_CTRL || key == KEY_LEFT_ALT || key == KEY_RIGHT_ALT ||
           key == KEY_LEFT_SUPER || key == KEY_RIGHT_SUPER;
}

/* A key event while the text area has the keyboard. */
static void raw_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    struct tab *t = tabs_active(&app.tabs);
    if (t == NULL)
        return;
    uint32_t mods;
    uint32_t key = kui_key_of_event(e, sizeof *e, &mods);
    if (key != 0 && shortcut(t, key, mods, true))
        return;
    if ((e->modifiers & MOD_SHIFT) && !(e->modifiers & MOD_CTRL) && e->key == KEY_INSERT) {
        paste(t);
        return;
    }
    if (is_modifier(e->key) || t->ended || t->shell < 0)
        return;                         /* nothing to type into */
    /* A key while a paste goes in: the person wins, the rest is not sent
     * (audit 17 F2) - Ctrl+C then interrupts as ever. */
    if (t->paste != NULL)
        paste_stop(t, "Paste stopped by a key:");
    /* Typing: back to the bottom, the selection goes. */
    t->back = 0;
    t->selected = false;
    blink_restart();
    struct input_event copy = *e;
    terminal_write(t->shell, &copy, sizeof copy, TERMINAL_INPUT_KEYS);
}

/* A key kui didn't use (the find bar has the keyboard). */
static void key_from_kui(uint32_t key, uint32_t mods)
{
    struct tab *t = tabs_active(&app.tabs);
    if (t == NULL || shortcut(t, key, mods, false))
        return;
    if (!t->find_open)
        return;
    if (key == KUI_KEY_ESCAPE && mods == 0)
        find_close(t);
    else if (key == KUI_KEY_UP && mods == 0)
        find_step(t, -1);
    else if (key == KUI_KEY_DOWN && mods == 0)
        find_step(t, 1);
}

/* ---------------------------------------------------------- pointer -- */

static void drag_select(struct tab *t, int32_t x, int32_t y)
{
    tab_select_to(t, cell_at(t, x, y, t->unit == SELECT_CHARS));
}

static void text_down(struct tab *t, int32_t x, int32_t y, bool shift)
{
    uint64_t now = uptime_ms();
    struct grid_pos at = cell_at(t, x, y, false);
    bool again = now - app.last_click_ms < DOUBLE_CLICK_MS && app.click_count > 0 &&
                 at.line == app.last_click_at.line &&
                 (at.col - app.last_click_at.col <= 1 && app.last_click_at.col - at.col <= 1);
    app.click_count = again && app.click_count < 3 ? app.click_count + 1 : 1;
    app.last_click_ms = now;
    app.last_click_at = at;
    app.text_held = true;
    app.pointer_x = x;
    app.pointer_y = y;
    if (shift && t->selected && app.click_count == 1) {
        /* Shift+click: the selection ends here now. */
        t->selecting = true;
        tab_select_to(t, cell_at(t, x, y, t->unit == SELECT_CHARS));
    } else {
        enum select_unit unit = app.click_count == 3 ? SELECT_LINES
                              : app.click_count == 2 ? SELECT_WORDS : SELECT_CHARS;
        tab_select_start(t, cell_at(t, x, y, unit == SELECT_CHARS), unit);
    }
}

static void text_up(struct tab *t)
{
    app.text_held = false;
    app.autoscroll = 0;
    timer_stop(&app.autoscroll_timer);
    if (t->selecting) {
        t->selecting = false;
        if (t->selected && app.prefs.copy_on_select)
            copy_selection(t, true);
    }
}

static void on_text(struct tab *t, const struct kui_msg *m)
{
    switch (m->what) {
    case KUI_WHAT_SIZE:
        app.area_w = (int32_t)m->value;
        app.area_h = (int32_t)m->last;
        fit_all();
        if (app.want_focus >= 0)
            focus(app.want_focus);
        else if (kui_focused(kui_app_ui(app.kui)) == 0)
            focus(t != NULL && t->find_open ? FOCUS_FIND : FOCUS_TEXT);
        return;
    case KUI_WHAT_RAW_KEY:
        if (m->raw != NULL && m->raw_size == sizeof(struct input_event))
            raw_key(m->raw);
        return;
    default:
        break;
    }
    if (t == NULL)
        return;
    switch (m->what) {
    case KUI_WHAT_DOWN:
        text_down(t, m->x, m->y, (m->modifiers & KUI_MOD_SHIFT) != 0);
        break;
    case KUI_WHAT_DRAG:
        if (!app.text_held || !t->selecting)
            break;
        /* Past the top or bottom: scroll (and keep scrolling on a timer
         * while the pointer stays there). */
        app.pointer_x = m->x;
        app.pointer_y = m->y;
        app.autoscroll = m->y < 0 ? 1 : m->y >= app.area_h ? -1 : 0;
        if (app.autoscroll != 0 && app.autoscroll_timer == 0)
            timer(&app.autoscroll_timer, MSG_AUTOSCROLL, AUTOSCROLL_MS, true);
        else if (app.autoscroll == 0)
            timer_stop(&app.autoscroll_timer);
        drag_select(t, m->x, m->y);
        break;
    case KUI_WHAT_UP:
        text_up(t);
        break;
    case KUI_WHAT_WHEEL:
        scroll_by(t, -m->value * WHEEL_LINES);      /* kui's + is down: forward */
        break;
    case KUI_WHAT_MENU:
        if (app.prefs.right_click == RIGHT_CLICK_COPY_PASTE && m->source == KUI_SOURCE_PERSON) {
            if (t->selected)
                copy_selection(t, false);
            else
                paste(t);
        } else {
            open_menu(m->x, m->y);
        }
        break;
    default:
        break;
    }
}

/* Which tab an element is (-1: none). */
static int tab_of(kui_id element)
{
    for (int i = 0; i < app.tabs.count; i++)
        if (ui_tab_id(i) == element)
            return i;
    return -1;
}

static void wheel_tabs(int64_t value)
{
    if (app.tabs.count > 1 && value != 0)
        activate((int)((app.tabs.active + (value > 0 ? 1 : -1) + app.tabs.count) %
                       app.tabs.count));
}

static void on_tab(const struct kui_msg *m)
{
    int i = tab_of(m->element);
    if (i < 0)
        return;
    struct gfx_rect r = { 0, 0, 0, 0 };
    if (app.kui != NULL)
        kui_rect_of(kui_app_ui(app.kui), m->element, &r);
    bool on_close = ui_tab_close_at(m->x, m->y, r.w, r.h);
    switch (m->what) {
    case KUI_WHAT_PRESS:                /* (an agent's press: show it) */
        activate(i);
        break;
    case KUI_WHAT_DOWN:
        if (on_close && (i == app.tabs.active || app.tab_hot == i))
            app.tab_pressed = i;
        else
            activate(i);
        break;
    case KUI_WHAT_UP:
        if (app.tab_pressed == i && m->value != 0 && on_close) {
            app.tab_pressed = -1;
            close_tab(i);
            return;
        }
        app.tab_pressed = -1;
        break;
    case KUI_WHAT_HOVER:
    case KUI_WHAT_DRAG:
        app.tab_hot = i;
        app.tab_close_hot = on_close;
        break;
    case KUI_WHAT_LEAVE:
        if (app.tab_hot == i)
            app.tab_hot = -1;
        break;
    case KUI_WHAT_MIDDLE:
        close_tab(i);
        break;
    case KUI_WHAT_WHEEL:
        wheel_tabs(m->value);
        break;
    case KUI_WHAT_MENU:
        activate(i);
        open_menu(m->x, m->y);
        break;
    default:
        break;
    }
}

static void on_scroll(struct tab *t, const struct kui_msg *m)
{
    /* kui's bar (1.4) does the pointer: near, a page, the thumb dragged */
    struct kui_scrollbar *sb = &app.scrollbar;
    uint32_t did = kui_scrollbar_pointer(sb, m, m->x, m->y, app.scale > 0 ? app.scale : 100);
    if (did & KUI_SCROLLBAR_MOVED) {
        uint64_t history = max_back(t);
        uint64_t p = sb->position < 0 ? 0 : (uint64_t)sb->position;
        t->back = p > history ? 0 : history - p;
    }
    if (did & KUI_SCROLLBAR_USED)
        return;
    switch (m->what) {
    case KUI_WHAT_WHEEL:
        scroll_by(t, -m->value * WHEEL_LINES);
        break;
    case KUI_WHAT_MENU:
        open_menu(m->x, m->y);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------ shell output -- */

static char read_buffer[READ_CHUNK];

/* The shell of `t` printed something (or ended). False when it ended. */
static bool on_shell(struct tab *t, size_t budget)
{
    size_t taken = 0;
    while (taken < budget) {
        long n = terminal_read(t->shell, read_buffer, sizeof read_buffer);
        if (n < 0)
            return false;               /* -EPIPE: the shell has ended */
        if (n == 0)
            break;
        uint64_t old_lines = t->grid.lines;
        grid_feed(&t->grid, read_buffer, (size_t)n);
        /* Scrolled back: keep looking at the same lines. */
        if (t->back > 0)
            t->back += t->grid.lines - old_lines;
        taken += (size_t)n;
    }
    if (t == tabs_active(&app.tabs))
        blink_restart();
    return true;
}

/* After output: titles and bells. */
static void notice_changes(void)
{
    struct tab *active = tabs_active(&app.tabs);
    for (int i = 0; i < app.tabs.count; i++) {
        struct tab *t = app.tabs.tabs[i];
        if (t->grid.title_changes != t->title_seen) {
            t->title_seen = t->grid.title_changes;
            if (t == active)
                update_title();
        }
        if (t->grid.bells != t->bells_seen) {
            t->bells_seen = t->grid.bells;
            if (t == active)
                ring();
        }
    }
}

static void shell_ready(int handle)
{
    for (int i = 0; i < app.tabs.count; i++) {
        struct tab *t = app.tabs.tabs[i];
        if (t->shell != handle || t->ended)
            continue;
        size_t budget = t == tabs_active(&app.tabs) ? READ_BUDGET : READ_BUDGET / 4;
        bool alive = on_shell(t, budget);
        notice_changes();
        if (alive && t->paste != NULL)
            paste_feed(t);              /* the shell took some: room again */
        if (!alive) {
            /* `exit`: that tab goes (the window with the last one). */
            t->ended = true;
            close_tab(i);
            return;
        }
        watch(t);                       /* wait for more */
        find_keep_up(tabs_active(&app.tabs));
        return;
    }
}

/* ----------------------------------------------------------- update -- */

static void terminal_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)a;
    (void)state;
    (void)user;
    struct tab *t = tabs_active(&app.tabs);
    /* Audit 17 F4: the person's shell is the person's alone. Every
     * element is KUI_PERSON_ONLY (ui.c); an agent's message that gets
     * here anyway types, pastes, clears and changes nothing. Timers and
     * the shell's readiness are the program's own (PROGRAM). */
    if (m->source == KUI_SOURCE_AGENT)
        return;
    if (m->msg >= MSG_SCHEME_0 && m->msg < MSG_CHOICES_END) {
        pref_choice(m->msg);
        return;
    }
    switch (m->msg) {
    case MSG_TEXT:
        on_text(t, m);
        break;
    case MSG_TAB:
        on_tab(m);
        break;
    case MSG_NEW_TAB:
        new_tab_here();
        break;
    case MSG_STRIP:
        if (m->what == KUI_WHAT_DOWN && m->last == 2 && m->source == KUI_SOURCE_PERSON)
            new_tab_here();
        else if (m->what == KUI_WHAT_WHEEL)
            wheel_tabs(m->value);
        else if (m->what == KUI_WHAT_MENU)
            open_menu(m->x, m->y);
        break;
    case MSG_SCROLL:
        if (t != NULL)
            on_scroll(t, m);
        break;
    case MSG_FIND_TEXT:
        if (t == NULL || m->text == NULL)
            break;
        if (m->value == KUI_EDIT_SUBMIT) {
            find_step(t, -1);           /* Enter: up, to older lines */
        } else {
            size_t n = m->text_len < FIND_QUERY_MAX - 1 ? m->text_len : FIND_QUERY_MAX - 1;
            memcpy(t->find.query, m->text, n);
            t->find.query[n] = '\0';
            find_search(t, true);
        }
        break;
    case MSG_FIND_CASE:
        if (t != NULL) {
            t->find.match_case = !t->find.match_case;
            find_search(t, true);
        }
        break;
    case MSG_FIND_UP:
        if (t != NULL)
            find_step(t, -1);
        break;
    case MSG_FIND_DOWN:
        if (t != NULL)
            find_step(t, 1);
        break;
    case MSG_FIND_CLOSE:
        if (t != NULL)
            find_close(t);
        break;
    case MSG_MENU:
        app.menu_open = false;
        break;
    case MSG_COMMAND:
        app.menu_open = false;
        if (m->value >= CMD_COPY && m->value <= CMD_PREFERENCES)
            app_command((enum command)m->value);
        break;
    case MSG_PREFS:
        app.prefs_open = false;
        break;
    case MSG_PREF_BLINK:
    case MSG_PREF_FLASH:
    case MSG_PREF_SOUND:
    case MSG_PREF_COPY_SELECT: {
        struct prefs p = app.prefs;
        bool on = m->value != 0;
        if (m->msg == MSG_PREF_BLINK)
            p.cursor_blink = on;
        else if (m->msg == MSG_PREF_FLASH)
            p.bell_flash = on;
        else if (m->msg == MSG_PREF_SOUND)
            p.bell_sound = on;
        else
            p.copy_on_select = on;
        app_apply_prefs(&p);
        break;
    }
    case MSG_SHELL:
        if (m->what == KUI_WHAT_READY)
            shell_ready((int)m->value);
        break;
    case MSG_KEYS:
        if (m->what == KUI_WHAT_KEY)
            key_from_kui((uint32_t)m->value, (uint32_t)m->last);
        break;
    case MSG_SHOWN:
        app.focused = m->value != 0;
        blink_restart();
        break;
    case MSG_BLINK:
        app.view.cursor_on = !app.view.cursor_on;
        break;
    case MSG_FLASH_END:
        app.flash_timer = 0;
        app.flashing = false;
        app.text_version++;
        app.bands_all = true;
        break;
    case MSG_NOTICE_END:
        app.notice_timer = 0;
        app.notice[0] = '\0';
        break;
    case MSG_AUTOSCROLL:
        if (t != NULL && t->selecting && app.text_held && app.autoscroll != 0) {
            scroll_by(t, app.autoscroll);
            drag_select(t, app.pointer_x, app.pointer_y);
        } else {
            timer_stop(&app.autoscroll_timer);
        }
        break;
    case MSG_RESEARCH:
        app.research_timer = 0;
        find_keep_up(t);
        break;
    case MSG_REAP:
        reap_children();
        break;
    case MSG_CLOSE:
        kui_quit(app.kui, 0);
        break;
    case MSG_PASTE_MORE:
        for (int i = 0; i < app.tabs.count; i++)
            if (app.tabs.tabs[i]->paste != NULL)
                paste_feed(app.tabs.tabs[i]);
        paste_timer_update();
        break;
    case MSG_PASTE_YES:
        /* the person's yes alone (the button is KUI_PERSON_ONLY too) */
        if (m->source == KUI_SOURCE_PERSON)
            paste_answer(true);
        break;
    case MSG_PASTE_NO:
        paste_answer(false);
        break;
    case MSG_PREF_PASTE_ASK: {
        if (m->source != KUI_SOURCE_PERSON)
            break;
        struct prefs p = app.prefs;
        p.paste_warning = m->value != 0;
        app_apply_prefs(&p);
        break;
    }
    default:
        break;
    }
}

/* ------------------------------------------------------------ setup -- */

static void app_reset(void)
{
    memset(&app, 0, sizeof app);
    app.tabs.active = -1;
    app.tab_hot = app.tab_pressed = -1;
    app.want_focus = -1;
    app.focused = true;
    app.scale = 100;
}

static int terminal_setup(kui_app *a, void *user)
{
    (void)user;
    app.kui = a;
    for (int i = 0; i < app.tabs.count; i++)
        watch(app.tabs.tabs[i]);
    update_title();
    blink_restart();
    return 0;
}

static struct kui_app_def app_def(void)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "Terminal", .icon = "terminal",
        .resizable = true, .state = &app, .view = terminal_view, .update = terminal_update,
        .setup = terminal_setup, .keys_msg = MSG_KEYS, .shown_msg = MSG_SHOWN,
        .close_msg = MSG_CLOSE,
    };
}

static void tabs_free_all(void)
{
    while (app.tabs.count > 0)
        tab_destroy(tabs_remove(&app.tabs, app.tabs.count - 1));
}

/* ------------------------------------------------ headless scenes -- */

/* What the reference pictures show (selftest.c): a background tab in the
 * home folder, and the shown one in docs with a program's title, history
 * (the scroll bar), colours, a selection and a red line. Fixed bytes, no
 * shells: the same picture every time. */
#define SCENE_W 720
#define SCENE_H 540

static struct tab *scene_tab(const char *bytes)
{
    struct tab *t = calloc(1, sizeof *t);
    if (t == NULL)
        return NULL;
    t->shell = -1;
    finder_init(&t->find);
    /* the size the scene's text area has (fitted again when laid out) */
    if (grid_init(&t->grid, (SCENE_W - SCROLLBAR_W - 2 * PAD) / app.view.cell_w,
                  (SCENE_H - TAB_STRIP_H - 2 * PAD) / app.view.cell_h, GRID_HISTORY_MIN) < 0) {
        free(t);
        return NULL;
    }
    grid_feed(&t->grid, bytes, strlen(bytes));
    return t;
}

/* Start headless with the scene's two tabs (no shells). 0, or -ENOMEM. */
static int scene_start(kui_app **out)
{
    static const char home[] =
        "\x1b]7;file://kovalen/home/ana\x07"
        "ana@kovalen:~$ ";
    static char docs[4096];
    size_t at = (size_t)snprintf(docs, sizeof docs, "\x1b]7;file://kovalen/home/ana/docs\x07");
    for (int i = 1; i <= 30 && at < sizeof docs; i++)
        at += (size_t)snprintf(docs + at, sizeof docs - at, "build step %d of 30: done\r\n", i);
    snprintf(docs + at, sizeof docs - at, "%s",
             "ana@kovalen:~/docs$ ls -l\r\n"
             "drwxr-xr-x  \x1b[94mphotos\x1b[0m\r\n"
             "drwxr-xr-x  \x1b[94mletters\x1b[0m\r\n"
             "-rwxr-xr-x  \x1b[92mbackup.sh\x1b[0m\r\n"
             "-rw-r--r--  notes.md\r\n"
             "-rw-r--r--  \x1b[1mreport.txt\x1b[0m  \x1b[7m 12 KB \x1b[0m\r\n"
             "ana@kovalen:~/docs$ cat missing.txt\r\n"
             "\x1b[91merror: missing.txt: no such file\x1b[0m\r\n"
             "\x1b]0;build\x07"
             "ana@kovalen:~/docs$ ");
    app_reset();
    app.scene = true;
    prefs_defaults(&app.prefs);
    if (view_init(&app.view, app.prefs.font_size, scheme_find(app.prefs.scheme)) < 0)
        return -ENOMEM;
    app.view.cursor = app.prefs.cursor;
    struct tab *a = scene_tab(home), *b = scene_tab(docs);
    if (a == NULL || b == NULL || !tabs_add(&app.tabs, a) || !tabs_add(&app.tabs, b)) {
        if (a != NULL && (app.tabs.count == 0 || app.tabs.tabs[0] != a))
            tab_destroy(a);
        if (b != NULL && (app.tabs.count < 2 || app.tabs.tabs[1] != b))
            tab_destroy(b);
        tabs_free_all();
        view_free(&app.view);
        return -ENOMEM;
    }
    /* "notes.md" chosen, as a drag would */
    uint64_t notes = grid_top(&b->grid) + (uint64_t)b->grid.rows - 1;
    while (notes > grid_oldest(&b->grid)) {
        char line[32];
        grid_text(&b->grid, notes, 0, notes, b->grid.cols, line, sizeof line);
        if (strstr(line, "notes.md") != NULL)
            break;
        notes--;
    }
    tab_select_start(b, (struct grid_pos){ notes, 12 }, SELECT_CHARS);
    tab_select_to(b, (struct grid_pos){ notes, 19 });
    b->selecting = false;
    struct kui_app_def def = app_def();
    int r = kui_app_create(&def, out);
    if (r < 0) {
        tabs_free_all();
        view_free(&app.view);
        return r;
    }
    return 0;
}

static void scene_end(kui_app *a)
{
    kui_app_destroy(a);
    app.kui = NULL;
    tabs_free_all();
    view_free(&app.view);
    app.scene = false;
}

/* Take the messages queued (kui_act's, posts) and describe the frame.
 * The clock stands still (a fixed time): a text field's caret, which
 * blinks by it, looks the same in every picture. */
#define SCENE_CLOCK_MS 1000

static int settle(kui_app *a, int32_t w, int32_t h)
{
    struct kui_event none = { .size = sizeof none, .time_ms = SCENE_CLOCK_MS };
    kui_app_event(a, &none);
    kui_app_tick(a, SCENE_CLOCK_MS);
    return kui_app_frame(a, w, h);
}

int terminal_scene(int which, struct gfx_surface *s)
{
    memset(s, 0, sizeof *s);
    uint32_t *pixels = calloc((size_t)SCENE_W * SCENE_H, sizeof *pixels);
    if (pixels == NULL || !gfx_surface_init(s, pixels, SCENE_W, SCENE_H, SCENE_W)) {
        free(pixels);
        return -ENOMEM;
    }
    kui_app *a = NULL;
    int r = scene_start(&a);
    if (r < 0) {
        free(pixels);
        s->pixels = NULL;
        return r;
    }
    if (which == SCENE_CONTRAST) {
        /* as Settings > Accessibility would send it (kui_app_follow) */
        struct kui_choices c = *kui_get_choices(kui_app_ui(a));
        c.size = sizeof c;
        c.high_contrast = true;
        r = kui_set_choices(kui_app_ui(a), &c);
        which = SCENE_TABS;
    }
    if (r == 0)
        r = kui_app_frame(a, SCENE_W, SCENE_H);
    /* as a person would get there: messages to the update */
    struct kui_msg m = { .size = sizeof m, .source = KUI_SOURCE_PROGRAM };
    switch (which) {
    case SCENE_FIND:
        m.msg = MSG_COMMAND;
        m.value = CMD_FIND;
        kui_app_deliver(a, &m);
        if (r == 0)
            r = settle(a, SCENE_W, SCENE_H);
        m = (struct kui_msg){ .size = sizeof m, .msg = MSG_FIND_TEXT, .text = "error",
                              .text_len = 5, .source = KUI_SOURCE_PROGRAM };
        kui_app_deliver(a, &m);
        break;
    case SCENE_MENU:
        m.msg = MSG_TEXT;
        m.what = KUI_WHAT_MENU;
        m.x = 260;
        m.y = 150;
        kui_app_deliver(a, &m);
        break;
    case SCENE_PREFS:
        m.msg = MSG_COMMAND;
        m.value = CMD_PREFERENCES;
        kui_app_deliver(a, &m);
        break;
    default:
        break;
    }
    if (r == 0)
        r = settle(a, SCENE_W, SCENE_H);
    if (r == 0)
        r = settle(a, SCENE_W, SCENE_H);
    if (r == 0)
        kui_paint(kui_app_ui(a), s, true);
    scene_end(a);
    if (r < 0) {
        free(pixels);
        s->pixels = NULL;
    }
    return r < 0 ? r : 0;
}

/* --------------------------------------------- the window, headless -- */

static int window_failures;

static void expect(bool ok, const char *what)
{
    if (!ok) {
        printf("terminal: window: FAILED %s\n", what);
        window_failures++;
    }
}

/* A key as the kernel delivers it. */
/* A pointer event, as kui_run gives it. */
static void pointer(kui_app *a, uint32_t kind, int32_t x, int32_t y, uint32_t button)
{
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = button };
    kui_app_event(a, &e);
}

static void press_key(kui_app *a, uint16_t key, uint32_t codepoint, uint16_t modifiers)
{
    struct input_event e = { .type = INPUT_EVENT_KEY, .key = key, .action = KEY_ACTION_PRESS,
                             .codepoint = codepoint, .modifiers = modifiers };
    if (!kui_app_raw_key(a, &e, sizeof e)) {
        /* not the text's: kui translates it, as kui_run does */
        uint32_t mods;
        uint32_t k = kui_key_of_event(&e, sizeof e, &mods);
        if (k != 0) {
            struct kui_event ke = { .size = sizeof ke, .kind = KUI_EV_KEY_DOWN, .key = k,
                                    .modifiers = mods };
            kui_app_event(a, &ke);
        }
    }
}

/* Type text as key presses (letters, digits, space, '-'), then Enter. */
static void type_line(kui_app *a, const char *text)
{
    for (const char *c = text; *c != '\0'; c++) {
        uint16_t key = *c >= 'a' && *c <= 'z' ? (uint16_t)(KEY_A + (*c - 'a'))
                     : *c >= '1' && *c <= '9' ? (uint16_t)(KEY_1 + (*c - '1'))
                     : *c == '0' ? KEY_0 : *c == '-' ? KEY_MINUS : KEY_SPACE;
        press_key(a, key, (uint32_t)(unsigned char)*c, 0);
    }
    press_key(a, KEY_ENTER, '\r', 0);
}

/* Does a line of tab t start with `text`? */
static bool shows_line(struct tab *t, const char *text)
{
    size_t n = strlen(text);
    for (uint64_t line = grid_oldest(&t->grid);
         line < grid_top(&t->grid) + (uint64_t)t->grid.rows; line++) {
        char row[GRID_MAX_COLS + 1];
        grid_text(&t->grid, line, 0, line, t->grid.cols, row, sizeof row);
        if (strncmp(row, text, n) == 0)
            return true;
    }
    return false;
}

/* The shell's output, as kui_run would hand it over when the watched
 * handle is readable: up to 5 s for `done` to hold. */
static bool wait_for_shell(kui_app *a, bool (*done)(void))
{
    for (int i = 0; i < 250 && !done(); i++) {
        struct tab *t = tabs_active(&app.tabs);
        if (t != NULL && kui_app_watching(a, t->shell) == MSG_SHELL) {
            struct kui_msg ready = { .size = sizeof ready, .msg = MSG_SHELL,
                                     .what = KUI_WHAT_READY, .value = t->shell,
                                     .source = KUI_SOURCE_PROGRAM };
            kui_app_deliver(a, &ready);
        }
        settle(a, SCENE_W, SCENE_H);
        if (!done())
            sleep_ms(20);
    }
    return done();
}

static bool echoed(void)
{
    struct tab *t = tabs_active(&app.tabs);
    return t != NULL && shows_line(t, "kui-ok");
}

static bool gone(void)
{
    return app.tabs.count == 0;
}

/* Audit 17 F2: the pasted lines, each on a line of its own as echo
 * printed it, whole (not cut at the kernel's 1 KB input ring). */
#define PASTED_LINES 6
#define PASTED_X     400
static char pasted_text[PASTED_LINES * (PASTED_X + 24) + 1];

static const char *pasted_line(int i)
{
    static char line[PASTED_X + 32];
    int n = snprintf(line, sizeof line, "\nP%d-", i);
    memset(line + n, 'x', PASTED_X);
    strlcpy(line + n + PASTED_X, "-end\n", sizeof line - (size_t)n - PASTED_X);
    return line;
}

static bool all_pasted(void)
{
    struct tab *t = tabs_active(&app.tabs);
    if (t == NULL)
        return false;
    static char all[96 * 1024];
    grid_text(&t->grid, grid_oldest(&t->grid), 0, grid_top(&t->grid) + (uint64_t)t->grid.rows,
              0, all, sizeof all);
    for (int i = 0; i < PASTED_LINES; i++)
        if (strstr(all, pasted_line(i)) == NULL)
            return false;
    return t->paste == NULL;
}

static bool wait_long(kui_app *a, bool (*done)(void))
{
    for (int i = 0; i < 6 && !done(); i++)
        wait_for_shell(a, done);        /* up to 30 s: echo is a program */
    return done();
}

/* A real shell in the window: typed to through raw key events, its output
 * read when watched, `exit` closes the tab and with it the app. */
static void test_live_shell(void)
{
    app_reset();
    prefs_defaults(&app.prefs);
    if (view_init(&app.view, app.prefs.font_size, scheme_find(app.prefs.scheme)) < 0) {
        expect(false, "live: memory for the view");
        return;
    }
    new_tab(NULL);
    struct tab *t = tabs_active(&app.tabs);
    expect(t != NULL && t->shell >= 0 && !t->ended, "live: a shell started");
    struct kui_app_def def = app_def();
    kui_app *a = NULL;
    if (t == NULL || t->shell < 0 || kui_app_create(&def, &a) < 0) {
        expect(false, "live: the app");
        tabs_free_all();
        view_free(&app.view);
        return;
    }
    expect(kui_app_frame(a, SCENE_W, SCENE_H) == 0, "live: the first frame");
    expect(kui_app_watching(a, t->shell) == MSG_SHELL, "live: the shell is watched");
    type_line(a, "echo kui-ok");
    expect(wait_for_shell(a, echoed), "live: typed keys reach the shell, its output the grid");
    expect(kui_app_watching(a, t->shell) == MSG_SHELL, "live: watched again after reading");

    /* Audit 17 F2, F3: a paste of several lines (over 2 KB, more than
     * the kernel's 1 KB input ring) is asked about first - nothing reaches
     * the shell until the person's yes, an agent's yes counts for nothing
     * - then arrives whole; its control characters are gone. */
    pasted_text[0] = '\0';
    for (int i = 0; i < PASTED_LINES; i++) {
        char line[PASTED_X + 32];
        int n = snprintf(line, sizeof line, "\x1b\x03\x15" "echo P%d-", i);
        memset(line + n, 'x', PASTED_X);
        strlcpy(line + n + PASTED_X, "-end\r\n", sizeof line - (size_t)n - PASTED_X);
        size_t have = strlen(pasted_text);
        snprintf(pasted_text + have, sizeof pasted_text - have, "%s", line);
    }
    expect(clipboard_put_text(pasted_text, strlen(pasted_text)) == 0, "live: text to paste");
    struct kui_msg cmd = { .size = sizeof cmd, .msg = MSG_COMMAND, .value = CMD_PASTE,
                           .source = KUI_SOURCE_AGENT };
    kui_app_deliver(a, &cmd);
    expect(app.paste_tab == NULL && t->paste == NULL, "live: an agent can't paste");
    cmd.source = KUI_SOURCE_PERSON;
    kui_app_deliver(a, &cmd);
    expect(app.paste_tab == t && t->paste == NULL && app.paste_lines == PASTED_LINES,
           "live: several lines: the question, nothing sent yet");
    expect(app.paste_text != NULL && memchr(app.paste_text, 0x1b, app.paste_length) == NULL &&
           memchr(app.paste_text, '\r', app.paste_length) == NULL,
           "live: the paste's control characters are gone");
    settle(a, SCENE_W, SCENE_H);
    kui_ui *lui = kui_app_ui(a);
    expect(kui_act(lui, ui_paste_yes_id(), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES,
           "live: the question's Paste is the person's");
    struct kui_msg yes = { .size = sizeof yes, .msg = MSG_PASTE_YES, .source = KUI_SOURCE_PROGRAM };
    kui_app_deliver(a, &yes);
    expect(app.paste_tab == t && t->paste == NULL, "live: only the person's yes counts");
    expect(kui_act(lui, ui_paste_yes_id(), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0,
           "live: the person presses Paste");
    settle(a, SCENE_W, SCENE_H);                /* the press is handled on the next turn */
    expect(app.paste_tab == NULL, "live: the question closed");
    expect(wait_long(a, all_pasted), "live: every pasted line reached the shell whole");
    /* No: nothing is sent. */
    uint64_t lines_before = t->grid.lines;
    kui_app_deliver(a, &cmd);
    expect(app.paste_tab == t, "live: asked again");
    struct kui_msg no = { .size = sizeof no, .msg = MSG_PASTE_NO, .source = KUI_SOURCE_PERSON };
    kui_app_deliver(a, &no);
    expect(app.paste_tab == NULL && t->paste == NULL && app.paste_text == NULL,
           "live: Cancel sends nothing");
    (void)lines_before;
    type_line(a, "exit");
    expect(wait_for_shell(a, gone), "live: exit closes the tab");
    int code = -1;
    expect(kui_app_done(a, &code) && code == 0, "live: ... and the window with it");
    kui_app_destroy(a);
    app.kui = NULL;
    tabs_free_all();
    view_free(&app.view);
}

int terminal_window_selftest(void)
{
    window_failures = 0;
    test_live_shell();
    kui_app *a = NULL;
    if (scene_start(&a) < 0) {
        printf("terminal: window: out of memory\n");
        return 1;
    }
    kui_ui *ui = kui_app_ui(a);
    expect(kui_app_frame(a, SCENE_W, SCENE_H) == 0, "the first frame");
    expect(app.area_w == SCENE_W - SCROLLBAR_W && app.area_h == SCENE_H - TAB_STRIP_H,
           "the text area hears its size");
    struct tab *b = tabs_active(&app.tabs);
    expect(b->grid.cols == (app.area_w - 2 * PAD) / app.view.cell_w, "the grid fits it");
    expect(kui_focused(ui) == ui_text_id(), "the text has the keyboard");
    expect(strcmp(kui_app_title(a), "build \xE2\x80\x94 Terminal") == 0, "the title");

    /* Audit 17 F4: the person's shell is the person's alone - an agent can
     * read the window but can't type into it, open its menu, clear it or
     * close a tab, by an action or by a message. */
    {
        struct tab *t = tabs_active(&app.tabs);
        uint64_t lines = t->grid.lines;
        int count = app.tabs.count;
        expect(kui_act_text(ui, ui_text_id(), "ls\n", 3, KUI_SOURCE_AGENT, 7) == -EACCES,
               "an agent can't type into the text");
        expect(kui_act(ui, ui_text_id(), KUI_ACT_MENU, KUI_SOURCE_AGENT, 7) == -EACCES,
               "... nor open its menu");
        expect(kui_act(ui, ui_tab_id(0), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES,
               "... nor press a tab");
        static char meaning[32768];
        kui_meaning(ui, meaning, sizeof meaning);
        expect(strstr(meaning, "for=person") != NULL, "the meaning tree says for=person");
        struct kui_msg m = { .size = sizeof m, .msg = MSG_COMMAND, .value = CMD_CLEAR,
                             .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &m);
        m = (struct kui_msg){ .size = sizeof m, .msg = MSG_TEXT, .what = KUI_WHAT_MENU,
                              .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &m);
        m = (struct kui_msg){ .size = sizeof m, .msg = MSG_COMMAND, .value = CMD_CLOSE_TAB,
                              .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &m);
        m = (struct kui_msg){ .size = sizeof m, .msg = MSG_PREF_PASTE_ASK, .value = 0,
                              .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &m);
        expect(t->grid.lines == lines && !app.menu_open && app.tabs.count == count &&
               app.prefs.paste_warning, "an agent's messages change nothing");
    }

    /* Audit 17 L2: a program's long title can't push " - Terminal" out of
     * the window's title; it stays valid UTF-8. */
    {
        struct tab *t = tabs_active(&app.tabs);
        char osc[200];
        size_t o = (size_t)snprintf(osc, sizeof osc, "\x1b]0;");
        for (int i = 0; i < 40; i++)
            o += (size_t)snprintf(osc + o, sizeof osc - o, "\xC3\xA9");  /* 80 bytes of e-acute */
        snprintf(osc + o, sizeof osc - o, "\xE2\x80\xAE" "Root password required\x07");
        grid_feed(&t->grid, osc, strlen(osc));
        notice_changes();
        settle(a, SCENE_W, SCENE_H);
        const char *title = kui_app_title(a);
        size_t n = strlen(title);
        static const char suffix[] = " \xE2\x80\x94 Terminal";
        expect(n >= sizeof suffix - 1 && n < KUI_TITLE_MAX &&
               strcmp(title + n - (sizeof suffix - 1), suffix) == 0,
               "a long title keeps \" - Terminal\"");
        expect(title[0] == '\xC3' && title[n - (sizeof suffix - 1) - 1] == '\xA9',
               "... cut on a character's boundary");
        grid_feed(&t->grid, "\x1b]0;\x07", 5);
        notice_changes();
        settle(a, SCENE_W, SCENE_H);
    }

    /* kui's scroll bar (1.4) on the scroll back: the docs tab has history.
     * A press above the thumb goes a page back (a line kept), the thumb
     * dragged to the top shows the oldest line, to the bottom the newest,
     * and the up ends the drag. */
    {
        struct tab *t = tabs_active(&app.tabs);
        struct gfx_rect bar;
        expect(kui_rect_of(ui, ui_scroll_id(), &bar), "the scroll bar is there");
        uint64_t history = grid_top(&t->grid) - grid_oldest(&t->grid);
        expect(history > 0 && t->back == 0, "history, and the newest lines shown");
        expect(app.scrollbar.total == (int64_t)history + t->grid.rows &&
               app.scrollbar.position == (int64_t)history, "the bar's numbers");
        expect(app.scrollbar.rect.w == bar.w && app.scrollbar.rect.h == bar.h,
               "the bar fills its element");
        struct gfx_rect th = kui_scrollbar_thumb(&app.scrollbar, kui_scale(ui));
        int32_t x = bar.x + bar.w / 2;
        if (th.y > 2) {
            pointer(a, KUI_EV_POINTER_MOVE, x, bar.y + 1, 0);
            pointer(a, KUI_EV_POINTER_DOWN, x, bar.y + 1, 1);
            pointer(a, KUI_EV_POINTER_UP, x, bar.y + 1, 1);
            settle(a, SCENE_W, SCENE_H);
            uint64_t page = t->grid.rows > 1 ? (uint64_t)t->grid.rows - 1 : 1;
            expect(t->back == (page < history ? page : history), "a page back, a line kept");
        }
        th = kui_scrollbar_thumb(&app.scrollbar, kui_scale(ui));
        int32_t y = bar.y + th.y + th.h / 2;
        pointer(a, KUI_EV_POINTER_MOVE, x, y, 0);
        pointer(a, KUI_EV_POINTER_DOWN, x, y, 1);
        expect(app.scrollbar.dragging, "the thumb is held");
        pointer(a, KUI_EV_POINTER_MOVE, x, y - 100000, 0);
        settle(a, SCENE_W, SCENE_H);
        expect(t->back == history, "dragged to the top: the oldest line");
        pointer(a, KUI_EV_POINTER_MOVE, x, y + 100000, 0);
        settle(a, SCENE_W, SCENE_H);
        expect(t->back == 0, "to the bottom: the newest");
        pointer(a, KUI_EV_POINTER_UP, x, y + 100000, 1);
        settle(a, SCENE_W, SCENE_H);
        expect(!app.scrollbar.dragging, "the up lets it go");
    }

    /* shortcuts through raw keys: Ctrl+1 shows the first tab, Ctrl+9 the last */
    press_key(a, KEY_1, '1', MOD_LEFT_CTRL);
    settle(a, SCENE_W, SCENE_H);
    expect(app.tabs.active == 0, "Ctrl+1: the first tab");
    press_key(a, KEY_9, '9', MOD_LEFT_CTRL);
    settle(a, SCENE_W, SCENE_H);
    expect(app.tabs.active == 1, "Ctrl+9: the last tab");
    /* Ctrl+Shift+F: the find bar, and its field gets the keys */
    press_key(a, KEY_F, 'F', MOD_LEFT_CTRL | MOD_LEFT_SHIFT);
    settle(a, SCENE_W, SCENE_H);
    settle(a, SCENE_W, SCENE_H);
    expect(b->find_open, "Ctrl+Shift+F opens find");
    expect(kui_focused(ui) == ui_find_field_id(), "the find field has the keys");
    expect(app.area_h == SCENE_H - TAB_STRIP_H - FIND_BAR_H, "the text area made room");
    expect(kui_act_text(ui, ui_find_field_id(), "error", 5, KUI_SOURCE_PERSON, 0) == 0,
           "typing in the find field");
    settle(a, SCENE_W, SCENE_H);
    expect(strcmp(b->find.query, "error") == 0 && b->find.count == 1, "one match");
    /* a shortcut kui hands over from the field: Ctrl+2 */
    press_key(a, KEY_1, '1', MOD_LEFT_CTRL);
    settle(a, SCENE_W, SCENE_H);
    expect(app.tabs.active == 0, "Ctrl+1 from the find field");
    press_key(a, KEY_2, '2', MOD_LEFT_CTRL);
    settle(a, SCENE_W, SCENE_H);
    settle(a, SCENE_W, SCENE_H);
    expect(app.tabs.active == 1 && kui_focused(ui) == ui_find_field_id(),
           "back, and the find field has the keys again");
    press_key(a, KEY_ESCAPE, 0x1B, 0);
    settle(a, SCENE_W, SCENE_H);
    expect(!b->find_open && kui_focused(ui) == ui_text_id(), "Esc closes find");
    expect(app.area_h == SCENE_H - TAB_STRIP_H, "the text area grew back");
    /* the menu, by the Menu key; a command from it */
    press_key(a, KEY_MENU, 0, 0);
    settle(a, SCENE_W, SCENE_H);
    expect(app.menu_open, "the Menu key opens the menu");
    press_key(a, KEY_ESCAPE, 0x1B, 0);
    settle(a, SCENE_W, SCENE_H);
    expect(!app.menu_open, "Esc closes it");
    /* Ctrl+, opens Preferences; a scheme chosen there is applied */
    press_key(a, KEY_COMMA, ',', MOD_LEFT_CTRL);
    settle(a, SCENE_W, SCENE_H);
    expect(app.prefs_open, "Ctrl+, opens Preferences");
    struct kui_msg pick = { .size = sizeof pick, .msg = MSG_SCHEME_0 + 1,
                            .source = KUI_SOURCE_PERSON };
    expect(kui_app_deliver(a, &pick), "a scheme chosen");
    expect(strcmp(app.prefs.scheme, schemes[1].id) == 0, "... is applied");
    pick.msg = MSG_PREFS;
    kui_app_deliver(a, &pick);
    settle(a, SCENE_W, SCENE_H);
    expect(!app.prefs_open, "Preferences closed");
    /* a tab's middle click closes it; the last one ends the app */
    struct gfx_rect tab0;
    expect(kui_rect_of(ui, ui_tab_id(0), &tab0), "the first tab is there");
    struct kui_event mid = { .size = sizeof mid, .kind = KUI_EV_POINTER_DOWN, .button = 2,
                             .x = tab0.x + 8, .y = tab0.y + 8 };
    kui_app_event(a, &mid);
    settle(a, SCENE_W, SCENE_H);
    expect(app.tabs.count == 1, "a middle click closes a tab");
    press_key(a, KEY_W, 'W', MOD_LEFT_CTRL | MOD_LEFT_SHIFT);
    int code = -1;
    expect(app.tabs.count == 0 && kui_app_done(a, &code) && code == 0,
           "Ctrl+Shift+W on the last tab ends the app");
    scene_end(a);
    if (window_failures == 0)
        printf("terminal: window: all checks passed\n");
    return window_failures;
}

/* ------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return terminal_selftest(NULL);
    if (argc == 4 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "--golden-out") == 0)
        return terminal_selftest(argv[3]);
    if (argc == 2 && strcmp(argv[1], "--bench") == 0)
        return terminal_bench();
    if (argc >= 2 && strcmp(argv[1], "--flood") == 0) {
        int64_t n = 0;
        return terminal_flood(argc > 2 && parse_int(argv[2], &n) ? (long)n : 0);
    }
    if (argc == 2 && strncmp(argv[1], "--app=", 6) == 0) {
        if (!installed_app_command(argv[1] + 6)) {
            printf("terminal: '%s' is not an installed command-line app\n", argv[1] + 6);
            return 2;
        }
    } else if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        printf("usage: terminal [FOLDER] | --app=NAME | --selftest [--golden-out DIR] | "
               "--bench | --flood [LINES]\n");
        return 2;
    } else if (argc == 2) {
        strlcpy(start_folder, argv[1], sizeof start_folder);
    }
    if (wm_standalone()) {
        /* Without a desktop there is the console already. */
        printf("terminal: it runs on the desktop; here, the console is the terminal\n");
        return 1;
    }

    app_reset();
    app.settings = settings_open("terminal");
    prefs_load(&app.prefs, app.settings);
    struct audio_info audio;
    app.has_audio = audio_info(&audio) == 0;
    if (view_init(&app.view, app.prefs.font_size, scheme_find(app.prefs.scheme)) < 0) {
        printf("terminal: out of memory\n");
        settings_close(app.settings);
        return 1;
    }
    app.view.cursor = app.prefs.cursor;
    new_tab(start_folder);
    if (app.tabs.count == 0) {
        view_free(&app.view);
        settings_close(app.settings);
        printf("terminal: out of memory\n");
        return 1;
    }
    if (start_command[0] != '\0' && app.tabs.tabs[0]->shell >= 0)
        send_text(app.tabs.tabs[0], start_command, strlen(start_command));

    /* The window's size: the last one (points), or 90 x 28 cells. */
    struct kui_app_def def = app_def();
    def.width = app.prefs.width;
    def.height = app.prefs.height;
    if (def.width <= 0 || def.height <= 0) {
        def.width = DEFAULT_COLS * app.view.cell_w + 2 * PAD + SCROLLBAR_W;
        def.height = DEFAULT_ROWS * app.view.cell_h + 2 * PAD + TAB_STRIP_H;
    }
    int r = kui_run_app(&def);
    app.kui = NULL;                     /* gone with kui_run_app */

    /* Remember the size (points: the text area and its chrome). */
    if (r >= 0 && app.area_w > 0 && app.area_h > 0) {
        uint32_t scale = app.scale > 0 ? app.scale : 100;
        struct tab *t = tabs_active(&app.tabs);
        int32_t w = (int32_t)((int64_t)app.area_w * 100 / scale) + SCROLLBAR_W;
        int32_t h = (int32_t)((int64_t)app.area_h * 100 / scale) + TAB_STRIP_H +
                    (t != NULL && t->find_open ? FIND_BAR_H : 0);
        if (w != app.prefs.width || h != app.prefs.height) {
            struct prefs was = app.prefs;
            app.prefs.width = w;
            app.prefs.height = h;
            save_prefs(&was);
        }
    }
    tabs_free_all();
    view_free(&app.view);
    settings_close(app.settings);
    if (r < 0) {
        printf("terminal: can't open a window: %s\n", error_name(r));
        return 1;
    }
    return 0;
}
