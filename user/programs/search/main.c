/*
 * main.c - Search on kui (TK7; search.h says what it does): the state's
 * update and the program's life. ui.c describes the main window from
 * `app` (app.h), options.c the settings window - a second window of the
 * same program (kui 1.1's several windows), sharing this state.
 *
 * The keyboard stays in the search box: typing searches at once, the
 * arrow keys and Page Up/Down move the choice in the list (the box
 * leaves them unhandled; they come here as MSG_KEYS), Enter opens it,
 * Ctrl+Enter opens the folder it is in, Ctrl+Shift+C (or Ctrl+C with no
 * text chosen) copies its full path, Esc clears the box (and closes when
 * it is empty), F5 indexes again. A click chooses, a double click opens,
 * a right click has a menu. Column headers sort (again: the other way
 * round); the splitters between them size the columns, and a double
 * click on one fits the column to what it shows. The gear opens the
 * settings.
 *
 * The slow work - loading the saved index, walking the disks - is done
 * by worker.c on a thread of its own, so the window always answers. A
 * one-shot kui timer (MSG_TICK) looks at it: every 200 ms while it
 * works (its progress, its result), otherwise when the next refresh is
 * due (or every minute, to keep "2 hours ago" true).
 *
 * The index searched and shown (app.cur) is app.index once there is one.
 * The very first time there is none: then it is the one being walked,
 * read under the worker's lock (worker_view_begin) for exactly the time
 * one update or one view takes (view_begin / view_end, which nest).
 *
 * Minimized (with [window] tray on), Search hides its window
 * (kui_app_show) and lives in the tray (tray.c) with everything it
 * knows; Ctrl+Space or the icon brings it back.
 */
#include "app.h"
#include "clipboard.h"
#include "fileops/fileops.h"
#include "gfx/system.h"
#include "golden.h"

#define REFRESH_MS   700     /* re-run the search this often while walking live */
#define BUSY_TICK_MS 200     /* look at the worker this often while it works   */
#define IDLE_TICK_MS 60000   /* and this often otherwise ("2 hours ago")       */
#define FIT_ROWS     4000    /* a double-click fit measures this many rows     */
#define LIST_EXTRA   (3 * 8 + 12)   /* the splitters' gaps and the scroll bar  */

struct search_app app;

/* ------------------------------------------------------------ the index -- */

static int view_depth;

/* Make cur the index to show: ours, the one being walked (its lock held
 * until the matching view_end), or none. */
static void view_begin(void)
{
    if (view_depth++ > 0)
        return;
    if (app.have) {
        app.cur = &app.index;
        return;
    }
    app.cur = app.scene ? NULL : worker_view_begin();
    app.viewing = app.cur != NULL;
}

static void view_end(void)
{
    if (view_depth == 0 || --view_depth > 0)
        return;
    if (app.viewing)
        worker_view_end();
    app.viewing = false;
    app.cur = NULL;
}

bool results_valid(void)
{
    return app.cur != NULL && app.st.valid && app.st.ix == app.cur;
}

size_t result_count(void)
{
    return results_valid() ? app.st.count : 0;
}

static bool walking_live(void)
{
    return app.viewing && app.cur != NULL && app.cur->walking;
}

/* The worker's phase. The view is only had while it walks - and with
 * the view held, asking would wait for the lock we hold. */
static enum worker_phase phase(void)
{
    if (app.scene)
        return WORKER_IDLE;
    return app.viewing ? WORKER_WALKING : worker_phase();
}

bool search_indexing(void)
{
    return !app.scene && (app.viewing || worker_busy());
}

/* How many entries the worker has found so far (never with the view
 * held by someone else: it takes the lock). */
static size_t found_so_far(char *now, size_t size)
{
    size_t found = 0;
    if (app.viewing) {
        found = app.cur->files + app.cur->folders;
        if (now != NULL)
            strlcpy(now, app.cur->now, size);
    } else {
        worker_progress(&found, now, size);
    }
    return found;
}

static int64_t clock_now(void)
{
    int64_t now = 0;
    unix_time(&now);
    return now;
}

/* One line: what the index is doing or how old it is. */
void index_status(char *out, size_t size)
{
    char count[32];
    switch (phase()) {
    case WORKER_LOADING:
        snprintf(out, size, "Loading the index...");
        return;
    case WORKER_WALKING:
        search_format_count(found_so_far(NULL, 0), count, sizeof count);
        snprintf(out, size, "Indexing... %s found", count);
        return;
    case WORKER_FINISHING:
        snprintf(out, size, "Putting the index in order...");
        return;
    case WORKER_SAVING:
        snprintf(out, size, "Saving the index...");
        return;
    default:
        break;
    }
    if (!app.have) {
        snprintf(out, size, "Not indexed yet");
        return;
    }
    char age[32];
    search_format_age(clock_now() - app.index.built_at, age, sizeof age);
    snprintf(out, size, "Indexed %s", age);
}

static uint32_t selected_entry(void)
{
    if (app.selected < 0 || (size_t)app.selected >= result_count())
        return SEARCH_NO_PARENT;
    return app.st.results[app.selected];
}

void status_left(char *out, size_t size)
{
    char count[32];
    search_format_count(result_count(), count, sizeof count);
    snprintf(out, size, "%s object%s", count, result_count() == 1 ? "" : "s");
    uint32_t sel = selected_entry();
    if (sel != SEARCH_NO_PARENT && !entry_is_dir(&app.cur->entries[sel])) {
        char bytes[32];
        search_format_size(app.cur->entries[sel].size, bytes, sizeof bytes);
        size_t n = strlen(out);
        snprintf(out + n, size - n, "  -  1 selected, %s", bytes);
    }
}

/* Right: what the index is doing, or its age, size and count. */
void status_right(char *out, size_t size)
{
    if (app.launch_error[0] != '\0') {
        strlcpy(out, app.launch_error, size);
        return;
    }
    char count[32];
    enum worker_phase now_phase = phase();
    if (now_phase == WORKER_WALKING) {
        char now[SEARCH_PATH_MAX];
        search_format_count(found_so_far(now, sizeof now), count, sizeof count);
        snprintf(out, size, "%s %s found  -  %s",
                 app.have ? "Indexing again..." : "Indexing...", count, now);
    } else if (now_phase != WORKER_IDLE || !app.have) {
        index_status(out, size);
        if (now_phase == WORKER_IDLE && app.problem[0] != '\0') {
            size_t n = strlen(out);
            snprintf(out + n, size - n, " (%s)", app.problem);
        }
    } else {
        char age[48], memory[32];
        index_status(age, sizeof age);
        search_format_count(app.index.files + app.index.folders, count, sizeof count);
        search_format_size(index_memory(&app.index), memory, sizeof memory);
        snprintf(out, size, "%s  -  %s objects, %s%s%s", age, count, memory,
                 app.index.unreadable ? "  -  some folders could not be read" : "",
                 app.save_error ? "  -  not saved" : "");
    }
}

static void start_walk(void)
{
    struct index_options o;
    prefs_index_options(&app.prefs, &o);
    if (worker_walk(&o)) {
        app.want_walk = false;
        app.restart_walk = false;
    }
}

static bool options_differ(void)
{
    struct index_options o;
    prefs_index_options(&app.prefs, &o);
    return index_options_hash(&o) != app.index_hash;
}

