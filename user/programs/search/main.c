/*
 * main.c - Search's window (search.h says what it does).
 *
 *   +-----------------------------------------------------------+
 *   | [ search box ......................................... ]  |
 *   | Name          | Path              | Size  | Date modified |
 *   | notes.txt     | /home/alice       | 2 KB  | 2026-12-01 .. |
 *   | ...                                                       |
 *   | 1,234 objects       Indexed 2 hours ago - 98,765, 2.3 MB [*]|
 *   +-----------------------------------------------------------+
 *
 * The keyboard stays in the search box: typing searches at once, the
 * arrow keys and Page Up/Down move the selection in the list, Enter
 * opens it, Ctrl+Enter opens the folder it is in, Ctrl+Shift+C copies
 * its full path, Esc clears the box (and closes when it is empty), F5
 * indexes again. A click selects, a double click opens, a right click
 * has a menu. Column headers sort (again: the other way round); their
 * edges can be dragged, and a double click on one fits the column to
 * what it shows. [*] opens the settings (options.c).
 *
 * The slow work - loading the saved index, walking the disks - is done
 * by worker.c on a thread of its own, so the window always answers. The
 * loop below waits for events with a timeout: short while the worker
 * runs (to show its progress and pick up its result), otherwise until
 * the next refresh is due (or a minute, to keep "2 hours ago" true).
 *
 * The index the window searches (cur) is app.index once there is one.
 * The very first time there is none: then it is the one being walked,
 * read under the worker's lock (worker_view_begin) for exactly the time
 * one event is handled and the window drawn.
 */
#include "app.h"
#include "clipboard.h"
#include "fileops/fileops.h"
#include "gfx/system.h"
#include "golden.h"

#define TOP_H        46
#define HEADER_H     26
#define ROW_H        22
#define STATUS_H     26
#define ICON_SIZE    16
#define QUERY_MAX    256
#define DOUBLE_MS    450
#define REFRESH_MS   700     /* re-run the search this often while walking live */
#define BUSY_TICK_MS 200     /* look at the worker this often while it works   */
#define IDLE_TICK_MS 60000   /* and this often otherwise ("2 hours ago")       */
#define FIT_ROWS     4000    /* a double-click fit measures this many rows     */

enum menu_item { MENU_OPEN, MENU_OPEN_FOLDER, MENU_COPY_PATH, MENU_COPY_NAME,
                 MENU_PROPERTIES, MENU_COUNT };
static const char *const menu_labels[MENU_COUNT] = {
    "Open", "Open folder", "Copy full path", "Copy name", "Properties",
};
static const char *const menu_keys[MENU_COUNT] = {
    "Enter", "Ctrl+Enter", "Ctrl+Shift+C", NULL, NULL,
};

static struct {
    struct wm_window  *window;      /* NULL: in the tray                   */
    struct gfx_surface *s;
    int32_t  w, h;
    bool     focused, gone;

    struct settings *settings;
    struct search_prefs prefs;

    struct index index;             /* the finished index, if `have`       */
    bool     have;
    uint32_t index_hash;            /* the options it was walked with      */
    const struct index *cur;        /* what is searched and shown now      */
    bool     viewing;               /* cur is the worker's (lock held)     */
    char     problem[160];          /* the last load or walk trouble       */
    int      save_error;
    bool     want_walk;             /* index (again) when the worker is free */
    bool     restart_walk;          /* ...stopping the walk that runs      */

    char     text[QUERY_MAX];
    size_t   length, cursor, anchor;
    struct search_state st;
    uint64_t last_search;

    long     selected;              /* index into results, -1 none         */
    int64_t  scroll;                /* first row's pixel offset             */

    struct look_scrollbar bar;
    int64_t  drag_from;             /* scroll bar drag: offset in the thumb */
    int      resizing;              /* column edge being dragged, -1 none   */
    int32_t  resize_x0;
    int32_t  resize_start[COL_COUNT];
    long     last_click_row;
    uint64_t last_click_ms;
    int      last_edge;             /* for a double click on an edge        */
    uint64_t last_edge_ms;

    bool     menu_open;
    struct gfx_rect menu_rect;
    int      menu_hot;
    int32_t  px, py;                /* the pointer                          */

    char     tray_status[WM_TRAY_LABEL_MAX];
    bool     tray_busy;

    bool     headless;              /* drawing a reference scene (app.s)    */
    struct gfx_surface icon_folder, icon_file, icon_gear;
    uint32_t icon_pixels[3][ICON_SIZE * ICON_SIZE];
} app;

/* ------------------------------------------------------------ the index -- */

/* Make cur the index to show: ours, the one being walked (its lock held
 * until view_end), or none. */
static void view_begin(void)
{
    if (app.have) {
        app.cur = &app.index;
        return;
    }
    app.cur = worker_view_begin();
    app.viewing = app.cur != NULL;
}

static void view_end(void)
{
    if (app.viewing)
        worker_view_end();
    app.viewing = false;
    app.cur = NULL;
}

static bool results_valid(void)
{
    return app.cur != NULL && app.st.valid && app.st.ix == app.cur;
}

static size_t result_count(void)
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
    return app.viewing ? WORKER_WALKING : worker_phase();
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

/* One line: what the index is doing or how old it is. */
static void index_status(char *out, size_t size)
{
    char count[32];
    int64_t now = 0;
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
    unix_time(&now);
    search_format_age(now - app.index.built_at, age, sizeof age);
    snprintf(out, size, "Indexed %s", age);
}

/* Index again when the worker is free; `restart`: stop a walk that is
 * running (the folders changed under it). */
