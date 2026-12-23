/*
 * main.c - the Terminal window. See terminal.h and app.h.
 *
 *     terminal              a shell in your home folder
 *     terminal /disk/docs   ... starting in that folder
 *     terminal --selftest   check the models and the window's pictures
 *                           (selftest.c; --golden-out DIR saves them)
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
 *
 * RAW MODE: the keys go to the kernel as key events either way, and the
 * terminal's console mode (proc/console_mode.h) decides what they become:
 * arrows and function keys as escape sequences, Enter as '\r' or '\n',
 * Ctrl+C as an interrupt or a byte. The window only needs the mode for
 * Ctrl+V (reads_raw).
 *   Ctrl+Shift+A                      select all
 *   Ctrl+Shift+F                      find (Enter: the match above,
 *                                     Shift+Enter: below; Esc closes)
 *   Ctrl+= / Ctrl+- / Ctrl+0          bigger / smaller / default text
 *   Ctrl+,                            preferences
 *   Menu key, Shift+F10               the menu
 *   Shift+Page Up / Down              scroll back / forward by a page
 *   Shift+Home / End                  to the oldest line / back to the end
 *   Ctrl+Shift+Up / Down              scroll by a line
 * MOUSE
 *   wheel                             scroll back
 *   drag                              select (past the top or bottom: the
 *                                     text scrolls along)
 *   double-click / triple-click       a word / a line (drag on: more)
 *   Shift+click                       extend the selection to there
 *   right-click                       the menu (or, in Preferences: copy
 *                                     the selection, or paste)
 *   on a tab: click shows it, middle-click or its x closes it; "+" or a
 *   double-click on the strip opens one
 *
 * `exit` (or closing the tab) ends that tab's shell, and its programs are
 * stopped; the window closes with its last tab.
 *
 * KEEPING UP WITH A FLOOD of output: shell output is taken in batches
 * (READ_BUDGET bytes, then a frame is drawn), window events always come
 * first (wm_wait_event_any returns those before more output), and only
 * the rows that changed are drawn (view.c). So keys, scrolling and
 * closing work while a program prints as fast as it can.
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
#define DOUBLE_CLICK_MS 400
#define BEEP_FRAMES   (48000 / 12)  /* about 80 ms                         */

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
    snprintf(start_command, sizeof start_command, "run %s\n", conf.terminal);
    return true;
}

static uint64_t last_search_ms;

/* ------------------------------------------------------------ helpers -- */

struct gfx_surface *app_surface(void)
{
    return app.scene != NULL ? app.scene : wm_window_surface(app.window);
}

static struct gfx_surface *surface(void)
{
    return app_surface();
}

struct gfx_rect app_text_area(void)
{
    struct tab *t = tabs_active(&app.tabs);
    return view_text_area(surface(), t != NULL && t->find_open);
}

void app_notice(const char *text)
{
    strlcpy(app.notice, text, sizeof app.notice);
    app.notice_until = uptime_ms() + NOTICE_MS;
    app.dirty_all = true;
}

/* The grid size that fits a tab (its find bar takes some height). */
static void fit_tab(struct tab *t)
{
    struct gfx_rect area = view_text_area(surface(), t->find_open);
    int32_t cols = (area.w - 2 * PAD) / app.view.cell_w;
    int32_t rows = (area.h - 2 * PAD) / app.view.cell_h;
    if (cols < 1)
        cols = 1;
    if (rows < 1)
        rows = 1;
    if (cols != t->grid.cols || rows != t->grid.rows)
        grid_resize(&t->grid, cols, rows);
}

static void fit_all(void)
{
    for (int i = 0; i < app.tabs.count; i++)
        fit_tab(app.tabs.tabs[i]);
    view_invalidate(&app.view);
    app.dirty_all = true;
}

static uint64_t max_back(const struct tab *t)
{
    return grid_top(&t->grid) - grid_oldest(&t->grid);
}

static uint64_t view_top(struct tab *t)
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
    app.dirty_text = true;
}

/* Show `line` (a find match): scroll so it is a third of the way down. */
static void scroll_to_line(struct tab *t, uint64_t line)
{
    uint64_t top = view_top(t);
    if (line >= top && line < top + (uint64_t)t->grid.rows)
        return;
    uint64_t want = line > (uint64_t)t->grid.rows / 3 ? line - (uint64_t)t->grid.rows / 3 : 0;
    if (want < grid_oldest(&t->grid))
        want = grid_oldest(&t->grid);
    t->back = want < grid_top(&t->grid) ? grid_top(&t->grid) - want : 0;
    view_top(t);                        /* (clamps) */
    app.dirty_text = true;
}

/* The cell under a point of the window (clamped to the text). `round`:
 * to the nearest cell edge (where a character selection starts), else
 * the cell the point is in. */