/* ----------------------------------------------------------- search -- */

static long find_result(uint32_t entry)
{
    if (entry == SEARCH_NO_PARENT)
        return -1;
    for (size_t i = 0; i < result_count(); i++)
        if (app.st.results[i] == entry)
            return (long)i;
    return -1;
}

/* The list brings row `row` into sight, as the keys would (kui 1.1). */
static void reveal(long row)
{
    if (row >= 0 && app.kui != NULL)
        (void)kui_act_value(kui_app_ui(app.kui), ui_list_id(), row, KUI_SOURCE_PROGRAM, 0);
}

/* Run the search again (new text, new sort, a new index). `keep`: the
 * entry to keep chosen if it is still found. */
static void search_keeping(uint32_t keep)
{
    if (app.cur == NULL)
        return;
    if (!search_state_run(&app.st, app.cur, app.text, app.prefs.sort, app.prefs.descending))
        search_state_reset(&app.st);
    app.last_search = uptime_ms();
    app.selected = find_result(keep);
    if (app.selected < 0 && result_count() > 0 && app.text[0] != '\0')
        app.selected = 0;
}

static void search(void)
{
    search_keeping(selected_entry());
}

static void text_changed(void)
{
    app.launch_error[0] = '\0';
    app.selected = -1;
    search_keeping(SEARCH_NO_PARENT);
    reveal(app.selected >= 0 ? app.selected : 0);
}

/* ---------------------------------------------------------- actions -- */

static bool selected_path(char *out, size_t size)
{
    uint32_t i = selected_entry();
    return i != SEARCH_NO_PARENT && index_path(app.cur, i, out, size);
}

/* Start a program on a file. In a scene (the self-test) nothing starts:
 * what would have is written down. */
static void launch(const char *program, const char *a, const char *b)
{
    app.launches++;
    snprintf(app.launched, sizeof app.launched, "%s %s%s%s", program, a != NULL ? a : "",
             b != NULL ? " " : "", b != NULL ? b : "");
    app.launch_error[0] = '\0';
    if (app.scene)
        return;
    const char *argv[3] = { program, a, b };
    size_t argc = a == NULL ? 1 : b == NULL ? 2 : 3;
    int64_t pid = spawn(program, argv, argc);
    if (pid < 0) {
        /* Audit 17 L11: never silent - the file may be gone (a stick
         * taken out since the walk) or the program refused. */
        const char *what = b != NULL ? b : a != NULL ? a : program;
        snprintf(app.launch_error, sizeof app.launch_error, "%.*s couldn't be opened: %s",
                 80, path_name(what), error_name((int)pid));
    }
}

/* What opens the file at `path` (named `name`): Files' rule. */
static void open_plan(const char *path, const char *name, struct open_command *cmd)
{
    /* The folder the file is in, for kind_for ("/bin": a program). */
    char folder[SEARCH_PATH_MAX];
    strlcpy(folder, path, sizeof folder);
    char *slash = strrchr(folder, '/');
    if (slash == folder)
        folder[1] = '\0';
    else if (slash != NULL)
        *slash = '\0';
    open_command_for(path, kind_for(folder, name, FILE_TYPE_FILE), cmd);
}

/* Open the selected result as Files opens it (audit 17 L11): one rule,
 * fileops' open_command_for - the person's default app for the type
 * (Settings > Apps > Default apps), a name with a type opening by that
 * type whatever its bytes (K1458), and only a file that is a program by
 * that rule running itself, which is the person's alone (agent_refused
 * in update). A start that fails says why in the status bar (launch). */
static void open_selected(void)
{
    char path[SEARCH_PATH_MAX];
    if (!selected_path(path, sizeof path))
        return;
    uint32_t i = selected_entry();
    const char *name = index_name(app.cur, i);
    char target[FILE_PATH_MAX];
    if (!entry_is_dir(&app.cur->entries[i]) && name_is_shortcut(name)) {
        /* A shortcut opens what it leads to (fileops/shortcut.c), as in
         * Files. A broken or unreadable one is shown in Files, which says
         * why and offers to delete it. */
        enum item_kind kind;
        if (shortcut_resolve(path, target, &kind) < 0 || strlen(target) >= sizeof path) {
            launch("files", path, NULL);
            return;
        }
        if (kind == KIND_FOLDER) {
            launch("files", target, NULL);
            return;
        }
        strlcpy(path, target, sizeof path);
        name = path_name(path);
    }
    if (entry_is_dir(&app.cur->entries[i])) {
        launch("files", path, NULL);
        return;
    }
    struct open_command cmd;
    open_plan(path, name, &cmd);
    if (cmd.runs_itself) {
        launch(path, NULL, NULL);
        return;
    }
    if (cmd.flag != NULL)
        launch(cmd.program, cmd.flag, path);
    else
        launch(cmd.program, path, NULL);
    if (cmd.fell_back && app.launch_error[0] == '\0') {
        const struct default_type_info *t = default_type_info(cmd.type);
        snprintf(app.launch_error, sizeof app.launch_error,
                 "Your default app for %s can't be used now: opened with %s.",
                 t != NULL ? t->title : "this file", t != NULL ? t->builtin_title : "Notepad");
    }
}

static void open_folder(void)
{
    char folder[SEARCH_PATH_MAX];
    uint32_t i = selected_entry();
    if (i != SEARCH_NO_PARENT && index_folder(app.cur, i, folder, sizeof folder))
        launch("files", folder, NULL);
}

static void copy_selected(bool whole_path)
{
    char path[SEARCH_PATH_MAX];
    if (!selected_path(path, sizeof path))
        return;
    const char *text = whole_path ? path : index_name(app.cur, selected_entry());
    if (app.scene)
        snprintf(app.launched, sizeof app.launched, "copied %s", text);
    else
        (void)clipboard_put_text(text, strlen(text));
}

static void menu_do(int item)
{
    app.menu_open = false;
    char path[SEARCH_PATH_MAX];
    switch (item) {
    case MENU_OPEN:        open_selected(); break;
    case MENU_OPEN_FOLDER: open_folder(); break;
    case MENU_COPY_PATH:   copy_selected(true); break;
    case MENU_COPY_NAME:   copy_selected(false); break;
    case MENU_PROPERTIES:
        if (selected_path(path, sizeof path))
            launch("files", "--properties", path);
        break;
    default: break;
    }
}

static void menu_show(int32_t x, int32_t y)
{
    app.menu_open = true;
    app.menu_x = x;
    app.menu_y = y;
    app.menu_generation++;          /* a new menu: its first item hot again */
}

static void move_selection(long by)
{
    if (result_count() == 0)
        return;
    long n = (long)result_count();
    long at = app.selected < 0 ? (by > 0 ? -1 : n) : app.selected;
    at += by;
    if (at < 0)
        at = 0;
    if (at >= n)
        at = n - 1;
    app.selected = at;
    reveal(at);
}

/* The list's rows in sight, less one (a Page key's step). */
static long page_rows(void)
{
    struct gfx_rect r;
    long page = 10;
    if (app.kui != NULL && kui_rect_of(kui_app_ui(app.kui), ui_list_id(), &r)) {
        uint32_t scale = kui_scale(kui_app_ui(app.kui));
        page = r.h / (kui_scaled(ROW_H, scale) > 0 ? kui_scaled(ROW_H, scale) : 1) - 1;
    }
    return page < 1 ? 1 : page;
}