static void request_walk(bool restart)
{
    app.want_walk = true;
    if (restart)
        app.restart_walk = true;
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

static int64_t clock_now(void)
{
    int64_t now = 0;
    unix_time(&now);
    return now;
}

static bool options_differ(void)
{
    struct index_options o;
    prefs_index_options(&app.prefs, &o);
    return index_options_hash(&o) != app.index_hash;
}

/* ------------------------------------------------------------ layout -- */

static struct gfx_rect field_rect(void) { return gfx_rect_make(10, 8, app.w - 20, LOOK_FIELD_H); }
static int32_t header_y(void) { return TOP_H; }
static int32_t list_y(void) { return TOP_H + HEADER_H; }
static int32_t list_h(void) { int32_t h = app.h - list_y() - STATUS_H; return h > 0 ? h : 0; }
static int32_t list_w(void) { return app.w - LOOK_SCROLLBAR_SIZE; }
static int64_t content_h(void) { return (int64_t)result_count() * ROW_H; }
static int32_t *widths(void) { return app.prefs.widths; }
static int32_t column_x(int c) { return columns_x(widths(), c); }

static struct gfx_rect gear_rect(void)
{
    return gfx_rect_make(app.w - 6 - 26, app.h - STATUS_H + 2, 26, STATUS_H - 4);
}

static void fit_columns(void)
{
    columns_fit(widths(), list_w());
}

static void clamp_scroll(void)
{
    int64_t max = content_h() - list_h();
    if (app.scroll > max)
        app.scroll = max;
    if (app.scroll < 0)
        app.scroll = 0;
}

static void reveal(long row)
{
    if (row < 0)
        return;
    int64_t top = (int64_t)row * ROW_H;
    if (top < app.scroll)
        app.scroll = top;
    else if (top + ROW_H > app.scroll + list_h())
        app.scroll = top + ROW_H - list_h();
    clamp_scroll();
}

static uint32_t selected_entry(void)
{
    if (app.selected < 0 || (size_t)app.selected >= result_count())
        return SEARCH_NO_PARENT;
    return app.st.results[app.selected];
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

/* Run the search again (new text, new sort, a new index). `keep`: the
 * entry to keep selected if it is still found. */
static void search_keeping(uint32_t keep)
{
    if (app.cur == NULL)
        return;
    app.text[app.length] = '\0';
    if (!search_state_run(&app.st, app.cur, app.text, app.prefs.sort, app.prefs.descending))
        search_state_reset(&app.st);
    app.last_search = uptime_ms();
    app.selected = find_result(keep);
    if (app.selected < 0 && result_count() > 0 && app.length > 0)
        app.selected = 0;
    clamp_scroll();
}

static void search(void)
{
    search_keeping(selected_entry());
}

static void text_changed(void)
{
    app.scroll = 0;
    app.selected = -1;
    search_keeping(SEARCH_NO_PARENT);
}

/* --------------------------------------------------------- drawing -- */

static void draw_header(struct gfx_surface *s)
{
    static const char *const titles[COL_COUNT] = { "Name", "Path", "Size", "Date modified" };
    const struct gfx_font *font = look_font(LOOK_FONT_SMALL);
    gfx_fill_rect(s, gfx_rect_make(0, header_y(), app.w, HEADER_H), LOOK_TOOLBAR);
    int edge = app.resizing >= 0 ? app.resizing
             : app.py >= header_y() && app.py < list_y() ? columns_edge_at(widths(), app.px) : -1;
    for (int c = 0; c < COL_COUNT; c++) {
        int32_t x = column_x(c), w = widths()[c];
        struct gfx_rect r = gfx_rect_make(x, header_y(), w, HEADER_H);
        if (gfx_rect_contains(r, app.px, app.py) && edge < 0 && !app.menu_open)
            gfx_fill_rect(s, r, LOOK_HOVER);
        gfx_draw_text_in(s, font, gfx_rect_make(x + 8, header_y(), w - 24, HEADER_H), titles[c],
                         c == COL_SIZE ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT,
                         app.prefs.sort == (enum column)c ? LOOK_TEXT : LOOK_TEXT_2);
        if (app.prefs.sort == (enum column)c)
            look_chevron(s, (float)(x + w - 10), (float)header_y() + HEADER_H / 2.0f,
                         app.prefs.descending ? 1 : 0, LOOK_TEXT_2);
        if (c == edge)      /* the edge under the pointer, or dragged */
            gfx_fill_rect(s, gfx_rect_make(x + w - 2, header_y() + 3, 3, HEADER_H - 6),
                          LOOK_ACCENT);
        else
            look_separator_v(s, x + w - 1, header_y() + 5, HEADER_H - 10);
    }
    look_separator(s, 0, list_y() - 1, app.w);
}

static void draw_row(struct gfx_surface *s, long row, int32_t y)
{
    const struct index *ix = app.cur;
    uint32_t i = app.st.results[row];
    const struct entry *e = &ix->entries[i];
    const struct gfx_font *font = look_font(LOOK_FONT_NORMAL);
    struct gfx_rect band = gfx_rect_make(0, y, list_w(), ROW_H);
    if (row == app.selected)
        gfx_fill_rect(s, band, app.focused ? LOOK_ACCENT : LOOK_SELECTION_DIM);
    else if (gfx_rect_contains(band, app.px, app.py) && !app.menu_open && app.py >= list_y() &&
             app.resizing < 0)
        gfx_fill_rect(s, band, LOOK_HOVER);
    int32_t text_y = y + (ROW_H - 17) / 2;

    /* Name: icon, then the name with the matched part highlighted. */
    const char *name = index_name(ix, i);
    struct gfx_surface *icon = entry_is_dir(e) ? &app.icon_folder : &app.icon_file;
    gfx_blend(s, 6, y + (ROW_H - ICON_SIZE) / 2, icon, gfx_surface_rect(icon), 255);
    int32_t nx = 6 + ICON_SIZE + 6, nw = widths()[COL_NAME] - (nx + 6);
    size_t hs, hl;
    if (row != app.selected && query_highlight(&app.st.query, name, &hs, &hl)) {
        int32_t a = gfx_text_width_n(font, name, hs);
        int32_t b = gfx_text_width_n(font, name + hs, hl);
        if (a < nw) {
            int32_t bw = a + b > nw ? nw - a : b;
            gfx_fill_rect(s, gfx_rect_make(nx + a, y + 3, bw, ROW_H - 6),
                          gfx_rgba(0x2D, 0x7D, 0xD2, 0x70));
        }
    }
    gfx_draw_text_fit(s, font, nx, text_y, name, nw, LOOK_TEXT);

    char text[SEARCH_PATH_MAX];
    uint32_t dim = row == app.selected ? LOOK_TEXT : LOOK_TEXT_2;
    int32_t x = column_x(COL_PATH);
    if (index_folder(ix, i, text, sizeof text))
        gfx_draw_text_fit(s, font, x + 8, text_y, text, widths()[COL_PATH] - 16, dim);
    x = column_x(COL_SIZE);
    if (!entry_is_dir(e)) {
        search_format_size(e->size, text, sizeof text);
        gfx_draw_text_in(s, font, gfx_rect_make(x + 8, y, widths()[COL_SIZE] - 24, ROW_H),
                         text, GFX_ALIGN_RIGHT, dim);
    }
    x = column_x(COL_DATE);
    search_format_date(e->modified, text, sizeof text);
    gfx_draw_text_fit(s, font, x + 8, text_y, text, widths()[COL_DATE] - 16, dim);
}

static void draw_status(struct gfx_surface *s)
{
    const struct gfx_font *font = look_font(LOOK_FONT_SMALL);
    int32_t y = app.h - STATUS_H;
    gfx_fill_rect(s, gfx_rect_make(0, y, app.w, STATUS_H), LOOK_TOOLBAR);
    look_separator(s, 0, y, app.w);
    char count[32], left[96], right[SEARCH_PATH_MAX + 160];
    search_format_count(result_count(), count, sizeof count);
    snprintf(left, sizeof left, "%s object%s", count, result_count() == 1 ? "" : "s");
    uint32_t sel = selected_entry();
    if (sel != SEARCH_NO_PARENT && !entry_is_dir(&app.cur->entries[sel])) {
        char size[32];
        search_format_size(app.cur->entries[sel].size, size, sizeof size);
        size_t n = strlen(left);
        snprintf(left + n, sizeof left - n, "  -  1 selected, %s", size);
    }

    /* Right: what the index is doing, or its age, size and count. */
    enum worker_phase now_phase = phase();
    if (now_phase == WORKER_WALKING) {
        char now[SEARCH_PATH_MAX];
        search_format_count(found_so_far(now, sizeof now), count, sizeof count);
        snprintf(right, sizeof right, "%s %s found  -  %s",
                 app.have ? "Indexing again..." : "Indexing...", count, now);
    } else if (now_phase != WORKER_IDLE || !app.have) {
        index_status(right, sizeof right);
        if (now_phase == WORKER_IDLE && app.problem[0] != '\0') {
            size_t n = strlen(right);
            snprintf(right + n, sizeof right - n, " (%s)", app.problem);
        }
    } else {
        char age[48], memory[32];
        index_status(age, sizeof age);
        search_format_count(app.index.files + app.index.folders, count, sizeof count);
        search_format_size(index_memory(&app.index), memory, sizeof memory);
        snprintf(right, sizeof right, "%s  -  %s objects, %s%s%s", age, count, memory,
                 app.index.unreadable ? "  -  some folders could not be read" : "",
                 app.save_error ? "  -  not saved" : "");
    }
    struct gfx_rect gear = gear_rect();
    int32_t lw = gfx_text_width(font, left) + 16;
    gfx_draw_text_in(s, font, gfx_rect_make(10, y, lw, STATUS_H), left, GFX_ALIGN_LEFT,
                     LOOK_TEXT_2);
    gfx_draw_text_in(s, font, gfx_rect_make(10 + lw, y, gear.x - 8 - (10 + lw), STATUS_H),
                     right, GFX_ALIGN_RIGHT, LOOK_TEXT_3);
    look_hover(s, gear, 4, gfx_rect_contains(gear, app.px, app.py) && !app.menu_open
                           ? LOOK_HOT : 0);
    gfx_blend(s, gear.x + (gear.w - ICON_SIZE) / 2, gear.y + (gear.h - ICON_SIZE) / 2,
              &app.icon_gear, gfx_surface_rect(&app.icon_gear), 255);
}

static void draw_menu(struct gfx_surface *s)
{
    if (!app.menu_open)
        return;
    look_menu(s, app.menu_rect);
    for (int i = 0; i < MENU_COUNT; i++) {
        struct gfx_rect row = gfx_rect_make(app.menu_rect.x, app.menu_rect.y + LOOK_MENU_PAD +
                                            i * LOOK_MENU_ROW, app.menu_rect.w, LOOK_MENU_ROW);
        look_menu_item(s, row, menu_labels[i], menu_keys[i], app.menu_hot == i ? LOOK_HOT : 0);
    }
}

static void draw(void)
{
    if (app.window == NULL && !app.headless)
        return;
    struct gfx_surface *s = app.s;
    gfx_fill_rect(s, gfx_surface_rect(s), LOOK_WINDOW);
    look_field(s, field_rect(), app.text, app.length, app.cursor, app.anchor,
               "Search files and folders  (words, !not, a|b, *.txt, ext:png, path:)",
               app.focused ? LOOK_FOCUS : 0);
    draw_header(s);

    struct gfx_rect list = gfx_rect_make(0, list_y(), app.w, list_h());
    gfx_fill_rect(s, list, LOOK_EDITOR);
    struct gfx_surface clip = *s;
    gfx_set_clip(&clip, list);
    size_t count = result_count();
    long first = (long)(app.scroll / ROW_H);
    for (long row = first; row < (long)count; row++) {
        int32_t y = list_y() + (int32_t)((int64_t)row * ROW_H - app.scroll);
        if (y >= list_y() + list_h())
            break;
        draw_row(&clip, row, y);
    }
    if (count == 0) {
        enum worker_phase now_phase = phase();
        const char *msg = now_phase == WORKER_LOADING ? "Loading the index..."
                        : now_phase == WORKER_FINISHING ? "Putting the index in order..."
                        : !app.have && now_phase != WORKER_IDLE ? "Looking..."
                        : "Nothing found";
        gfx_draw_text_in(&clip, look_font(LOOK_FONT_NORMAL),
                         gfx_rect_make(0, list_y() + 20, app.w, 24), msg, GFX_ALIGN_CENTER,
                         LOOK_TEXT_3);
    }
    app.bar.rect = gfx_rect_make(list_w(), list_y(), LOOK_SCROLLBAR_SIZE, list_h());
    app.bar.vertical = true;
    app.bar.total = content_h();
    app.bar.visible = list_h();
    app.bar.position = app.scroll;
    look_scrollbar_draw(&clip, &app.bar);

    draw_status(s);
    draw_menu(s);
    if (app.window != NULL)
        wm_window_present(app.window, NULL, 0);
}

/* ---------------------------------------------------------- actions -- */

static bool selected_path(char *out, size_t size)
{
    uint32_t i = selected_entry();
    return i != SEARCH_NO_PARENT && index_path(app.cur, i, out, size);
}

static bool has_extension(const char *name, const char *const *list)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL)
        return false;
    for (; *list; list++)
        if (name_compare(dot + 1, *list) == 0)
            return true;
    return false;
}