static struct grid_pos cell_at(struct tab *t, int32_t x, int32_t y, bool round)
{
    struct gfx_rect area = app_text_area();
    int32_t dx = x - area.x - PAD + (round ? app.view.cell_w / 2 : 0);
    int32_t col = dx < 0 ? 0 : dx / app.view.cell_w;
    int32_t dy = y - area.y - PAD;
    int32_t row = dy < 0 ? 0 : dy / app.view.cell_h;
    if (col > t->grid.cols)
        col = t->grid.cols;
    if (!round && col >= t->grid.cols)
        col = t->grid.cols - 1;
    if (row >= t->grid.rows)
        row = t->grid.rows - 1;
    return (struct grid_pos){ view_top(t) + (uint64_t)row, col };
}

static void update_title(void)
{
    struct tab *t = tabs_active(&app.tabs);
    char label[64], title[96];
    if (t == NULL) {
        strlcpy(title, "Terminal", sizeof title);
    } else {
        tab_label(t, label, sizeof label);
        if (strcmp(label, "Terminal") == 0)
            strlcpy(title, "Terminal", sizeof title);
        else
            snprintf(title, sizeof title, "%s \xE2\x80\x94 Terminal", label);
    }
    if (app.window != NULL)
        wm_window_set_title(app.window, title);
}

/* ------------------------------------------------------------- tabs -- */

static void tab_destroy(struct tab *t)
{
    if (t == NULL)
        return;
    /* Closing the handle hangs up: the shell ends, its programs stop. */
    if (t->shell >= 0)
        handle_close(t->shell);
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
    struct gfx_rect area = view_text_area(surface(), false);
    int32_t cols = (area.w - 2 * PAD) / app.view.cell_w;
    int32_t rows = (area.h - 2 * PAD) / app.view.cell_h;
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
        app.dirty_all = true;
        return;
    }
    tabs_add(&app.tabs, t);
    view_invalidate(&app.view);
    app.dirty_all = true;
    update_title();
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
    if (app.tabs.count == 0)
        app.quit = true;
    app.find_focus = false;
    app.hot = app.pressed = HOT_NONE;
    view_invalidate(&app.view);
    app.dirty_all = true;
    if (!app.quit)
        update_title();
}

static void activate(int index)
{
    if (index < 0 || index >= app.tabs.count || index == app.tabs.active)
        return;
    tabs_activate(&app.tabs, index);
    struct tab *t = tabs_active(&app.tabs);
    app.find_focus = t->find_open;
    view_invalidate(&app.view);
    app.dirty_all = true;
    update_title();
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
    if (!keep) {
        t->selected = false;
        app.dirty_text = true;
    }
}