static void save_prefs(void)
{
    if (app.scene)
        return;
    int err = prefs_save(app.settings, &app.prefs);
    if (err < 0)
        app.save_error = err;
}

static void sort_by(enum column c)
{
    if (app.prefs.sort == c) {
        app.prefs.descending = !app.prefs.descending;
    } else {
        app.prefs.sort = c;
        app.prefs.descending = c == COL_SIZE || c == COL_DATE;
    }
    search();
    reveal(app.selected);
    save_prefs();
}

/* The room the columns share: the list less the gaps and the bar. */
static int32_t column_room(void)
{
    int32_t room = app.list_w - LIST_EXTRA;
    return room > 0 ? room : 0;
}

/* The widest thing column c shows (among the first FIT_ROWS results and
 * its title), for a double click on its splitter. */
static int32_t content_width(int c)
{
    static const char *const titles[COL_COUNT] = { "Name", "Path", "Size", "Date modified" };
    const struct kui_theme *theme = kui_get_theme(kui_app_ui(app.kui));
    const struct gfx_font *font = kui_theme_font(theme, KUI_F_BODY, 100);
    int32_t widest = gfx_text_width(font, titles[c]) + 24;
    size_t n = result_count();
    if (n > FIT_ROWS)
        n = FIT_ROWS;
    char text[SEARCH_PATH_MAX];
    for (size_t k = 0; k < n; k++) {
        uint32_t i = app.st.results[k];
        const struct entry *e = &app.cur->entries[i];
        int32_t w = 0;
        switch (c) {
        case COL_NAME:
            w = gfx_text_width(font, index_name(app.cur, i)) + 6 + ICON_SIZE + 6 + 10;
            break;
        case COL_PATH:
            if (index_folder(app.cur, i, text, sizeof text))
                w = gfx_text_width(font, text) + 10;
            break;
        case COL_SIZE:
            if (!entry_is_dir(e)) {
                search_format_size(e->size, text, sizeof text);
                w = gfx_text_width(font, text) + 18;
            }
            break;
        default:
            search_format_date(e->modified, text, sizeof text);
            w = gfx_text_width(font, text) + 10;
            break;
        }
        if (w > widest)
            widest = w;
    }
    return widest;
}

static void fit_edge(int edge)
{
    columns_fit_to(app.prefs.widths, edge, content_width(edge), column_room());
    save_prefs();
}

/* A splitter moved: the column before it is `width` wide now (the one
 * after Path moves Size the other way, columns_drag's rule). */
static void drag_edge(int edge, int64_t width)
{
    int32_t start[COL_COUNT];
    memcpy(start, app.prefs.widths, sizeof start);
    int64_t dx = width - start[edge];
    if (dx < -100000 || dx > 100000)
        return;
    columns_drag(app.prefs.widths, start, edge, (int32_t)dx, column_room());
    app.prefs_dirty = true;
}

/* ------------------------------------------- the window and the tray -- */

/* The main window's size now, in points (kept for the next start). */
static void remember_size(void)
{
    struct gfx_rect r;
    kui_ui *ui = kui_app_ui(app.kui);
    if (app.in_tray || !kui_rect_of(ui, kui_child_id(0, kui_key("kui-root")), &r))
        return;
    uint32_t scale = kui_scale(ui) != 0 ? kui_scale(ui) : 100;
    int32_t w = (int32_t)((int64_t)r.w * 100 / scale), h = (int32_t)((int64_t)r.h * 100 / scale);
    if (w > 0 && h > 0 && (w != app.prefs.width || h != app.prefs.height)) {
        app.prefs.width = w;
        app.prefs.height = h;
        app.prefs_dirty = true;
    }
}

static void flush_prefs(void)
{
    if (app.prefs_dirty) {
        app.prefs_dirty = false;
        save_prefs();
    }
}

static void tray_update(bool force)
{
    if (!app.in_tray)
        return;
    char status[KUI_TRAY_LABEL_MAX];
    index_status(status, sizeof status);
    bool busy = search_indexing();
    if (!force && busy == app.tray_busy && strcmp(status, app.tray_status) == 0)
        return;
    strlcpy(app.tray_status, status, sizeof app.tray_status);
    app.tray_busy = busy;
    char tip[KUI_TRAY_TIP_MAX];
    snprintf(tip, sizeof tip, "Search - %s", status);
    (void)tray_show(app.kui, tip, busy, status);
}

/* Minimized: into the tray (the window hides; everything else stays). */
static void to_tray(void)
{
    remember_size();
    flush_prefs();
    char status[KUI_TRAY_LABEL_MAX];
    index_status(status, sizeof status);
    if (tray_show(app.kui, "Search", search_indexing(), status) < 0)
        return;                         /* no tray after all: stay minimized */
    app.in_tray = true;
    app.menu_open = false;
    tray_update(true);
    (void)kui_app_show(app.kui, false);
}

/* Out of the tray (or to the front), the search box ready for typing. */
static void show_window(void)
{
    if (app.in_tray) {
        app.in_tray = false;
        tray_hide(app.kui);
        (void)kui_app_show(app.kui, true);
    }
    (void)kui_bring_to_front(app.kui);
    app.focused_once = false;           /* the box takes the keys again */
}

static void focus_field(void)
{
    if (kui_act(kui_app_ui(app.kui), ui_field_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0) == 0)
        app.focused_once = true;
}

/* ------------------------------------------------------------ the worker -- */

/* Take what the worker finished. Never with the view held (the thread
 * is joined). */
static void worker_finished(void)
{
    struct index fresh;
    struct worker_result r;
    if (!worker_take(&fresh, &r))
        return;
    if (r.job == WORKER_LOADING) {
        if (r.error == 0) {
            app.index = fresh;
            app.have = true;
            app.index_hash = r.options_hash;
            app.problem[0] = '\0';
            if (search_prefs_refresh_due(app.index.built_at, clock_now(),
                                         app.prefs.refresh_hours) || options_differ())
                app.want_walk = true;
        } else {
            if (r.error != -ENOENT)
                snprintf(app.problem, sizeof app.problem, "the saved index %s: built again",
                         r.why);
            app.want_walk = true;
        }
    } else if (r.error == 0) {
        /* The new index takes the old one's place; the choice stays if
         * the same path is still there. */
        char path[SEARCH_PATH_MAX];
        app.cur = app.have ? &app.index : NULL;
        bool had = app.have && selected_path(path, sizeof path);
        app.cur = NULL;
        if (app.have)
            index_free(&app.index);
        app.index = fresh;
        app.have = true;
        app.index_hash = r.options_hash;
        app.save_error = r.save_error;
        app.problem[0] = '\0';
        if (r.save_error)
            snprintf(app.problem, sizeof app.problem, "not saved: %s",
                     error_name(r.save_error));
        search_state_reset(&app.st);
        app.cur = &app.index;
        search_keeping(had ? index_find_path(&app.index, path) : SEARCH_NO_PARENT);
        reveal(app.selected);
        app.cur = NULL;
    } else if (r.error != -EINTR) {
        snprintf(app.problem, sizeof app.problem, "indexing failed: %s", r.why);
    }
    if (!app.have)
        search_state_reset(&app.st);    /* its results were the walk's */
}