static void launch(const char *program, const char *a, const char *b)
{
    const char *argv[3] = { program, a, b };
    size_t argc = a == NULL ? 1 : b == NULL ? 2 : 3;
    spawn(program, argv, argc);
}

static bool is_program(const char *path)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    char magic[4];
    long n = file_read(h, magic, sizeof magic);
    handle_close(h);
    return n == 4 && memcmp(magic, "\x7f" "ELF", 4) == 0;
}

static void open_selected(void)
{
    char path[SEARCH_PATH_MAX];
    if (!selected_path(path, sizeof path))
        return;
    static const char *const images[] = { "png", "jpg", "jpeg", "bmp", "gif", NULL };
    static const char *const audio[] = { "mp3", "flac", "wav", NULL };
    static const char *const video[] = { "mkv", "mp4", "m4v", "mov", "avi", "webm",
                                          "m2ts", "mts", "mpg", "mpeg", "ogv", "flv", NULL };
    /* ".ts": a transport stream or a TypeScript source; its bytes say
     * which (K346, the same test as Files). */
    static const char *const ts[] = { "ts", NULL };
    uint32_t i = selected_entry();
    const char *name = index_name(app.cur, i);
    if (entry_is_dir(&app.cur->entries[i]))
        launch("files", path, NULL);
    else if (has_extension(name, images))
        launch("imgview", path, NULL);
    else if (has_extension(name, audio))
        launch("music", path, NULL);
    else if (has_extension(name, video) || (has_extension(name, ts) && mpeg_ts_file(path)))
        launch("video", path, NULL);
    else if (is_program(path))
        launch(path, NULL, NULL);
    else
        launch("notepad", path, NULL);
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
    clipboard_put_text(text, strlen(text));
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
    int32_t w = 280, h = 2 * LOOK_MENU_PAD + MENU_COUNT * LOOK_MENU_ROW;
    if (x + w > app.w)
        x = app.w - w;
    if (y + h > app.h)
        y = app.h - h;
    app.menu_rect = gfx_rect_make(x < 0 ? 0 : x, y < 0 ? 0 : y, w, h);
    app.menu_open = true;
    app.menu_hot = -1;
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

static void save_prefs(void)
{
    prefs_save(app.settings, &app.prefs);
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

/* The widest thing column c shows (among the first FIT_ROWS results and
 * its title), for a double click on its edge. */
static int32_t content_width(int c)
{
    static const char *const titles[COL_COUNT] = { "Name", "Path", "Size", "Date modified" };
    const struct gfx_font *font = look_font(LOOK_FONT_NORMAL);
    int32_t widest = gfx_text_width(look_font(LOOK_FONT_SMALL), titles[c]) + 24;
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
                w = gfx_text_width(font, text) + 18;
            break;
        case COL_SIZE:
            if (!entry_is_dir(e)) {
                search_format_size(e->size, text, sizeof text);
                w = gfx_text_width(font, text) + 26;
            }
            break;
        default:
            search_format_date(e->modified, text, sizeof text);
            w = gfx_text_width(font, text) + 18;
            break;
        }
        if (w > widest)
            widest = w;
    }
    return widest;
}