static void send_text(struct tab *t, const char *text, size_t length)
{
    while (length > 0 && t->shell >= 0) {
        long taken = terminal_write(t->shell, text, length, TERMINAL_INPUT_TEXT);
        if (taken <= 0)
            return;                     /* full: the rest is dropped */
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

static void paste(struct tab *t)
{
    if (t->ended || t->shell < 0)
        return;
    size_t length;
    char *text = clipboard_get_text(&length, NULL);
    if (text == NULL)
        return;
    /* Windows line ends become plain ones; a pasted line ends with Enter
     * (the kernel makes it '\r' for a program that wants Enter so). */
    size_t n = 0;
    for (size_t i = 0; i < length; i++)
        if (text[i] != '\r')
            text[n++] = text[i];
    send_text(t, text, n);
    free(text);
    t->back = 0;
    app.dirty_text = true;
}

/* ------------------------------------------------------------- find -- */

static void find_search(struct tab *t, bool pick)
{
    finder_run(&t->find, &t->grid);
    last_search_ms = uptime_ms();
    if (pick) {
        /* Start from the bottom of what is shown, going up. */
        finder_pick_near(&t->find, view_top(t) + (uint64_t)t->grid.rows - 1, t->grid.cols);
        if (t->find.current >= 0)
            scroll_to_line(t, finder_current_line(&t->find, t->grid.cols));
    }
    app.dirty_all = true;
}

static void find_open(struct tab *t)
{
    if (!t->find_open) {
        t->find_open = true;
        fit_tab(t);
        if (t->find.query[0] != '\0')
            find_search(t, true);
    }
    /* Everything in the field selected: typing replaces it. */
    t->find_anchor = 0;
    t->find_cursor = strlen(t->find.query);
    app.find_focus = true;
    view_invalidate(&app.view);
    app.dirty_all = true;
}

static void find_close(struct tab *t)
{
    t->find_open = false;
    app.find_focus = false;
    fit_tab(t);
    view_invalidate(&app.view);
    app.dirty_all = true;
}

static void find_step(struct tab *t, int direction)
{
    if (finder_stale(&t->find, &t->grid))
        finder_run(&t->find, &t->grid);
    finder_step(&t->find, direction);
    if (t->find.current >= 0)
        scroll_to_line(t, finder_current_line(&t->find, t->grid.cols));
    app.dirty_all = true;
}

static size_t utf8_back(const char *s, size_t at)
{
    while (at > 0 && ((unsigned char)s[--at] & 0xC0) == 0x80)
        ;
    return at;
}

static size_t utf8_forward(const char *s, size_t at)
{
    size_t length = strlen(s);
    if (at >= length)
        return length;
    at++;
    while (at < length && ((unsigned char)s[at] & 0xC0) == 0x80)
        at++;
    return at;
}

/* Put `text` in place of the field's selection. */
static void field_insert(struct tab *t, const char *text, size_t n)
{
    char *q = t->find.query;
    size_t a = t->find_anchor < t->find_cursor ? t->find_anchor : t->find_cursor;
    size_t b = t->find_anchor < t->find_cursor ? t->find_cursor : t->find_anchor;
    size_t length = strlen(q);
    if (length - (b - a) + n + 1 > FIND_QUERY_MAX)
        return;
    memmove(q + a + n, q + b, length - b + 1);
    memcpy(q + a, text, n);
    t->find_cursor = t->find_anchor = a + n;
}

/* A key while the find field has the keyboard. True if it was used. */
static bool find_key(struct tab *t, const struct input_event *e)
{
    bool shift = (e->modifiers & MOD_SHIFT) != 0;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    char *q = t->find.query;
    size_t length = strlen(q);
    bool changed = false;
    switch (e->key) {
    case KEY_ESCAPE:
        find_close(t);
        return true;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        find_step(t, shift ? 1 : -1);   /* Enter: up (older); Shift: down */
        return true;
    case KEY_UP:
        find_step(t, -1);
        return true;
    case KEY_DOWN:
        find_step(t, 1);
        return true;
    case KEY_TAB:
        app.find_focus = false;         /* back to the shell */
        app.dirty_all = true;
        return true;
    case KEY_LEFT:
        t->find_cursor = utf8_back(q, t->find_cursor);
        if (!shift)
            t->find_anchor = t->find_cursor;
        break;
    case KEY_RIGHT:
        t->find_cursor = utf8_forward(q, t->find_cursor);
        if (!shift)
            t->find_anchor = t->find_cursor;
        break;
    case KEY_HOME:
        t->find_cursor = 0;
        if (!shift)
            t->find_anchor = 0;
        break;
    case KEY_END:
        t->find_cursor = length;
        if (!shift)
            t->find_anchor = length;
        break;
    case KEY_BACKSPACE:
    case KEY_DELETE:
        if (t->find_anchor == t->find_cursor) {
            if (e->key == KEY_BACKSPACE)
                t->find_anchor = utf8_back(q, t->find_cursor);
            else
                t->find_anchor = utf8_forward(q, t->find_cursor);
        }
        field_insert(t, "", 0);
        changed = true;
        break;
    default:
        if (ctrl && e->key == KEY_A) {
            t->find_anchor = 0;
            t->find_cursor = length;
            break;
        }
        if (ctrl && e->key == KEY_V) {
            size_t n;
            char *text = clipboard_get_text(&n, NULL);
            if (text != NULL) {
                /* One line of it, without control characters. */
                size_t k = 0;
                while (k < n && text[k] != '\n' && text[k] != '\r' && k < FIND_QUERY_MAX - 1)
                    k++;
                field_insert(t, text, k);
                free(text);
                changed = true;
            }
            break;
        }
        if (ctrl || (e->modifiers & MOD_LEFT_ALT) || e->codepoint < 0x20 ||
            e->codepoint == 0x7F)
            return false;               /* not for the field */
        char utf8[4];
        size_t n = gfx_utf8_encode(e->codepoint, utf8);
        if (n > 0) {
            field_insert(t, utf8, n);
            changed = true;
        }
        break;
    }
    if (changed)
        find_search(t, true);
    app.dirty_all = true;
    return true;
}

/* ---------------------------------------------------------- commands -- */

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
}

static void open_files_here(struct tab *t)
{
    if (t->grid.cwd[0] != '/')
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
}

void app_command(enum command command)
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
        if (t != NULL) {
            tab_select_all(t);
            app.dirty_text = true;
        }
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
            app.dirty_all = true;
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
        menu_close();
        dialog_open();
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

void app_apply_prefs(const struct prefs *p)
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
    app.view.cursor_on = true;
    app.blink_at = uptime_ms() + BLINK_MS;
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
    app.dirty_all = true;
    save_prefs(&was);
}

/* -------------------------------------------------------------- bell -- */

static int16_t beep[BEEP_FRAMES * 2];
static bool beep_made;