/* Start what is wanted; when nothing runs, a walk when one is due. */
static void schedule(void)
{
    if (app.scene)
        return;
    if (app.restart_walk && worker_job() == WORKER_WALKING) {
        worker_cancel();
        if (!app.have)
            search_state_reset(&app.st);
    }
    if (worker_busy())
        return;
    if (!app.want_walk && app.have &&
        search_prefs_refresh_due(app.index.built_at, clock_now(), app.prefs.refresh_hours))
        app.want_walk = true;
    if (app.want_walk)
        start_walk();
}

/* How long until the next look. */
static uint32_t next_tick(void)
{
    if (worker_busy())
        return BUSY_TICK_MS;
    if (!app.have)
        return IDLE_TICK_MS;
    int64_t next = search_prefs_next_refresh(app.index.built_at, app.prefs.refresh_hours);
    int64_t left = next - clock_now();
    if (left <= 0)
        return 1;
    if (left > IDLE_TICK_MS / 1000)
        return IDLE_TICK_MS;
    return (uint32_t)left * 1000;
}

static void arm_tick(void)
{
    if (app.scene)
        return;
    uint32_t ms = next_tick();
    if (app.tick_timer > 0 && ms == app.tick_ms)
        return;
    if (app.tick_timer > 0)
        kui_timer_stop(app.kui, app.tick_timer);
    app.tick_timer = kui_timer_start(app.kui, MSG_TICK, ms, false);
    app.tick_ms = ms;
    if (app.tick_timer < 0)
        app.tick_timer = 0;             /* (32 timers: not reached) the next update tries */
}

/* ------------------------------------------------------------ update -- */

static void on_query(const struct kui_msg *m)
{
    if (m->text != NULL) {
        size_t n = m->text_len < QUERY_MAX - 1 ? m->text_len : QUERY_MAX - 1;
        if (n != strlen(app.text) || memcmp(app.text, m->text, n) != 0) {
            memcpy(app.text, m->text, n);
            app.text[n] = '\0';
            text_changed();
        }
    }
    if (m->value == KUI_EDIT_SUBMIT) {
        if (app.selected < 0)
            move_selection(1);
        if (m->modifiers & KUI_MOD_CTRL)
            open_folder();
        else
            open_selected();
    }
}

static void on_pick(const struct kui_msg *m)
{
    long row = m->value >= 0 && (uint64_t)m->value < result_count() ? (long)m->value : -1;
    switch (m->what) {
    case KUI_WHAT_PRESS:
    case KUI_WHAT_CURRENT:
        if (row >= 0)
            app.selected = row;
        break;
    case KUI_WHAT_ACTIVATE:
        if (row >= 0) {
            app.selected = row;
            open_selected();
        }
        break;
    case KUI_WHAT_MENU:
        if (row >= 0) {
            app.selected = row;
            menu_show(m->x, m->y);
        }
        break;
    case KUI_WHAT_TEXT:
        break;
    default:
        break;
    }
}

/* A key or typing no element used. From the main window: the list's
 * keys while the box has them, the program's shortcuts, and typing that
 * went to the list (back into the box). */
static void on_keys(const struct kui_msg *m)
{
    if (m->window != 0) {
        (void)options_update(m);
        return;
    }
    if (m->what == KUI_WHAT_TEXT) {
        size_t have = strlen(app.text);
        size_t n = m->text_len;
        if (m->text != NULL && have + n < QUERY_MAX) {
            memcpy(app.text + have, m->text, n);
            app.text[have + n] = '\0';
            text_changed();
        }
        focus_field();
        return;
    }
    bool ctrl = (m->last & KUI_MOD_CTRL) != 0, shift = (m->last & KUI_MOD_SHIFT) != 0;
    switch (m->value) {
    case KUI_KEY_ESCAPE:
        /* the box was empty already (it clears itself otherwise) */
        if (!ctrl && !shift) {
            remember_size();
            kui_quit(app.kui, 0);
        }
        return;
    case KUI_KEY_UP:        move_selection(-1); return;
    case KUI_KEY_DOWN:      move_selection(1); return;
    case KUI_KEY_PAGE_UP:   move_selection(-page_rows()); return;
    case KUI_KEY_PAGE_DOWN: move_selection(page_rows()); return;
    case KUI_KEY_F5:        app.want_walk = true; return;
    case KUI_KEY_MENU:
        if (app.selected >= 0)
            (void)kui_act(kui_app_ui(app.kui), ui_list_id(), KUI_ACT_MENU, KUI_SOURCE_PERSON, 0);
        return;
    case KUI_KEY_ENTER:
        /* the list had the keys (the box sends its own) */
        if (ctrl)
            open_folder();
        else
            open_selected();
        return;
    default:
        break;
    }
    if (!ctrl)
        return;
    switch (m->value) {
    case 'c':
        copy_selected(true);            /* nothing chosen in the box, or Shift */
        return;
    case 'f': case 'l':
        focus_field();
        return;
    case 'o':
        if (shift)
            open_folder();
        return;
    case ',':
        options_open();
        return;
    case KUI_KEY_HOME:
        if (result_count() > 0) {
            app.selected = 0;
            reveal(0);
        }
        return;
    case KUI_KEY_END:
        move_selection((long)result_count());
        return;
    default:
        if (m->value >= '1' && m->value <= '4')
            sort_by((enum column)(m->value - '1'));     /* Ctrl+1..4: sort */
        return;
    }
}

static void on_tray(const struct kui_msg *m)
{
    if (m->what == KUI_WHAT_TRAY) {
        if (m->x == 1 || m->x == 3)     /* left or middle: back */
            show_window();
        return;
    }
    if (m->what != KUI_WHAT_TRAY_MENU)
        return;
    switch (m->last) {
    case TRAY_SHOW:      show_window(); break;
    case TRAY_INDEX_NOW: app.want_walk = true; break;
    case TRAY_SETTINGS:  options_open(); break;
    case TRAY_QUIT:      kui_quit(app.kui, 0); break;
    default:             break;
    }
}

/* What only the person may do in Search (audit 17 F5, L11; AGENTS.md):
 * open a result (it may be a program: it would run with the person's
 * rights), open its folder, copy its path or name out, show its
 * properties - and (audit 17 review M-2, K1692) type a query: the results
 * name files everywhere, past any folder an agent was granted, so an
 * agent choosing what to look for could list what the kernel's rule on
 * ~/.search keeps from it. An agent may read what the person's own
 * search shows; a query interface filtered by its grants is K1667. The
 * box, the results list and the menu are KUI_PERSON_ONLY too (ui.c); the
 * settings window refuses an agent by itself (options_update). */
static bool agent_refused(const struct kui_msg *m)
{
    switch (m->msg) {
    case MSG_COMMAND:
    case MSG_PICK:
    case MSG_KEYS:
    case MSG_QUERY:
        return true;
    default:
        return false;
    }
}