static void fit_edge(int edge)
{
    columns_fit_to(widths(), edge, content_width(edge), list_w());
    save_prefs();
}

/* ------------------------------------------------------- text field -- */

static void field_delete_selection(void)
{
    size_t a = app.cursor < app.anchor ? app.cursor : app.anchor;
    size_t b = app.cursor < app.anchor ? app.anchor : app.cursor;
    memmove(app.text + a, app.text + b, app.length - b);
    app.length -= b - a;
    app.cursor = app.anchor = a;
    app.text[app.length] = '\0';
}

static void field_insert(const char *bytes, size_t n)
{
    if (app.cursor != app.anchor)
        field_delete_selection();
    if (app.length + n >= QUERY_MAX)
        return;
    memmove(app.text + app.cursor + n, app.text + app.cursor, app.length - app.cursor);
    memcpy(app.text + app.cursor, bytes, n);
    app.length += n;
    app.cursor = app.anchor = app.cursor + n;
    app.text[app.length] = '\0';
}

static size_t prev_char(size_t at)
{
    while (at > 0 && ((unsigned char)app.text[--at] & 0xC0) == 0x80)
        ;
    return at;
}

static size_t next_char(size_t at)
{
    if (at < app.length)
        at++;
    while (at < app.length && ((unsigned char)app.text[at] & 0xC0) == 0x80)
        at++;
    return at;
}