static void ring(void)
{
    uint64_t now = uptime_ms();
    if (app.prefs.bell_flash) {
        app.flash_until = now + FLASH_MS;
        app.dirty_all = true;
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

/* ------------------------------------------------------------- input -- */

static bool is_modifier(uint16_t key)
{
    return key == KEY_LEFT_SHIFT || key == KEY_RIGHT_SHIFT || key == KEY_LEFT_CTRL ||
           key == KEY_RIGHT_CTRL || key == KEY_LEFT_ALT || key == KEY_RIGHT_ALT ||
           key == KEY_LEFT_SUPER || key == KEY_RIGHT_SUPER;
}

/* The menu at the cursor (Menu key, Shift+F10). */
static void menu_at_cursor(struct tab *t)
{
    struct gfx_rect area = app_text_area();
    int32_t x = area.x + PAD + t->grid.col * app.view.cell_w;
    int64_t row = (int64_t)(grid_top(&t->grid) + (uint64_t)t->grid.row) - (int64_t)view_top(t);
    if (row < 0 || row >= t->grid.rows)
        row = t->grid.rows / 2;
    menu_open(x, area.y + PAD + (int32_t)(row + 1) * app.view.cell_h);
}

static void on_key(const struct input_event *e)
{
    if (dialog_is_open()) {
        dialog_key(e);
        return;
    }
    if (menu_is_open()) {
        menu_key(e);
        return;
    }
    if (e->action == KEY_ACTION_RELEASE)
        return;
    struct tab *t = tabs_active(&app.tabs);
    if (t == NULL)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;
    bool alt = (e->modifiers & MOD_ALT) != 0;

    /* Tabs. */
    if (ctrl && shift && !alt && e->key == KEY_T) {
        app_command(CMD_NEW_TAB);
        return;
    }
    if (ctrl && shift && !alt && e->key == KEY_W) {
        app_command(CMD_CLOSE_TAB);
        return;
    }
    if (ctrl && !alt && e->key == KEY_TAB) {
        tabs_cycle(&app.tabs, shift ? -1 : 1);
        int index = app.tabs.active;
        app.tabs.active = -1;           /* (so activate() sees a change) */
        activate(index);
        return;
    }
    if (ctrl && !shift && !alt && (e->key == KEY_PAGE_UP || e->key == KEY_PAGE_DOWN)) {
        int index = app.tabs.active + (e->key == KEY_PAGE_DOWN ? 1 : -1);
        activate((index + app.tabs.count) % app.tabs.count);
        return;
    }
    if (ctrl && !shift && !alt && e->key >= KEY_1 && e->key <= KEY_9) {
        int index = e->key == KEY_9 ? app.tabs.count - 1 : (int)(e->key - KEY_1);
        activate(index);
        return;
    }
    /* Copy, paste, select, find. */
    if (ctrl && !alt && e->key == KEY_C && (shift || t->selected)) {
        copy_selection(t, false);
        return;
    }
    if ((ctrl && !alt && e->key == KEY_V && !(app.find_focus && t->find_open) &&
         (shift || !reads_raw(t))) ||
        (shift && !ctrl && e->key == KEY_INSERT)) {
        paste(t);
        return;
    }
    if (ctrl && shift && !alt && e->key == KEY_A) {
        app_command(CMD_SELECT_ALL);
        return;
    }
    if (ctrl && shift && !alt && e->key == KEY_F) {
        find_open(t);
        return;
    }
    /* Text size, preferences, the menu. */
    if (ctrl && !alt && (e->key == KEY_EQUAL || e->key == KEY_KP_PLUS)) {
        app_command(CMD_FONT_BIGGER);
        return;
    }
    if (ctrl && !alt && (e->key == KEY_MINUS || e->key == KEY_KP_MINUS)) {
        app_command(CMD_FONT_SMALLER);
        return;
    }
    if (ctrl && !shift && !alt && e->key == KEY_0) {
        app_command(CMD_FONT_RESET);
        return;
    }
    if (ctrl && !alt && e->key == KEY_COMMA) {
        app_command(CMD_PREFERENCES);
        return;
    }
    if (e->key == KEY_MENU || (shift && !ctrl && e->key == KEY_F10)) {
        menu_at_cursor(t);
        return;
    }
    /* Scrolling. */
    int64_t page = t->grid.rows > 1 ? t->grid.rows - 1 : 1;
    if (shift && !ctrl && (e->key == KEY_PAGE_UP || e->key == KEY_PAGE_DOWN)) {
        scroll_by(t, e->key == KEY_PAGE_UP ? page : -page);
        return;
    }
    if (shift && !ctrl && (e->key == KEY_HOME || e->key == KEY_END)) {
        if (e->key == KEY_HOME)
            t->back = max_back(t);
        else
            t->back = 0;
        app.dirty_text = true;
        return;
    }
    if (ctrl && shift && (e->key == KEY_UP || e->key == KEY_DOWN)) {
        scroll_by(t, e->key == KEY_UP ? 1 : -1);
        return;
    }
    /* The find field, when it has the keyboard. */
    if (t->find_open && app.find_focus && find_key(t, e))
        return;
    if (is_modifier(e->key) || t->ended || t->shell < 0)
        return;                         /* nothing to type into */

    /* Typing: back to the bottom, the selection goes. */
    if (t->back != 0 || t->selected) {
        t->back = 0;
        t->selected = false;
        app.dirty_text = true;
    }
    app.view.cursor_on = true;
    app.blink_at = uptime_ms() + BLINK_MS;
    struct input_event key = *e;
    terminal_write(t->shell, &key, sizeof key, TERMINAL_INPUT_KEYS);
}

static void set_hot(enum hot hot, int index)
{
    if (hot != app.hot || index != app.hot_index) {
        /* Only the strip, the find bar and the scroll bar show it. */
        if (hot != HOT_TEXT || app.hot != HOT_TEXT)
            app.dirty_all = true;
        app.hot = hot;
        app.hot_index = index;
    }
}

/* Extend the selection to the pointer while the left button is held. */
static void drag_select(struct tab *t, int32_t x, int32_t y)
{
    struct grid_pos at = cell_at(t, x, y, t->unit == SELECT_CHARS);
    tab_select_to(t, at);
    app.dirty_text = true;
}

static void on_left_down(struct tab *t, int32_t x, int32_t y, bool shift)
{
    app.pressed = app.hot;
    app.pressed_index = app.hot_index;
    switch (app.hot) {
    case HOT_TAB:
        activate(app.hot_index);
        break;
    case HOT_STRIP: {
        uint64_t now = uptime_ms();
        if (now - app.last_click_ms < DOUBLE_CLICK_MS && app.click_count == -1)
            new_tab_here();
        app.last_click_ms = now;
        app.click_count = -1;           /* (a click on the strip) */
        break;
    }
    case HOT_FIND_FIELD: {
        app.find_focus = true;
        size_t at = look_field_offset(chrome_find_field(), t->find.query,
                                      strlen(t->find.query), t->find_cursor, x);
        t->find_cursor = at;
        if (!shift)
            t->find_anchor = at;
        break;
    }
    case HOT_SCROLLBAR: {
        enum look_scroll_part part = look_scrollbar_hit(&app.scrollbar, x, y);
        app.scrollbar.hot = part;
        if (part == LOOK_SCROLL_THUMB) {
            app.thumb_grab = y - look_scrollbar_thumb(&app.scrollbar).y;
        } else if (part != LOOK_SCROLL_NONE) {
            int64_t page = t->grid.rows > 1 ? t->grid.rows - 1 : 1;
            scroll_by(t, part == LOOK_SCROLL_PAGE_BACK ? page : -page);
        }
        break;
    }
    case HOT_TEXT: {
        app.find_focus = false;
        uint64_t now = uptime_ms();
        struct grid_pos at = cell_at(t, x, y, false);
        bool again = now - app.last_click_ms < DOUBLE_CLICK_MS && app.click_count > 0 &&
                     at.line == app.last_click_at.line &&
                     (at.col - app.last_click_at.col <= 1 && app.last_click_at.col - at.col <= 1);
        app.click_count = again && app.click_count < 3 ? app.click_count + 1 : 1;
        app.last_click_ms = now;
        app.last_click_at = at;
        if (shift && t->selected && app.click_count == 1) {
            /* Shift+click: the selection ends here now. */
            t->selecting = true;
            tab_select_to(t, cell_at(t, x, y, t->unit == SELECT_CHARS));
        } else {
            enum select_unit unit = app.click_count == 3 ? SELECT_LINES
                                  : app.click_count == 2 ? SELECT_WORDS : SELECT_CHARS;
            tab_select_start(t, cell_at(t, x, y, unit == SELECT_CHARS), unit);
        }
        app.dirty_all = true;
        break;
    }
    default:
        break;
    }
    app.dirty_all = true;
}

static void on_left_up(struct tab *t, int32_t x, int32_t y)
{
    enum hot was = app.pressed;
    int index = app.pressed_index;
    app.pressed = HOT_NONE;
    app.autoscroll = 0;
    int hit_index;
    enum hot now = chrome_hit(x, y, &hit_index);
    bool same = now == was && hit_index == index;
    switch (was) {
    case HOT_TAB_CLOSE:
        if (same)
            close_tab(index);
        break;
    case HOT_NEW_TAB:
        if (same)
            new_tab_here();
        break;
    case HOT_FIND_CASE:
        if (same) {
            t->find.match_case = !t->find.match_case;
            find_search(t, true);
        }
        break;
    case HOT_FIND_UP:
        if (same)
            find_step(t, -1);
        break;
    case HOT_FIND_DOWN:
        if (same)
            find_step(t, 1);
        break;
    case HOT_FIND_CLOSE:
        if (same)
            find_close(t);
        break;
    default:
        break;
    }
    if (t != NULL && t->selecting) {
        t->selecting = false;
        if (t->selected && app.prefs.copy_on_select)
            copy_selection(t, true);
    }
    app.dirty_all = true;
}

static void on_pointer(const struct input_event *e)
{
    int32_t x = e->x, y = e->y;
    app.mouse_x = x;
    app.mouse_y = y;
    app.buttons = e->buttons;
    if (dialog_is_open()) {
        dialog_pointer(e, x, y);
        return;
    }
    if (menu_is_open()) {
        menu_pointer(e, x, y);
        return;
    }
    struct tab *t = tabs_active(&app.tabs);
    if (t == NULL)
        return;
    uint32_t down = e->changed & e->buttons;
    uint32_t up = e->changed & ~e->buttons;

    /* Where the pointer is - unless a button is held on something. */
    int index;
    enum hot hot = chrome_hit(x, y, &index);
    if (app.pressed == HOT_NONE || down)
        set_hot(hot, index);
    /* The part under the pointer - but not while the thumb is held: the
     * drag below needs to know it is the thumb that is being moved, even
     * once the pointer has left it. */
    if (app.hot == HOT_SCROLLBAR && app.pressed != HOT_SCROLLBAR) {
        enum look_scroll_part part = look_scrollbar_hit(&app.scrollbar, x, y);
        if (part != app.scrollbar.hot) {
            app.scrollbar.hot = part;
            app.dirty_all = true;
        }
    }

    if (e->wheel != 0) {
        if (y >= TAB_STRIP_H) {
            scroll_by(t, (int64_t)e->wheel * WHEEL_LINES);
        } else {
            /* On the strip: the wheel goes through the tabs. */
            activate((app.tabs.active - e->wheel % app.tabs.count + app.tabs.count) %
                     app.tabs.count);
        }
        return;
    }
    if (down & BUTTON_LEFT) {
        on_left_down(t, x, y, (e->modifiers & MOD_SHIFT) != 0);
        return;
    }
    if (down & BUTTON_MIDDLE) {
        if (hot == HOT_TAB || hot == HOT_TAB_CLOSE)
            close_tab(index);
        return;
    }
    if (down & BUTTON_RIGHT) {
        if (hot == HOT_TAB || hot == HOT_TAB_CLOSE)
            activate(index);
        if (app.prefs.right_click == RIGHT_CLICK_COPY_PASTE && hot == HOT_TEXT) {
            if (t->selected)
                copy_selection(t, false);
            else
                paste(t);
        } else {
            menu_open(x, y);
        }
        return;
    }
    if (up & BUTTON_LEFT) {
        on_left_up(t, x, y);
        return;
    }
    /* Moving with the left button held. */
    if (!(e->buttons & BUTTON_LEFT))
        return;
    if (app.pressed == HOT_SCROLLBAR && app.scrollbar.hot == LOOK_SCROLL_THUMB) {
        int64_t position = look_scrollbar_position_at(&app.scrollbar, y - app.thumb_grab);
        uint64_t history = max_back(t);
        uint64_t p = position < 0 ? 0 : (uint64_t)position;
        t->back = p > history ? 0 : history - p;
        app.dirty_all = true;
        return;
    }
    if (app.pressed == HOT_FIND_FIELD) {
        t->find_cursor = look_field_offset(chrome_find_field(), t->find.query,
                                           strlen(t->find.query), t->find_cursor, x);
        app.dirty_all = true;
        return;
    }
    if (app.pressed == HOT_TEXT && t->selecting) {
        /* Past the top or bottom: scroll (and keep scrolling on a timer
         * while the pointer stays there - see the main loop). */
        struct gfx_rect area = app_text_area();
        app.autoscroll = y < area.y ? 1 : y >= area.y + area.h ? -1 : 0;
        drag_select(t, x, y);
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
    if (t == tabs_active(&app.tabs)) {
        app.dirty_text = true;
        app.view.cursor_on = true;
        app.blink_at = uptime_ms() + BLINK_MS;
    }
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
            app.dirty_all = true;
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

/* ------------------------------------------------------------ drawing -- */

static int64_t drawn_position = -1, drawn_total = -1;
static enum look_scroll_part drawn_part;

static void render(void)
{
    struct gfx_surface *s = surface();
    struct tab *t = tabs_active(&app.tabs);
    uint64_t now = uptime_ms();
    bool flashing = now < app.flash_until;
    bool overlay = menu_is_open() || dialog_is_open() || flashing ||
                   (app.notice[0] != '\0' && now < app.notice_until);
    bool full = app.dirty_all || overlay;
    if (full)
        view_invalidate(&app.view);
    app.view.focused = app.focused && !(t != NULL && t->find_open && app.find_focus);

    /* Find: search again when the text changed (not too often while a
     * program prints: a few times a second is plenty for the count). */
    if (t != NULL && t->find_open && t->find.query[0] != '\0' &&
        finder_stale(&t->find, &t->grid) && now - last_search_ms >= FIND_EVERY_MS) {
        find_search(t, false);
        full = true;
        view_invalidate(&app.view);
    }

    struct gfx_rect area = app_text_area();
    struct gfx_rect rects[16];
    size_t count = 0;
    if (t != NULL)
        count = view_draw_text(&app.view, s, area, t, view_top(t), rects, 16);
    else
        gfx_fill_rect(s, area, LOOK_EDITOR);

    chrome_update_scrollbar();
    bool bar_changed = app.scrollbar.position != drawn_position ||
                       app.scrollbar.total != drawn_total || app.scrollbar.hot != drawn_part;
    if (full || bar_changed) {
        chrome_draw_scrollbar(s);
        drawn_position = app.scrollbar.position;
        drawn_total = app.scrollbar.total;
        drawn_part = app.scrollbar.hot;
        if (!full && count < 16)
            rects[count++] = app.scrollbar.rect;
    }
    if (full) {
        chrome_draw_tabs(s);
        chrome_draw_find(s);
        if (flashing) {
            gfx_set_clip(s, area);
            gfx_fill_rect(s, area, gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
            gfx_reset_clip(s);
        }
        chrome_draw_notice(s);
        menu_draw(s);
        dialog_draw(s);
        if (app.window != NULL)
            wm_window_present(app.window, NULL, 0);
    } else if (count > 0 && app.window != NULL) {
        wm_window_present(app.window, rects, count);
    }
    app.dirty_all = false;
    app.dirty_text = false;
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
    struct gfx_rect area = view_text_area(surface(), false);
    if (grid_init(&t->grid, (area.w - 2 * PAD) / app.view.cell_w,
                  (area.h - 2 * PAD) / app.view.cell_h, GRID_HISTORY_MIN) < 0) {
        free(t);
        return NULL;
    }
    grid_feed(&t->grid, bytes, strlen(bytes));
    return t;
}

static void scene_end(void)
{
    menu_close();
    dialog_close();
    while (app.tabs.count > 0)
        tab_destroy(tabs_remove(&app.tabs, app.tabs.count - 1));
    view_free(&app.view);
    app.scene = NULL;
}

int terminal_scene(int which, struct gfx_surface *s)
{
    static const char home[] =
        "\x1b]7;file://kovalen/home/ana\x07"
        "ana@kovalen:~$ ";
    char docs[4096];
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
    memset(s, 0, sizeof *s);
    uint32_t *pixels = calloc((size_t)SCENE_W * SCENE_H, sizeof *pixels);
    if (pixels == NULL || !gfx_surface_init(s, pixels, SCENE_W, SCENE_H, SCENE_W)) {
        free(pixels);
        return -ENOMEM;
    }
    memset(&app, 0, sizeof app);
    app.scene = s;
    prefs_defaults(&app.prefs);
    if (view_init(&app.view, app.prefs.font_size, scheme_find(app.prefs.scheme)) < 0) {
        app.scene = NULL;
        free(pixels);
        s->pixels = NULL;
        return -ENOMEM;
    }
    app.view.cursor = app.prefs.cursor;
    app.tabs.active = -1;
    app.focused = app.visible = true;
    app.hot = app.pressed = HOT_NONE;
    struct tab *a = scene_tab(home), *b = scene_tab(docs);
    if (a == NULL || b == NULL || !tabs_add(&app.tabs, a) || !tabs_add(&app.tabs, b)) {
        if (a != NULL && (app.tabs.count == 0 || app.tabs.tabs[0] != a))
            tab_destroy(a);
        if (b != NULL && (app.tabs.count < 2 || app.tabs.tabs[1] != b))
            tab_destroy(b);
        scene_end();
        free(pixels);
        s->pixels = NULL;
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
    switch (which) {
    case SCENE_FIND:
        find_open(b);
        field_insert(b, "error", 5);
        find_search(b, true);
        break;
    case SCENE_MENU:
        menu_open(260, 150);
        break;
    case SCENE_PREFS:
        dialog_open();
        break;
    default:
        break;
    }
    app.dirty_all = true;
    render();
    scene_end();
    return 0;
}

/* ------------------------------------------------------------- main -- */

/* How long the loop may sleep: until the next timer is due. */
static uint64_t next_timeout(void)
{
    uint64_t now = uptime_ms();
    uint64_t wake = UINT64_MAX;
    struct tab *t = tabs_active(&app.tabs);
#define AT(when) do { if ((when) < wake) wake = (when); } while (0)
    if (app.focused && app.prefs.cursor_blink && t != NULL && !t->ended)
        AT(app.blink_at);
    if (app.flash_until > 0)
        AT(app.flash_until);
    if (app.notice[0] != '\0')
        AT(app.notice_until);
    if (app.autoscroll != 0)
        AT(now + AUTOSCROLL_MS);
    if (t != NULL && t->find_open && t->find.query[0] != '\0' && finder_stale(&t->find, &t->grid))
        AT(last_search_ms + FIND_EVERY_MS);
    if (app.child_count > 0)
        AT(now + 2000);                 /* collect Files windows that ended */
#undef AT
    if (wake == UINT64_MAX)
        return TIMEOUT_FOREVER;
    return wake > now ? wake - now : 0;
}

static void on_timers(void)
{
    uint64_t now = uptime_ms();
    struct tab *t = tabs_active(&app.tabs);
    if (app.focused && app.prefs.cursor_blink && now >= app.blink_at) {
        app.view.cursor_on = !app.view.cursor_on;
        app.blink_at = now + BLINK_MS;
        app.dirty_text = true;
    }
    if (app.flash_until > 0 && now >= app.flash_until) {
        app.flash_until = 0;
        app.dirty_all = true;
    }
    if (app.notice[0] != '\0' && now >= app.notice_until) {
        app.notice[0] = '\0';
        app.dirty_all = true;
    }
    if (app.autoscroll != 0 && t != NULL && t->selecting && (app.buttons & BUTTON_LEFT)) {
        scroll_by(t, app.autoscroll);
        drag_select(t, app.mouse_x, app.mouse_y);
    }
    if (app.child_count > 0)
        reap_children();
}

static void remember_size(void)
{
    struct gfx_surface *s = surface();
    if (s->width != app.prefs.width || s->height != app.prefs.height) {
        struct prefs was = app.prefs;
        app.prefs.width = s->width;
        app.prefs.height = s->height;
        save_prefs(&was);
    }
}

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

    int32_t width = app.prefs.width, height = app.prefs.height;
    if (width <= 0 || height <= 0) {
        width = 90 * app.view.cell_w + 2 * PAD + SCROLLBAR_W;
        height = 28 * app.view.cell_h + 2 * PAD + TAB_STRIP_H;
    }
    int err = 0;
    app.window = wm_window_open("Terminal", width, height, WM_FLAG_RESIZABLE, "terminal", &err);
    if (app.window == NULL) {
        printf("terminal: can't open a window: %s\n", error_name(err));
        view_free(&app.view);
        settings_close(app.settings);
        return 1;
    }
    if (wm_standalone()) {
        /* Without a desktop there is the console already. */
        wm_window_close(app.window);
        view_free(&app.view);
        settings_close(app.settings);
        printf("terminal: it runs on the desktop; here, the console is the terminal\n");
        return 1;
    }
    app.tabs.active = -1;
    app.focused = true;
    app.visible = true;
    app.hot = app.pressed = HOT_NONE;
    app.blink_at = uptime_ms() + BLINK_MS;
    new_tab(start_folder);
    if (app.tabs.count == 0) {
        wm_window_close(app.window);
        view_free(&app.view);
        settings_close(app.settings);
        printf("terminal: out of memory\n");
        return 1;
    }
    if (start_command[0] != '\0' && app.tabs.tabs[0]->shell >= 0)
        send_text(app.tabs.tabs[0], start_command, strlen(start_command));
    app.dirty_all = true;
    render();

    while (!app.quit) {
        /* Watch every tab's shell. */
        int handles[TABS_MAX];
        struct tab *owners[TABS_MAX];
        uint32_t ready[TABS_MAX];
        size_t watched = 0;
        for (int i = 0; i < app.tabs.count; i++) {
            struct tab *t = app.tabs.tabs[i];
            if (t->shell >= 0 && !t->ended) {
                handles[watched] = t->shell;
                owners[watched++] = t;
            }
        }
        struct wm_event e;
        int r = wm_wait_event_any(&e, next_timeout(), handles, watched, ready);
        if (r < 0)
            break;
        if (r == 2) {
            /* Output: the shown tab first, the rest share the budget. */
            struct tab *ended[TABS_MAX];
            int ended_count = 0;
            for (size_t i = 0; i < watched; i++) {
                if (ready[i] == 0)
                    continue;
                struct tab *t = owners[i];
                size_t budget = t == tabs_active(&app.tabs) ? READ_BUDGET : READ_BUDGET / 4;
                if (!on_shell(t, budget))
                    ended[ended_count++] = t;
            }
            notice_changes();
            /* `exit`: that tab goes (the window with the last one). */
            for (int k = 0; k < ended_count; k++)
                for (int i = 0; i < app.tabs.count; i++)
                    if (app.tabs.tabs[i] == ended[k]) {
                        ended[k]->ended = true;
                        close_tab(i);
                        break;
                    }
        } else if (r == 1) {
            switch (e.type) {
            case WM_EVENT_GONE:
            case WM_EVENT_CLOSE:
                app.quit = true;
                break;
            case WM_EVENT_KEY:
                on_key(&e.input);
                break;
            case WM_EVENT_POINTER:
                on_pointer(&e.input);
                break;
            case WM_EVENT_RESIZE:
                fit_all();
                break;
            case WM_EVENT_FOCUS:
                app.focused = e.on;
                app.view.cursor_on = true;
                app.blink_at = uptime_ms() + BLINK_MS;
                app.dirty_all = true;
                break;
            case WM_EVENT_VISIBLE:
                app.visible = e.on;
                if (e.on)
                    app.dirty_all = true;
                break;
            default:
                break;
            }
        }
        on_timers();
        if ((app.dirty_all || app.dirty_text) && app.visible && !app.quit)
            render();
    }

    remember_size();
    while (app.tabs.count > 0)
        tab_destroy(tabs_remove(&app.tabs, app.tabs.count - 1));
    wm_window_close(app.window);
    view_free(&app.view);
    settings_close(app.settings);
    return 0;
}