static void update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)a;
    (void)state;
    (void)user;
    if (m->msg == MSG_TICK) {
        app.tick_timer = 0;
        if (!app.scene && worker_done())
            worker_finished();
        flush_prefs();
    }
    schedule();
    view_begin();
    if (m->msg >= MSG_SORT_0 && m->msg < MSG_SORT_0 + COL_COUNT) {
        sort_by((enum column)(m->msg - MSG_SORT_0));
    } else if (m->msg >= MSG_EDGE_0 && m->msg < MSG_EDGE_0 + COL_COUNT - 1) {
        if (m->what == KUI_WHAT_ACTIVATE)
            fit_edge((int)(m->msg - MSG_EDGE_0));
        else
            drag_edge((int)(m->msg - MSG_EDGE_0), m->value);
    } else if (m->source == KUI_SOURCE_AGENT && agent_refused(m)) {
        /* refused: what only the person may do (audit 17 F5, L11) */
    } else if (!options_update(m)) {
        switch (m->msg) {
        case MSG_QUERY:   on_query(m); break;
        case MSG_PICK:    on_pick(m); break;
        case MSG_KEYS:    on_keys(m); break;
        case MSG_MENU:    app.menu_open = false; break;
        case MSG_COMMAND: menu_do((int)m->value); break;
        case MSG_GEAR:    options_open(); break;
        case MSG_TRAY:    on_tray(m); break;
        case MSG_SUMMON:  show_window(); break;
        case MSG_MINIMIZE:
            if (app.prefs.tray && tray_available())
                to_tray();
            break;
        case MSG_CLOSE:
            remember_size();
            kui_quit(app.kui, 0);
            break;
        case MSG_WIDTH: {
            /* the list's width, in points: the columns share it */
            uint32_t scale = kui_scale(kui_app_ui(app.kui));
            int32_t w = (int32_t)(m->value * 100 / (scale != 0 ? scale : 100));
            if (w != app.list_w) {
                app.list_w = w;
                columns_fit(app.prefs.widths, column_room());
            }
            if (!app.focused_once)
                focus_field();
            break;
        }
        default:
            break;
        }
    }
    /* Results that no longer fit the index (it was swapped), or new
     * entries in a walk shown live. */
    if (app.cur != NULL && !results_valid())
        search();
    else if (walking_live() && app.cur->version != app.st.version &&
             uptime_ms() - app.last_search >= REFRESH_MS)
        search();
    view_end();
    if (m->msg == MSG_TICK)
        tray_update(false);
    arm_tick();
}

/* The view, under the worker's lock while the index is the walk's. */
static void view(kui_ui *ui, const void *state, void *user)
{
    view_begin();
    search_view(ui, state, user);
    view_end();
}

/* ------------------------------------------------------------- icons -- */

static void load_icon(struct gfx_surface *out, uint32_t *pixels, const char *path)
{
    gfx_surface_init(out, pixels, ICON_SIZE, ICON_SIZE, ICON_SIZE);
    memset(pixels, 0, ICON_SIZE * ICON_SIZE * 4);
    struct gfx_surface big;
    const char *detail;
    if (gfx_image_load(path, &big, &detail) == 0) {
        gfx_blit_scaled(out, gfx_surface_rect(out), &big, gfx_surface_rect(&big),
                        GFX_SCALE_SMOOTH);
        gfx_surface_free(&big);
    }
}

static void load_icons(void)
{
    load_icon(&app.icon_folder, app.icon_pixels[0], "/res/folder.bmp");
    load_icon(&app.icon_file, app.icon_pixels[1], "/res/file.bmp");
    load_icon(&app.icon_gear, app.icon_pixels[2], "/res/settings.bmp");
}

/* ------------------------------------------------------------- the app -- */

static bool start_hidden;           /* search --tray */

static int setup(kui_app *a, void *user)
{
    (void)user;
    app.kui = a;
    if (start_hidden && tray_available()) {
        char status[KUI_TRAY_LABEL_MAX];
        index_status(status, sizeof status);
        if (tray_show(a, "Search", false, status) == 0) {
            app.in_tray = true;
            (void)kui_app_show(a, false);
        }
    }
    arm_tick();
    return 0;
}

static struct kui_app_def app_def(void)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "Search", .icon = "search",
        .width = app.prefs.width, .height = app.prefs.height, .resizable = true,
        .view = view, .update = update, .close_msg = MSG_CLOSE, .keys_msg = MSG_KEYS,
        .setup = setup, .summon_msg = MSG_SUMMON, .minimize_msg = MSG_MINIMIZE,
        .max_elements = 4096,
    };
}

static void app_reset(void)
{
    memset(&app, 0, sizeof app);
    view_depth = 0;
    app.selected = -1;
    prefs_defaults(&app.prefs);
    search_state_init(&app.st);
    index_init(&app.index);
}

static void app_free(void)
{
    if (app.have)
        index_free(&app.index);
    search_state_free(&app.st);
    memset(&app, 0, sizeof app);
}

/* -------------------------------------------------- reference scenes -- */

/* The window drawn headless from a made-up index, for the pictures
 * Search keeps on kui (TK7; selftest.c hashes them). The index's age is
 * two hours by the clock, so the status line reads the same in every
 * run; kui's clock stands still, so the box's caret does too. */
#define SCENE_W 900
#define SCENE_H 520
#define OPTIONS_W 540
#define OPTIONS_H 560
#define SCENE_CLOCK_MS 1000

/* The scenes' clock: 2 ms a frame, so a timer of the program's (the
 * settings' focus) comes, while the box's caret, which blinks every
 * half second, stays as it is in every picture. */
static uint64_t scene_clock = SCENE_CLOCK_MS;

static const struct scene_file {
    const char *name;
    int parent;                     /* index in this table; -1 the root   */
    uint64_t size;                  /* 0 with dir                          */
    bool dir;
} scene_files[] = {
    { "home", -1, 0, true },                        /* 0 */
    { "ana", 0, 0, true },                          /* 1 */
    { "docs", 1, 0, true },                         /* 2 */
    { "reports", 2, 0, true },                      /* 3 */
    { "report.txt", 2, 12345, false },
    { "report-2025.pdf", 3, 2480000, false },
    { "report-2026.pdf", 3, 3150000, false },
    { "quarterly report.odt", 3, 88000, false },
    { "notes.md", 2, 2100, false },
    { "photos", 1, 0, true },                       /* 9 */
    { "beach.png", 9, 4200000, false },
    { "reports from the trip", 9, 0, true },
    { "music", 1, 0, true },                        /* 12 */
    { "song.flac", 12, 31000000, false },
    { "bin", -1, 0, true },                         /* 14 */
    { "reportk", 14, 182000, false },
};
#define SCENE_FILES (sizeof scene_files / sizeof scene_files[0])

static bool scene_index(struct index *ix)
{
    index_init(ix);
    uint32_t ids[SCENE_FILES];
    uint32_t root = index_add(ix, "", SEARCH_NO_PARENT, 0, 0, true);
    if (root == SEARCH_NO_PARENT)
        return false;
    for (size_t i = 0; i < SCENE_FILES; i++) {
        const struct scene_file *f = &scene_files[i];
        uint32_t parent = f->parent < 0 ? root : ids[f->parent];
        /* fixed dates, a day and some minutes apart */
        int64_t modified = 1796000000 + (int64_t)i * 86520;
        ids[i] = index_add(ix, f->name, parent, f->size, modified, f->dir);
        if (ids[i] == SEARCH_NO_PARENT)
            return false;
    }
    if (!index_finish(ix))
        return false;
    ix->built_at = clock_now() - 2 * 3600;
    return true;
}