static void open_options(void);

/* Handle a key; false means quit. */
static bool on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0, shift = (e->modifiers & MOD_SHIFT) != 0;
    if ((e->modifiers & MOD_ALT) && e->key == KEY_F4)
        return false;
    if (app.menu_open && e->key == KEY_ESCAPE) {
        app.menu_open = false;
        return true;
    }
    app.menu_open = false;
    long page = list_h() / ROW_H - 1;
    if (page < 1)
        page = 1;
    switch (e->key) {
    case KEY_ESCAPE:
        if (app.length == 0)
            return false;
        app.length = app.cursor = app.anchor = 0;
        app.text[0] = '\0';
        text_changed();
        return true;
    case KEY_ENTER: case KEY_KP_ENTER:
        if (app.selected < 0)
            move_selection(1);
        if (ctrl)
            open_folder();
        else
            open_selected();
        return true;
    case KEY_UP:        move_selection(-1); return true;
    case KEY_DOWN:      move_selection(1); return true;
    case KEY_PAGE_UP:   move_selection(-page); return true;
    case KEY_PAGE_DOWN: move_selection(page); return true;
    case KEY_F5:        request_walk(false); return true;
    case KEY_MENU:
        if (app.selected >= 0) {
            int32_t y = list_y() + (int32_t)((int64_t)app.selected * ROW_H - app.scroll) + ROW_H;
            menu_show(40, y);
        }
        return true;
    case KEY_HOME:
        if (ctrl) { app.selected = result_count() > 0 ? 0 : -1; reveal(0); }
        else { app.cursor = 0; if (!shift) app.anchor = 0; }
        return true;
    case KEY_END:
        if (ctrl) { move_selection((long)result_count()); }
        else { app.cursor = app.length; if (!shift) app.anchor = app.cursor; }
        return true;
    case KEY_LEFT:
        app.cursor = prev_char(app.cursor);
        if (!shift)
            app.anchor = app.cursor;
        return true;
    case KEY_RIGHT:
        app.cursor = next_char(app.cursor);
        if (!shift)
            app.anchor = app.cursor;
        return true;
    case KEY_BACKSPACE:
        if (app.cursor == app.anchor) {
            size_t to = app.cursor;
            if (ctrl) {             /* the word before the cursor */
                while (to > 0 && app.text[to - 1] == ' ')
                    to--;
                while (to > 0 && app.text[to - 1] != ' ')
                    to--;
            } else {
                to = prev_char(app.cursor);
            }
            app.anchor = to;
        }
        field_delete_selection();
        text_changed();
        return true;
    case KEY_DELETE:
        if (app.cursor == app.anchor)
            app.anchor = next_char(app.cursor);
        field_delete_selection();
        text_changed();
        return true;
    default:
        break;
    }
    if (ctrl) {
        if (e->key == KEY_A) {
            app.anchor = 0;
            app.cursor = app.length;
        } else if (e->key == KEY_C && shift) {
            copy_selected(true);
        } else if (e->key == KEY_C) {
            size_t a = app.cursor < app.anchor ? app.cursor : app.anchor;
            size_t b = app.cursor < app.anchor ? app.anchor : app.cursor;
            if (b > a)
                clipboard_put_text(app.text + a, b - a);
            else
                copy_selected(true);
        } else if (e->key == KEY_V) {
            size_t n;
            int err;
            char *t = clipboard_get_text(&n, &err);
            if (t != NULL) {
                for (size_t i = 0; i < n; i++)
                    if (t[i] == '\n' || t[i] == '\r' || t[i] == '\t')
                        t[i] = ' ';
                field_insert(t, n);
                free(t);
                text_changed();
            }
        } else if (e->key == KEY_F || e->key == KEY_L) {
            app.anchor = 0;
            app.cursor = app.length;
        } else if (e->key == KEY_O && shift) {
            open_folder();
        } else if (e->key == KEY_COMMA) {
            open_options();
        } else if (e->key >= KEY_1 && e->key <= KEY_4) {
            sort_by((enum column)(e->key - KEY_1));     /* Ctrl+1..4: sort */
        }
        return true;
    }
    if (e->modifiers & MOD_LEFT_ALT)
        return true;
    char utf8[8];
    size_t n = 0;
    if (e->accent >= 0x20)
        n += gfx_utf8_encode(e->accent, utf8);
    if (e->codepoint >= 0x20 && e->codepoint != 0x7F)
        n += gfx_utf8_encode(e->codepoint, utf8 + n);
    if (n > 0) {
        field_insert(utf8, n);
        text_changed();
    }
    return true;
}

/* ---------------------------------------------------------- pointer -- */

static long row_at(int32_t y)
{
    if (y < list_y() || y >= list_y() + list_h())
        return -1;
    int64_t row = (app.scroll + (y - list_y())) / ROW_H;
    return row < (int64_t)result_count() ? (long)row : -1;
}

static int header_edge_at(int32_t x, int32_t y)
{
    if (y < header_y() || y >= list_y())
        return -1;
    return columns_edge_at(widths(), x);
}

static void set_cursor(int32_t x, int32_t y)
{
    uint32_t c = WM_CURSOR_ARROW;
    if (app.resizing >= 0 || header_edge_at(x, y) >= 0)
        c = WM_CURSOR_RESIZE_LR;
    else if (gfx_rect_contains(field_rect(), x, y) && !app.menu_open)
        c = WM_CURSOR_TEXT;
    wm_window_set_cursor(app.window, c);
}

static void on_pointer(const struct input_event *e)
{
    app.px = e->x;
    app.py = e->y;
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool right_down = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);
    set_cursor(e->x, e->y);

    if (app.menu_open) {
        app.menu_hot = -1;
        if (gfx_rect_contains(app.menu_rect, e->x, e->y)) {
            int i = (e->y - app.menu_rect.y - LOOK_MENU_PAD) / LOOK_MENU_ROW;
            if (i >= 0 && i < MENU_COUNT)
                app.menu_hot = i;
        }
        if (left_up && app.menu_hot >= 0)
            menu_do(app.menu_hot);
        else if ((left_down || right_down) && app.menu_hot < 0)
            app.menu_open = false;
        return;
    }

    /* Dragging a column edge, or the scroll bar's thumb. */
    if (app.resizing >= 0) {
        if (e->buttons & BUTTON_LEFT) {
            columns_drag(widths(), app.resize_start, app.resizing, e->x - app.resize_x0,
                         list_w());
        } else {
            app.resizing = -1;
            save_prefs();
            set_cursor(e->x, e->y);
        }
        return;
    }
    if (app.bar.pressed) {
        if (e->buttons & BUTTON_LEFT) {
            app.scroll = look_scrollbar_position_at(&app.bar, e->y - (int32_t)app.drag_from);
            clamp_scroll();
        } else {
            app.bar.pressed = false;
        }
        return;
    }
    app.bar.hot = look_scrollbar_hit(&app.bar, e->x, e->y);

    if (e->wheel != 0) {
        app.scroll -= (int64_t)e->wheel * ROW_H * 3;
        clamp_scroll();
        return;
    }

    if (left_down) {
        uint64_t now = uptime_ms();
        if (gfx_rect_contains(field_rect(), e->x, e->y)) {
            app.cursor = look_field_offset(field_rect(), app.text, app.length, app.cursor, e->x);
            if (!(e->modifiers & MOD_SHIFT))
                app.anchor = app.cursor;
            return;
        }
        if (gfx_rect_contains(gear_rect(), e->x, e->y)) {
            open_options();
            return;
        }
        if (app.bar.hot != LOOK_SCROLL_NONE) {
            if (app.bar.hot == LOOK_SCROLL_THUMB) {
                app.bar.pressed = true;
                app.drag_from = e->y - look_scrollbar_thumb(&app.bar).y;
            } else {
                app.scroll += app.bar.hot == LOOK_SCROLL_PAGE_BACK ? -list_h() : list_h();
                clamp_scroll();
            }
            return;
        }
        if (e->y >= header_y() && e->y < list_y()) {
            int edge = header_edge_at(e->x, e->y);
            if (edge >= 0) {
                if (edge == app.last_edge && now - app.last_edge_ms < DOUBLE_MS) {
                    fit_edge(edge);             /* a double click: fit */
                    app.last_edge = -1;
                    return;
                }
                app.last_edge = edge;
                app.last_edge_ms = now;
                app.resizing = edge;
                app.resize_x0 = e->x;
                memcpy(app.resize_start, widths(), sizeof app.resize_start);
                return;
            }
            for (int c = 0; c < COL_COUNT; c++)
                if (e->x >= column_x(c) && e->x < column_x(c) + widths()[c]) {
                    sort_by((enum column)c);
                    break;
                }
            return;
        }
        long row = row_at(e->y);
        if (row >= 0) {
            app.selected = row;
            if (row == app.last_click_row && now - app.last_click_ms < DOUBLE_MS) {
                open_selected();
                app.last_click_ms = 0;
            } else {
                app.last_click_row = row;
                app.last_click_ms = now;
            }
        }
        return;
    }
    if (right_down) {
        long row = row_at(e->y);
        if (row >= 0) {
            app.selected = row;
            menu_show(e->x, e->y);
        }
    }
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

/* ------------------------------------------- the window and the tray -- */

static void tray_update(bool force)
{
    if (!tray_shown())
        return;
    char status[WM_TRAY_LABEL_MAX];
    index_status(status, sizeof status);
    bool busy = worker_busy();
    if (!force && busy == app.tray_busy && strcmp(status, app.tray_status) == 0)
        return;
    strlcpy(app.tray_status, status, sizeof app.tray_status);
    app.tray_busy = busy;
    char tip[96];
    snprintf(tip, sizeof tip, "Search - %s", status);
    tray_show(tip, busy, status);
}