/* A headless app on the made-up index: 0 and *out, or an error. */
static int scene_start(kui_app **out)
{
    app_reset();
    scene_clock = SCENE_CLOCK_MS;
    app.scene = true;
    if (!scene_index(&app.index)) {
        app_free();
        return -ENOMEM;
    }
    app.have = true;
    load_icons();
    struct kui_app_def def = app_def();
    int r = kui_app_create(&def, out);
    if (r < 0) {
        app_free();
        return r;
    }
    app.kui = *out;
    return 0;
}

static void scene_end(kui_app *a)
{
    kui_app_destroy(a);
    app_free();
}

/* Take the messages queued (kui_act's, posts) and describe the frames. */
static int settle(kui_app *a)
{
    scene_clock += 2;
    struct kui_event none = { .size = sizeof none, .time_ms = scene_clock };
    kui_app_event(a, &none);
    kui_app_tick(a, scene_clock);
    int r = kui_app_frame(a, SCENE_W, SCENE_H);
    if (r == 0 && app.options_window != 0)
        r = kui_window_frame(a, app.options_window, OPTIONS_W, OPTIONS_H);
    return r;
}

static void deliver(kui_app *a, uint32_t msg, uint32_t what, int64_t value)
{
    struct kui_msg m = { .size = sizeof m, .msg = msg, .what = what, .value = value,
                         .source = KUI_SOURCE_PERSON };
    kui_app_deliver(a, &m);
}

static void press_key(kui_app *a, uint32_t window, int32_t key, uint32_t mods);

/* Type into the search box as a person would: all of it chosen, then the
 * new text over it (none: Backspace). */
static void type_query(kui_app *a, const char *text)
{
    focus_field();
    press_key(a, 0, 'a', KUI_MOD_CTRL);
    if (text[0] == '\0') {
        press_key(a, 0, KUI_KEY_BACKSPACE, 0);
        return;
    }
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)strlen(text), .time_ms = scene_clock };
    kui_app_event(a, &e);
}

static void press_key(kui_app *a, uint32_t window, int32_t key, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = mods, .time_ms = scene_clock };
    if (window == 0)
        kui_app_event(a, &e);
    else
        kui_window_event(a, window, &e);
}

int search_scene(int which, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    bool options = which == SEARCH_SCENE_OPTIONS || which == SEARCH_SCENE_FOLDERS;
    int32_t w = options ? OPTIONS_W : SCENE_W, h = options ? OPTIONS_H : SCENE_H;
    uint32_t *pixels = calloc((size_t)w * h, sizeof *pixels);
    if (pixels == NULL || !gfx_surface_init(out, pixels, w, h, w)) {
        free(pixels);
        memset(out, 0, sizeof *out);
        return -ENOMEM;
    }
    kui_app *a = NULL;
    int r = scene_start(&a);
    if (r < 0) {
        free(pixels);
        memset(out, 0, sizeof *out);
        return r;
    }
    r = settle(a);
    switch (which) {
    case SEARCH_SCENE_RESULTS:
        type_query(a, "report");
        if (r == 0)
            r = settle(a);
        press_key(a, 0, KUI_KEY_DOWN, 0);
        press_key(a, 0, KUI_KEY_DOWN, 0);       /* the third row chosen */
        if (r == 0)
            r = settle(a);
        if (r == 0) {
            /* the pointer on the fourth row */
            struct gfx_rect lr;
            if (kui_rect_of(kui_app_ui(a), ui_list_id(), &lr)) {
                struct kui_event mv = { .size = sizeof mv, .kind = KUI_EV_POINTER_MOVE, .x = 300,
                                        .y = lr.y + 3 * ROW_H + 5, .time_ms = scene_clock };
                kui_app_event(a, &mv);
            }
        }
        break;
    case SEARCH_SCENE_MENU: {
        type_query(a, "re");
        if (r == 0)
            r = settle(a);
        struct kui_msg m = { .size = sizeof m, .msg = MSG_PICK, .what = KUI_WHAT_MENU,
                             .value = 1, .x = 220, .y = 116, .source = KUI_SOURCE_PERSON };
        kui_app_deliver(a, &m);
        if (r == 0)
            r = settle(a);
        press_key(a, 0, KUI_KEY_DOWN, 0);       /* the third item hot */
        press_key(a, 0, KUI_KEY_DOWN, 0);
        break;
    }
    case SEARCH_SCENE_EMPTY:
        type_query(a, "zebra");
        break;
    default:
        prefs_list_add(app.prefs.folders, &app.prefs.folder_count, SEARCH_PLACES_MAX,
                       "/home/ana");
        prefs_list_add(app.prefs.skip, &app.prefs.skip_count, PREFS_SKIP_MAX,
                       "/home/ana/music");
        deliver(a, MSG_GEAR, KUI_WHAT_PRESS, 0);
        if (r == 0)
            r = settle(a);
        if (which == SEARCH_SCENE_FOLDERS)
            deliver(a, MSG_OPT_PAGE_0 + 1, KUI_WHAT_PRESS, 0);
        break;
    }
    if (r == 0)
        r = settle(a);
    if (r == 0)
        r = settle(a);
    if (r == 0) {
        kui_ui *ui = options ? kui_window_ui(a, app.options_window) : kui_app_ui(a);
        if (ui == NULL)
            r = -ENOENT;
        else
            kui_paint(ui, out, true);
    }
    scene_end(a);
    if (r < 0) {
        free(pixels);
        memset(out, 0, sizeof *out);
    }
    return r < 0 ? r : 0;
}

/* --------------------------------------------- the window, headless -- */

static int window_failed;

static void expect(bool ok, const char *what)
{
    if (!ok) {
        printf("  FAILED: window: %s\n", what);
        window_failed++;
    }
}

/* What a person does with the window, headless on the made-up index:
 * the keys stay in the box, the list follows, Enter opens, the shortcuts,
 * sorting, the column splitters, the menu, the settings window and its
 * keys, minimizing, and Esc. The count of failures. */