static void window_sized(void)
{
    app.s = wm_window_surface(app.window);
    app.w = app.s->width;
    app.h = app.s->height;
    fit_columns();
    clamp_scroll();
}

static bool open_window(void)
{
    int err = 0;
    app.window = wm_window_open("Search", app.prefs.width, app.prefs.height, WM_FLAG_RESIZABLE,
                                "search", &err);
    if (app.window == NULL) {
        printf("search: can't open a window: %s\n", error_name(err));
        return false;
    }
    app.focused = true;
    app.resizing = -1;
    app.menu_open = false;
    window_sized();
    return true;
}

/* Minimized: into the tray (the window closes; everything else stays). */
static void to_tray(void)
{
    app.prefs.width = app.w;
    app.prefs.height = app.h;
    save_prefs();
    char status[WM_TRAY_LABEL_MAX];
    index_status(status, sizeof status);
    if (tray_show("Search", worker_busy(), status) < 0)
        return;                         /* no tray after all: stay minimized */
    tray_update(true);
    wm_window_close(app.window);
    app.window = NULL;
    app.s = NULL;
}

/* Out of the tray (or to the front), the search box ready for typing. */
static void show_window(bool select_all)
{
    if (app.window == NULL) {
        if (!open_window()) {
            app.gone = !tray_shown();
            return;
        }
        tray_hide();
    } else {
        wm_window_control(wm_window_id(app.window), WM_ACTION_ACTIVATE);
    }
    if (select_all) {
        app.anchor = 0;
        app.cursor = app.length;
    }
}

/* The settings window's hooks. */
static void options_changed(bool index_changed)
{
    if (index_changed)
        request_walk(true);
}

static void options_index_now(void)
{
    request_walk(false);
}

static bool options_indexing(void)
{
    return worker_busy();
}

static void open_options(void)
{
    static const struct options_hooks hooks = {
        .changed = options_changed,
        .index_now = options_index_now,
        .status = index_status,
        .indexing = options_indexing,
    };
    options_open(&app.prefs, app.settings, &hooks);
}

/* Handle one event (with the view held); true: redraw. */
static bool on_event(const struct wm_event *e)
{
    if (options_event(e))
        return false;
    switch (e->type) {
    case WM_EVENT_GONE:
        app.gone = true;
        return false;
    case WM_EVENT_TRAY:
        if (e->button == BUTTON_LEFT || e->button == BUTTON_MIDDLE)
            show_window(false);
        return true;
    case WM_EVENT_TRAY_MENU:
        switch (e->item) {
        case TRAY_SHOW:      show_window(false); return true;
        case TRAY_INDEX_NOW: request_walk(false); return true;
        case TRAY_SETTINGS:  open_options(); return false;
        case TRAY_QUIT:      app.gone = true; return false;
        default:             return false;
        }
    case WM_EVENT_SUMMON:
        show_window(true);
        return true;
    default:
        break;
    }
    if (e->window == NULL || e->window != app.window)
        return false;
    switch (e->type) {
    case WM_EVENT_CLOSE:
        app.gone = true;
        return false;
    case WM_EVENT_KEY:
        if (!on_key(&e->input))
            app.gone = true;
        return true;
    case WM_EVENT_POINTER:
        on_pointer(&e->input);
        return true;
    case WM_EVENT_RESIZE:
        window_sized();
        return true;
    case WM_EVENT_FOCUS:
        app.focused = e->on;
        return true;
    case WM_EVENT_VISIBLE:
        if (!e->on && app.prefs.tray && tray_available()) {
            to_tray();
            return false;
        }
        return e->on;
    default:
        return false;
    }
}

/* ------------------------------------------------------------ the worker -- */

/* Take what the worker finished; true: the window changed. Never with
 * the view held (the thread is joined). */
static bool worker_finished(void)
{
    struct index fresh;
    struct worker_result r;
    if (!worker_take(&fresh, &r))
        return false;
    if (r.job == WORKER_LOADING) {
        if (r.error == 0) {
            app.index = fresh;
            app.have = true;
            app.index_hash = r.options_hash;
            app.problem[0] = '\0';
            if (search_prefs_refresh_due(app.index.built_at, clock_now(),
                                         app.prefs.refresh_hours) || options_differ())
                request_walk(false);
        } else {
            if (r.error != -ENOENT)
                snprintf(app.problem, sizeof app.problem, "the saved index %s: built again",
                         r.why);
            request_walk(false);
        }
    } else if (r.error == 0) {
        /* The new index takes the old one's place; the selection stays
         * if the same path is still there. */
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
        if (app.selected >= 0)
            reveal(app.selected);
        app.cur = NULL;
    } else if (r.error != -EINTR) {
        snprintf(app.problem, sizeof app.problem, "indexing failed: %s", r.why);
    }
    if (!app.have)
        search_state_reset(&app.st);    /* its results were the walk's */
    return true;
}

/* Start what is wanted; when nothing runs, a walk when one is due. */
static void schedule(void)
{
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

/* How long to wait for the next event. */
static uint64_t next_timeout(void)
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
    return (uint64_t)left * 1000;
}

/* -------------------------------------------------- reference scenes -- */

/* The window drawn headless from a made-up index, for the pictures
 * Search keeps when it moves to kui (TK7; selftest.c hashes them). The
 * index's age is two hours by the clock, so the status line reads the
 * same in every run. */
#define SCENE_W 900
#define SCENE_H 520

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

static void scene_query(const char *text)
{
    strlcpy(app.text, text, sizeof app.text);
    app.length = app.cursor = app.anchor = strlen(app.text);
    text_changed();
}

static void options_status(char *out, size_t size)
{
    index_status(out, size);
}

static bool options_never_busy(void)
{
    return false;
}

int search_scene(int which, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    memset(&app, 0, sizeof app);
    app.selected = app.resizing = app.last_click_row = app.last_edge = -1;
    app.px = app.py = -1;
    prefs_defaults(&app.prefs);
    search_state_init(&app.st);
    int result = -ENOMEM;
    if (!scene_index(&app.index))
        goto done;
    app.have = true;
    app.cur = &app.index;
    load_icon(&app.icon_folder, app.icon_pixels[0], "/res/folder.bmp");
    load_icon(&app.icon_file, app.icon_pixels[1], "/res/file.bmp");
    load_icon(&app.icon_gear, app.icon_pixels[2], "/res/settings.bmp");

    if (which == SEARCH_SCENE_OPTIONS || which == SEARCH_SCENE_FOLDERS) {
        prefs_list_add(app.prefs.folders, &app.prefs.folder_count, SEARCH_PLACES_MAX,
                       "/home/ana");
        prefs_list_add(app.prefs.skip, &app.prefs.skip_count, PREFS_SKIP_MAX,
                       "/home/ana/music");
        static const struct options_hooks hooks = {
            .status = options_status, .indexing = options_never_busy,
        };
        result = options_scene(which == SEARCH_SCENE_FOLDERS ? 1 : 0, &app.prefs, &hooks, out);
        goto done;
    }

    uint32_t *pixels = malloc((size_t)SCENE_W * SCENE_H * 4);
    if (pixels == NULL)
        goto done;
    gfx_surface_init(out, pixels, SCENE_W, SCENE_H, SCENE_W);
    app.s = out;
    app.w = SCENE_W;
    app.h = SCENE_H;
    app.focused = true;
    app.headless = true;
    fit_columns();
    switch (which) {
    case SEARCH_SCENE_RESULTS:
        scene_query("report");
        move_selection(2);                      /* the second row chosen */
        app.px = 300;                           /* the pointer on the fourth */
        app.py = list_y() + 3 * ROW_H + 5;
        break;
    case SEARCH_SCENE_MENU:
        scene_query("re");
        app.selected = 1;
        menu_show(220, list_y() + 2 * ROW_H);
        app.menu_hot = 2;
        break;
    default:                                    /* SEARCH_SCENE_EMPTY */
        scene_query("zebra");
        break;
    }
    draw();
    result = 0;
done:
    if (app.have)
        index_free(&app.index);
    search_state_free(&app.st);
    memset(&app, 0, sizeof app);
    if (result < 0 && out->pixels != NULL) {
        free(out->pixels);
        memset(out, 0, sizeof *out);
    }
    return result;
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
    bool start_in_tray = argc == 2 && strcmp(argv[1], "--tray") == 0;
    if (!start_in_tray && (argc > 2 || (argc == 2 && argv[1][0] == '-')))
        return usage();
    if (argc == 2 && !start_in_tray) {
        strlcpy(app.text, argv[1], sizeof app.text);
        app.length = app.cursor = app.anchor = strlen(app.text);
    }
    app.selected = -1;
    app.resizing = -1;
    app.last_click_row = -1;
    app.last_edge = -1;
    app.settings = settings_open(SEARCH_PREFS_DOMAIN);
    prefs_load(app.settings, &app.prefs);
    search_state_init(&app.st);
    index_init(&app.index);
    load_icon(&app.icon_folder, app.icon_pixels[0], "/res/folder.bmp");
    load_icon(&app.icon_file, app.icon_pixels[1], "/res/file.bmp");
    load_icon(&app.icon_gear, app.icon_pixels[2], "/res/settings.bmp");

    if (start_in_tray && tray_available()) {
        char status[WM_TRAY_LABEL_MAX];
        index_status(status, sizeof status);
        if (tray_show("Search", false, status) < 0 && !open_window())
            return 1;
    } else if (!open_window()) {
        return 1;
    }
    if (!worker_load())
        request_walk(false);

    view_begin();
    draw();
    view_end();
    while (!app.gone) {
        struct wm_event e;
        int r = wm_wait_event(&e, next_timeout());
        if (r < 0)
            break;
        bool redraw = r == 0;           /* a tick: progress, the age */
        if (worker_done())
            redraw |= worker_finished();
        schedule();

        view_begin();
        if (r > 0)
            redraw |= on_event(&e);
        if (app.gone) {
            view_end();
            break;
        }
        /* Results that no longer fit the index (it was swapped), or new
         * entries in a walk shown live. */
        uint64_t now = uptime_ms();
        if (app.cur != NULL && !results_valid()) {
            search();
            redraw = true;
        } else if (walking_live() && app.cur->version != app.st.version &&
                   now - app.last_search >= REFRESH_MS) {
            search();
            redraw = true;
        }
        if (redraw)
            draw();
        view_end();
        if (r == 0) {
            tray_update(false);
            options_refresh();
        }
    }
    if (app.window != NULL) {
        app.prefs.width = app.w;
        app.prefs.height = app.h;
        save_prefs();
        wm_window_close(app.window);
    }
    options_close();
    tray_hide();
    worker_cancel();
    if (app.have)
        index_free(&app.index);
    search_state_free(&app.st);
    settings_close(app.settings);
    return 0;
}