int search_window_selftest(void)
{
    window_failed = 0;
    kui_app *a = NULL;
    if (scene_start(&a) < 0) {
        expect(false, "a headless Search");
        return window_failed;
    }
    expect(settle(a) == 0, "the first frame");
    kui_ui *ui = kui_app_ui(a);
    expect(app.list_w > 0 && app.focused_once, "the list's width known; the box has the keys");

    type_query(a, "report");
    settle(a);
    size_t found = result_count();
    view_begin();
    found = result_count();
    view_end();
    expect(found >= 5 && app.selected == 0, "typing searches, the first one chosen");
    press_key(a, 0, KUI_KEY_DOWN, 0);
    settle(a);
    expect(app.selected == 1, "Down from the box moves the choice");
    press_key(a, 0, KUI_KEY_PAGE_DOWN, 0);
    settle(a);
    expect(app.selected == (long)found - 1, "Page Down to the last");
    press_key(a, 0, KUI_KEY_HOME, KUI_MOD_CTRL);
    settle(a);
    expect(app.selected == 0 || app.selected == (long)found - 1,
           "Ctrl+Home (the box may keep it)");
    for (size_t i = 0; i <= found; i++)
        press_key(a, 0, KUI_KEY_UP, 0);
    settle(a);
    expect(app.selected == 0, "Up to the first");

    app.launches = 0;
    press_key(a, 0, KUI_KEY_ENTER, 0);
    settle(a);
    expect(app.launches == 1 && strstr(app.launched, "report") != NULL, "Enter opens it");
    /* Audit 17 L11: a result opens as Files opens it - a name with a type
     * by that type whatever its bytes (K1458), only a plain name holding
     * a program runs itself, a /bin program too. */
    {
        static const char elf[] = "\x7f" "ELF" "\x02\x01\x01";
        (void)dir_create("/tmp/search-l11");
        int h1 = file_open("/tmp/search-l11/holiday.doc", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        int h2 = file_open("/tmp/search-l11/tool", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        expect(h1 >= 0 && h2 >= 0 && file_write(h1, elf, sizeof elf - 1) == sizeof elf - 1 &&
               file_write(h2, elf, sizeof elf - 1) == sizeof elf - 1, "L11: test files");
        if (h1 >= 0)
            handle_close(h1);
        if (h2 >= 0)
            handle_close(h2);
        struct open_command cmd;
        open_plan("/tmp/search-l11/holiday.doc", "holiday.doc", &cmd);
        expect(!cmd.runs_itself && strstr(cmd.program, "holiday") == NULL,
               "L11: holiday.doc holding a program opens by its type, not run");
        open_plan("/tmp/search-l11/tool", "tool", &cmd);
        expect(cmd.runs_itself, "L11: a plain name holding a program runs itself, as in Files");
        open_plan("/bin/reportk", "reportk", &cmd);
        expect(cmd.runs_itself, "L11: a /bin program runs itself");
        (void)file_delete("/tmp/search-l11/holiday.doc");
        (void)file_delete("/tmp/search-l11/tool");
        (void)dir_delete("/tmp/search-l11");
    }
    press_key(a, 0, KUI_KEY_ENTER, KUI_MOD_CTRL);
    settle(a);
    expect(app.launches == 2 && strncmp(app.launched, "files /", 7) == 0,
           "Ctrl+Enter opens its folder");
    press_key(a, 0, 'c', KUI_MOD_CTRL | KUI_MOD_SHIFT);
    settle(a);
    expect(strncmp(app.launched, "copied /", 8) == 0, "Ctrl+Shift+C copies its path");

    /* sorting: the header, then Ctrl+2 */
    enum column was = app.prefs.sort;
    deliver(a, MSG_SORT_0 + COL_SIZE, KUI_WHAT_PRESS, 0);
    settle(a);
    expect(app.prefs.sort == COL_SIZE && app.prefs.descending && was != COL_SIZE,
           "a header sorts (Size: biggest first)");
    deliver(a, MSG_SORT_0 + COL_SIZE, KUI_WHAT_PRESS, 0);
    settle(a);
    expect(!app.prefs.descending, "again: the other way round");
    press_key(a, 0, '1', KUI_MOD_CTRL);
    settle(a);
    expect(app.prefs.sort == COL_NAME, "Ctrl+1: by name");

    /* the splitters: dragged, then a double-click fits */
    int32_t name_w = app.prefs.widths[COL_NAME];
    deliver(a, MSG_EDGE_0 + COL_NAME, KUI_WHAT_PRESS, name_w + 40);
    settle(a);
    expect(app.prefs.widths[COL_NAME] == name_w + 40, "the Name splitter widens Name");
    int32_t total = 0;
    for (int c = 0; c < COL_COUNT; c++)
        total += app.prefs.widths[c];
    expect(total == column_room(), "the columns still fill the room");
    deliver(a, MSG_EDGE_0 + COL_NAME, KUI_WHAT_ACTIVATE, 0);
    settle(a);
    expect(app.prefs.widths[COL_NAME] < name_w + 40, "a double-click fits Name to its names");

    /* the menu: right-click a row, then Copy name */
    struct kui_msg menu = { .size = sizeof menu, .msg = MSG_PICK, .what = KUI_WHAT_MENU,
                            .value = 1, .x = 200, .y = 120, .source = KUI_SOURCE_PERSON };
    kui_app_deliver(a, &menu);
    settle(a);
    expect(app.menu_open && app.selected == 1, "a right-click: its menu, it chosen");
    deliver(a, MSG_COMMAND, KUI_WHAT_PRESS, MENU_COPY_NAME);
    settle(a);
    expect(!app.menu_open && strncmp(app.launched, "copied ", 7) == 0 &&
           strchr(app.launched + 7, '/') == NULL, "Copy name");

    /* Audit 17 F5, L11: an agent may not act on a result - open it (it
     * may be a program), its folder, copy it out - by the list, the menu,
     * a key or the box's Enter; the list and menu say for=person. */
    {
        uint32_t before = app.launches;
        char launched[sizeof app.launched];
        strlcpy(launched, app.launched, sizeof launched);
        expect(kui_act(ui, ui_list_id(), KUI_ACT_MENU, KUI_SOURCE_AGENT, 7) == -EACCES,
               "an agent can't open a result's menu");
        struct kui_msg am = { .size = sizeof am, .msg = MSG_PICK, .what = KUI_WHAT_ACTIVATE,
                              .value = 0, .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &am);
        am = (struct kui_msg){ .size = sizeof am, .msg = MSG_COMMAND, .value = MENU_COPY_PATH,
                               .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &am);
        am = (struct kui_msg){ .size = sizeof am, .msg = MSG_QUERY, .value = KUI_EDIT_SUBMIT,
                               .text = app.text, .text_len = strlen(app.text),
                               .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &am);
        am = (struct kui_msg){ .size = sizeof am, .msg = MSG_KEYS, .what = KUI_WHAT_KEY,
                               .value = KUI_KEY_ENTER, .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &am);
        settle(a);
        expect(app.launches == before && strcmp(app.launched, launched) == 0 &&
               !app.menu_open, "an agent's open, copy and Enter do nothing");
        /* Audit 17 review M-2 (K1692): nor does it choose what to look
         * for - the results name files past its grants. */
        char query_before[sizeof app.text];
        strlcpy(query_before, app.text, sizeof query_before);
        am = (struct kui_msg){ .size = sizeof am, .msg = MSG_QUERY, .value = KUI_EDIT_CHANGED,
                               .text = ".", .text_len = 1, .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &am);
        settle(a);
        expect(strcmp(app.text, query_before) == 0, "an agent's query is refused");
        expect(kui_act_text(ui, ui_field_id(), ".", 1, KUI_SOURCE_AGENT, 7) == -EACCES,
               "the box is for the person");
        static char meaning[65536];
        kui_meaning(ui, meaning, sizeof meaning);
        expect(strstr(meaning, "for=person") != NULL, "the results say for=person");
        /* A failed open is said in the status bar, not swallowed. */
        app.scene = false;
        launch("/tmp/searchtest/no-such-program", NULL, NULL);
        app.scene = true;
        char status[SEARCH_PATH_MAX + 160];
        status_right(status, sizeof status);
        expect(strstr(status, "no-such-program couldn't be opened") != NULL,
               "a failed open is said");
        type_query(a, "repor");
        settle(a);
        type_query(a, "report");
        settle(a);
        status_right(status, sizeof status);
        expect(strstr(status, "couldn't be opened") == NULL, "... until the next search");
    }

    /* the settings window: the gear, a switch, Ctrl+Tab, Esc */
    deliver(a, MSG_GEAR, KUI_WHAT_PRESS, 0);
    settle(a);
    uint32_t w = app.options_window;
    expect(w != 0 && kui_window_is_open(a, w), "the gear opens the settings window");
    kui_ui *ow = kui_window_ui(a, w);
    bool hidden = app.prefs.hidden;
    app.want_walk = false;
    struct kui_msg flip = { .size = sizeof flip, .msg = MSG_OPT_SWITCH_0 + 1, .value = !hidden,
                            .window = w, .source = KUI_SOURCE_PERSON };
    kui_app_deliver(a, &flip);
    settle(a);
    expect(app.prefs.hidden != hidden && app.want_walk, "Hidden files: on, and index again");
    /* Audit 17 review M-2 (K1692): what Search collects is the person's
     * choice. An agent's switch, refresh, Index now, Remove (a left-out
     * place, or the last folder: the whole computer) and Add change
     * nothing; its page change is only a look. */
    {
        struct search_prefs kept = app.prefs;
        app.want_walk = false;
        uint32_t agent_msgs[] = { MSG_OPT_SWITCH_0 + 0, MSG_OPT_SWITCH_0 + 1,
                                  MSG_OPT_SWITCH_0 + 4, MSG_OPT_REFRESH_0, MSG_OPT_INDEX_NOW,
                                  MSG_OPT_REMOVE_0, MSG_OPT_ADD };
        for (size_t i = 0; i < sizeof agent_msgs / sizeof agent_msgs[0]; i++) {
            struct kui_msg am = { .size = sizeof am, .msg = agent_msgs[i], .value = 1,
                                  .window = w, .source = KUI_SOURCE_AGENT };
            kui_app_deliver(a, &am);
        }
        struct kui_msg af = { .size = sizeof af, .msg = MSG_OPT_FIELD, .value = KUI_EDIT_SUBMIT,
                              .text = "/res", .text_len = 4, .window = w,
                              .source = KUI_SOURCE_AGENT };
        kui_app_deliver(a, &af);
        settle(a);
        expect(memcmp(&kept, &app.prefs, sizeof kept) == 0 && !app.want_walk,
               "an agent changes none of Search's settings");
        kui_ui *oui = kui_window_ui(a, w);
        static char options_meaning[32768];
        if (oui != NULL)
            kui_meaning(oui, options_meaning, sizeof options_meaning);
        expect(oui != NULL && strstr(options_meaning, "for=person") != NULL,
               "the settings' choices say for=person");
    }
    expect(ow != NULL, "its elements");
    press_key(a, w, KUI_KEY_TAB, KUI_MOD_CTRL);
    settle(a);
    deliver(a, MSG_OPT_ADD, KUI_WHAT_PRESS, 0);         /* nothing typed: nothing */
    settle(a);
    struct kui_msg add = { .size = sizeof add, .msg = MSG_OPT_FIELD, .value = KUI_EDIT_SUBMIT,
                           .text = "nowhere", .text_len = 7, .window = w,
                           .source = KUI_SOURCE_PERSON };
    kui_app_deliver(a, &add);
    settle(a);
    size_t folders = app.prefs.folder_count;
    expect(folders == 1, "Ctrl+Tab to Folders; a relative path is refused");
    ow = kui_window_ui(a, w);
    struct kui_event slash = { .size = sizeof slash, .kind = KUI_EV_TEXT, .text = "/res",
                               .text_len = 4, .time_ms = scene_clock };
    press_key(a, w, 'a', KUI_MOD_CTRL);                 /* over "nowhere" */
    kui_window_event(a, w, &slash);
    press_key(a, w, KUI_KEY_ENTER, 0);
    settle(a);
    expect(app.prefs.folder_count == 2 && strcmp(app.prefs.folders[1], "/res") == 0,
           "its box had the keys: /res typed and added with Enter");
    press_key(a, w, KUI_KEY_ESCAPE, 0);
    settle(a);
    expect(!kui_window_is_open(a, w) && app.options_window == 0, "Esc closes it");
    press_key(a, 0, ',', KUI_MOD_CTRL);
    settle(a);
    expect(app.options_window != 0, "Ctrl+, opens it again");
    kui_window_closed_by_person(a, app.options_window);
    settle(a);
    expect(app.options_window == 0, "its close button");

    /* minimizing: into the tray only where there is one */
    deliver(a, MSG_MINIMIZE, KUI_WHAT_MINIMIZE, 0);
    settle(a);
    expect(app.in_tray == (app.prefs.tray && tray_available()) &&
           kui_app_shown(a) == !app.in_tray, "minimized: the tray if there is one");
    if (app.in_tray) {
        expect(kui_app_tray(a, 0) == MSG_TRAY, "its tray icon");
        deliver(a, MSG_SUMMON, KUI_WHAT_SUMMON, 0);
        settle(a);
        expect(!app.in_tray && kui_app_shown(a) && kui_app_tray(a, 0) == 0,
               "Ctrl+Space brings it back");
    }

    /* typing while the list has the keys goes back to the box */
    kui_act(ui, ui_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    struct kui_event t = { .size = sizeof t, .kind = KUI_EV_TEXT, .text = "s", .text_len = 1,
                           .time_ms = scene_clock };
    kui_app_event(a, &t);
    settle(a);
    expect(strcmp(app.text, "reports") == 0, "typing in the list: into the box");

    /* Esc: clears the box (the box's own), then closes */
    type_query(a, "");
    settle(a);
    expect(app.text[0] == '\0', "the box cleared");
    focus_field();
    press_key(a, 0, KUI_KEY_ESCAPE, 0);
    int code = -1;
    expect(kui_app_done(a, &code) && code == 0, "Esc in an empty box closes Search");
    scene_end(a);
    return window_failed;
}

/* --------------------------------------------------------------- main -- */

static int usage(void)
{
    printf("usage: search [WORDS]    find files and folders by name\n"
           "       search --tray     start in the tray (at login)\n"
           "       search --print [--in DIR] [--sort name|size|date|path] WORDS...\n"
           "                         print them (the console's 'search')\n"
           "       search --selftest [--golden-out DIR]\n"
           "                         check the search rules (and save the pictures)\n"
           "       search --bench [N] time the index and the searches\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return search_selftest();
    if (argc == 4 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "--golden-out") == 0) {
        golden_set_output(argv[3]);
        return search_selftest();
    }
    if (argc == 5 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "save") == 0)
        return search_save_only(argv[3], argv[4]);
    if (argc >= 2 && strcmp(argv[1], "--bench") == 0)
        return search_bench(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "--print") == 0)
        return search_print(argc, argv);
    start_hidden = argc == 2 && strcmp(argv[1], "--tray") == 0;
    if (!start_hidden && (argc > 2 || (argc == 2 && argv[1][0] == '-')))
        return usage();
    app_reset();
    if (argc == 2 && !start_hidden)
        strlcpy(app.text, argv[1], sizeof app.text);
    app.settings = settings_open(SEARCH_PREFS_DOMAIN);
    prefs_load(app.settings, &app.prefs);
    load_icons();
    if (!worker_load())
        app.want_walk = true;

    struct kui_app_def def = app_def();
    int code = kui_run_app(&def);
    if (code < 0)
        printf("search: can't open a window: %s\n", error_name(code));
    flush_prefs();
    worker_cancel();
    struct settings *s = app.settings;
    app_free();
    settings_close(s);
    return code < 0 ? 1 : code;
}
