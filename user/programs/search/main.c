/*
 * main.c - Search's window (search.h says what it does).
 *
 *   +-----------------------------------------------------------+
 *   | [ search box ......................................... ]  |
 *   | Name          | Path              | Size  | Date modified |
 *   | notes.txt     | /home/alice       | 2 KB  | 2026-12-01 .. |
 *   | ...                                                       |
 *   | 1,234 objects                     Indexing /disk/... 42 k |
 *   +-----------------------------------------------------------+
 *
 * The keyboard stays in the search box: typing searches at once, the
 * arrow keys and Page Up/Down move the selection in the list, Enter
 * opens it, Ctrl+Enter opens the folder it is in, Ctrl+Shift+C copies
 * its full path, Esc clears the box (and closes when it is empty), F5
 * indexes again. A click selects, a double click opens, a right click
 * has a menu. Column headers sort (again: the other way round) and
 * their edges can be dragged.
 */
#include "search.h"
#include "clipboard.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "look/look.h"
#include "lib/time.h"

#define TOP_H        46
#define HEADER_H     26
#define ROW_H        22
#define STATUS_H     26
#define ICON_SIZE    16
#define QUERY_MAX    256
#define MIN_COLUMN   50
#define DOUBLE_MS    450
#define REFRESH_MS   700     /* re-run the search this often while indexing */

/* Duplicates of places that are walked anyway (bind mounts). */
static const char *const skip_places[] = { "/config", "/disk/Kovalen/Home" };

enum menu_item { MENU_OPEN, MENU_OPEN_FOLDER, MENU_COPY_PATH, MENU_COPY_NAME,
                 MENU_PROPERTIES, MENU_COUNT };
static const char *const menu_labels[MENU_COUNT] = {
    "Open", "Open folder", "Copy full path", "Copy name", "Properties",
};
static const char *const menu_keys[MENU_COUNT] = {
    "Enter", "Ctrl+Enter", "Ctrl+Shift+C", NULL, NULL,
};

static struct {
    struct wm_window  *window;
    struct gfx_surface *s;
    int32_t  w, h;
    bool     focused, gone;

    struct index index;
    char     text[QUERY_MAX];
    size_t   length, cursor, anchor;
    struct query query;

    uint32_t *results;
    size_t   result_count;
    uint64_t searched_version;
    uint64_t last_search;

    long     selected;          /* index into results, -1 none          */
    int64_t  scroll;            /* first row's pixel offset              */
    enum column sort;
    bool     descending;
    int32_t  widths[COL_COUNT];

    struct look_scrollbar bar;
    int64_t  drag_from;         /* scroll bar drag: offset in the thumb  */
    int      resizing;          /* column being resized, -1 none          */
    int32_t  resize_x0, resize_w0;
    long     last_click_row;
    uint64_t last_click_ms;

    bool     menu_open;
    struct gfx_rect menu_rect;
    int      menu_hot;
    int32_t  px, py;            /* the pointer                           */

    struct gfx_surface icon_folder, icon_file;
    uint32_t icon_pixels[2][ICON_SIZE * ICON_SIZE];
} app;

/* ------------------------------------------------------------ layout -- */

static struct gfx_rect field_rect(void) { return gfx_rect_make(10, 8, app.w - 20, LOOK_FIELD_H); }
static int32_t header_y(void) { return TOP_H; }
static int32_t list_y(void) { return TOP_H + HEADER_H; }
static int32_t list_h(void) { int32_t h = app.h - list_y() - STATUS_H; return h > 0 ? h : 0; }
static int64_t content_h(void) { return (int64_t)app.result_count * ROW_H; }

/* Name and Path share what Size and Date leave. */
static void fit_columns(void)
{
    int32_t room = app.w - LOOK_SCROLLBAR_SIZE - app.widths[COL_SIZE] - app.widths[COL_DATE];
    if (app.widths[COL_NAME] <= 0)
        app.widths[COL_NAME] = room * 2 / 5;
    if (app.widths[COL_NAME] > room - MIN_COLUMN)
        app.widths[COL_NAME] = room - MIN_COLUMN;
    if (app.widths[COL_NAME] < MIN_COLUMN)
        app.widths[COL_NAME] = MIN_COLUMN;
    app.widths[COL_PATH] = room - app.widths[COL_NAME];
    if (app.widths[COL_PATH] < MIN_COLUMN)
        app.widths[COL_PATH] = MIN_COLUMN;
}

static int32_t column_x(int c)
{
    int32_t x = 0;
    for (int i = 0; i < c; i++)
        x += app.widths[i];
    return x;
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

/* ----------------------------------------------------------- search -- */

static void search(void)
{
    uint32_t keep = app.selected >= 0 && (size_t)app.selected < app.result_count
                  ? app.results[app.selected] : SEARCH_NO_PARENT;
    app.text[app.length] = '\0';
    query_parse(&app.query, app.text);
    uint32_t *r;
    size_t n;
    if (search_run(&app.index, &app.query, app.sort, app.descending, &r, &n)) {
        free(app.results);
        app.results = r;
        app.result_count = n;
    }
    app.searched_version = app.index.version;
    app.last_search = uptime_ms();
    /* Keep the same item selected if it is still there. */
    app.selected = -1;
    if (keep != SEARCH_NO_PARENT)
        for (size_t i = 0; i < app.result_count; i++)
            if (app.results[i] == keep) {
                app.selected = (long)i;
                break;
            }
    if (app.selected < 0 && app.result_count > 0 && app.length > 0)
        app.selected = 0;
    clamp_scroll();
}

static void text_changed(void)
{
    app.scroll = 0;
    app.selected = -1;
    search();
}

/* --------------------------------------------------------- drawing -- */

void search_format_size(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024)
        snprintf(out, size, "%lu B", (unsigned long)bytes);
    else if (bytes < 1024 * 1024)
        snprintf(out, size, "%lu KB", (unsigned long)((bytes + 1023) / 1024));
    else if (bytes < 1024ull * 1024 * 1024)
        snprintf(out, size, "%lu.%lu MB", (unsigned long)(bytes >> 20),
                 (unsigned long)((bytes & 0xFFFFF) * 10 >> 20));
    else
        snprintf(out, size, "%lu.%lu GB", (unsigned long)(bytes >> 30),
                 (unsigned long)((bytes & 0x3FFFFFFF) * 10 >> 30));
}

void search_format_date(int64_t seconds, char *out, size_t size)
{
    if (seconds <= 0) {
        out[0] = '\0';
        return;
    }
    struct date_time dt;
    time_from_unix(seconds, &dt);
    snprintf(out, size, "%d-%02u-%02u %02u:%02u", (int)dt.year, dt.month, dt.day, dt.hour,
             dt.minute);
}

/* 12345678 -> "12,345,678". */
static void format_count(size_t n, char *out, size_t size)
{
    char digits[32];
    snprintf(digits, sizeof digits, "%lu", (unsigned long)n);
    size_t len = strlen(digits), o = 0;
    for (size_t i = 0; i < len && o + 2 < size; i++) {
        if (i > 0 && (len - i) % 3 == 0)
            out[o++] = ',';
        out[o++] = digits[i];
    }
    out[o] = '\0';
}

static void draw_header(struct gfx_surface *s)
{
    static const char *const titles[COL_COUNT] = { "Name", "Path", "Size", "Date modified" };
    const struct gfx_font *font = look_font(LOOK_FONT_SMALL);
    gfx_fill_rect(s, gfx_rect_make(0, header_y(), app.w, HEADER_H), LOOK_TOOLBAR);
    for (int c = 0; c < COL_COUNT; c++) {
        int32_t x = column_x(c), w = app.widths[c];
        struct gfx_rect r = gfx_rect_make(x, header_y(), w, HEADER_H);
        if (gfx_rect_contains(r, app.px, app.py) && app.resizing < 0 && !app.menu_open)
            gfx_fill_rect(s, r, LOOK_HOVER);
        gfx_draw_text_in(s, font, gfx_rect_make(x + 8, header_y(), w - 24, HEADER_H), titles[c],
                         c == COL_SIZE ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT,
                         app.sort == (enum column)c ? LOOK_TEXT : LOOK_TEXT_2);
        if (app.sort == (enum column)c)
            look_chevron(s, (float)(x + w - 10), (float)header_y() + HEADER_H / 2.0f,
                         app.descending ? 1 : 0, LOOK_TEXT_2);
        look_separator_v(s, x + w - 1, header_y() + 5, HEADER_H - 10);
    }
    look_separator(s, 0, list_y() - 1, app.w);
}

static void draw_row(struct gfx_surface *s, long row, int32_t y)
{
    const struct index *ix = &app.index;
    uint32_t i = app.results[row];
    const struct entry *e = &ix->entries[i];
    const struct gfx_font *font = look_font(LOOK_FONT_NORMAL);
    int32_t list_w = app.w - LOOK_SCROLLBAR_SIZE;
    struct gfx_rect band = gfx_rect_make(0, y, list_w, ROW_H);
    if (row == app.selected)
        gfx_fill_rect(s, band, app.focused ? LOOK_ACCENT : LOOK_SELECTION_DIM);
    else if (gfx_rect_contains(band, app.px, app.py) && !app.menu_open && app.py >= list_y())
        gfx_fill_rect(s, band, LOOK_HOVER);
    int32_t text_y = y + (ROW_H - 17) / 2;

    /* Name: icon, then the name with the matched part highlighted. */
    const char *name = index_name(ix, i);
    struct gfx_surface *icon = e->is_dir ? &app.icon_folder : &app.icon_file;
    gfx_blend(s, 6, y + (ROW_H - ICON_SIZE) / 2, icon, gfx_surface_rect(icon), 255);
    int32_t nx = 6 + ICON_SIZE + 6, nw = app.widths[COL_NAME] - (nx + 6);
    size_t hs, hl;
    if (row != app.selected && query_highlight(&app.query, name, &hs, &hl)) {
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
        gfx_draw_text_fit(s, font, x + 8, text_y, text, app.widths[COL_PATH] - 16, dim);
    x = column_x(COL_SIZE);
    if (!e->is_dir) {
        search_format_size(e->size, text, sizeof text);
        gfx_draw_text_in(s, font, gfx_rect_make(x + 8, y, app.widths[COL_SIZE] - 24, ROW_H),
                         text, GFX_ALIGN_RIGHT, dim);
    }
    x = column_x(COL_DATE);
    search_format_date(e->modified, text, sizeof text);
    gfx_draw_text_fit(s, font, x + 8, text_y, text, app.widths[COL_DATE] - 16, dim);
}

static void draw_status(struct gfx_surface *s)
{
    const struct gfx_font *font = look_font(LOOK_FONT_SMALL);
    int32_t y = app.h - STATUS_H;
    gfx_fill_rect(s, gfx_rect_make(0, y, app.w, STATUS_H), LOOK_TOOLBAR);
    look_separator(s, 0, y, app.w);
    char count[32], left[96], right[SEARCH_PATH_MAX + 96];
    format_count(app.result_count, count, sizeof count);
    snprintf(left, sizeof left, "%s object%s", count, app.result_count == 1 ? "" : "s");
    if (app.selected >= 0 && (size_t)app.selected < app.result_count) {
        const struct entry *e = &app.index.entries[app.results[app.selected]];
        if (!e->is_dir) {
            char size[32];
            search_format_size(e->size, size, sizeof size);
            size_t n = strlen(left);
            snprintf(left + n, sizeof left - n, "  -  1 selected, %s", size);
        }
    }
    format_count(app.index.files + app.index.folders, count, sizeof count);
    if (app.index.walking)
        snprintf(right, sizeof right, "Indexing... %s found  -  %s", count, app.index.now);
    else
        snprintf(right, sizeof right, "%s indexed in %lu.%lu s%s", count,
                 (unsigned long)(app.index.walk_ms / 1000),
                 (unsigned long)(app.index.walk_ms % 1000 / 100),
                 app.index.unreadable ? " (some folders could not be read)" : "");
    int32_t lw = gfx_text_width(font, left) + 16;
    gfx_draw_text_in(s, font, gfx_rect_make(10, y, lw, STATUS_H), left, GFX_ALIGN_LEFT,
                     LOOK_TEXT_2);
    gfx_draw_text_in(s, font, gfx_rect_make(10 + lw, y, app.w - lw - 20, STATUS_H), right,
                     GFX_ALIGN_RIGHT, LOOK_TEXT_3);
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
    long first = (long)(app.scroll / ROW_H);
    for (long row = first; row < (long)app.result_count; row++) {
        int32_t y = list_y() + (int32_t)((int64_t)row * ROW_H - app.scroll);
        if (y >= list_y() + list_h())
            break;
        draw_row(&clip, row, y);
    }
    if (app.result_count == 0) {
        const char *msg = app.index.walking ? "Looking..." : "Nothing found";
        gfx_draw_text_in(&clip, look_font(LOOK_FONT_NORMAL),
                         gfx_rect_make(0, list_y() + 20, app.w, 24), msg, GFX_ALIGN_CENTER,
                         LOOK_TEXT_3);
    }
    app.bar.rect = gfx_rect_make(app.w - LOOK_SCROLLBAR_SIZE, list_y(), LOOK_SCROLLBAR_SIZE,
                                 list_h());
    app.bar.vertical = true;
    app.bar.total = content_h();
    app.bar.visible = list_h();
    app.bar.position = app.scroll;
    look_scrollbar_draw(&clip, &app.bar);

    draw_status(s);
    draw_menu(s);
    wm_window_present(app.window, NULL, 0);
}

/* ---------------------------------------------------------- actions -- */

static bool selected_path(char *out, size_t size)
{
    if (app.selected < 0 || (size_t)app.selected >= app.result_count)
        return false;
    return index_path(&app.index, app.results[app.selected], out, size);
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
    const struct entry *e = &app.index.entries[app.results[app.selected]];
    const char *name = index_name(&app.index, app.results[app.selected]);
    if (e->is_dir)
        launch("files", path, NULL);
    else if (has_extension(name, images))
        launch("imgview", path, NULL);
    else if (has_extension(name, audio))
        launch("music", path, NULL);
    else if (is_program(path))
        launch(path, NULL, NULL);
    else
        launch("notepad", path, NULL);
}

static void open_folder(void)
{
    char folder[SEARCH_PATH_MAX];
    if (app.selected < 0 || (size_t)app.selected >= app.result_count)
        return;
    if (index_folder(&app.index, app.results[app.selected], folder, sizeof folder))
        launch("files", folder, NULL);
}

static void copy_selected(bool whole_path)
{
    char path[SEARCH_PATH_MAX];
    if (!selected_path(path, sizeof path))
        return;
    const char *text = whole_path ? path : index_name(&app.index, app.results[app.selected]);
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
    if (app.result_count == 0)
        return;
    long n = (long)app.result_count;
    long at = app.selected < 0 ? (by > 0 ? -1 : n) : app.selected;
    at += by;
    if (at < 0)
        at = 0;
    if (at >= n)
        at = n - 1;
    app.selected = at;
    reveal(at);
}

static void reindex(void)
{
    index_start(&app.index, "/");
    search();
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
    case KEY_F5:        reindex(); return true;
    case KEY_MENU:
        if (app.selected >= 0) {
            int32_t y = list_y() + (int32_t)((int64_t)app.selected * ROW_H - app.scroll) + ROW_H;
            menu_show(40, y);
        }
        return true;
    case KEY_HOME:
        if (ctrl) { app.selected = 0; reveal(0); }
        else { app.cursor = 0; if (!shift) app.anchor = 0; }
        return true;
    case KEY_END:
        if (ctrl) { move_selection((long)app.result_count); }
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
    return row < (int64_t)app.result_count ? (long)row : -1;
}

/* The column edge under x in the header (for resizing), or -1. */
static int edge_at(int32_t x)
{
    for (int c = 0; c < COL_COUNT - 1; c++) {
        int32_t edge = column_x(c) + app.widths[c];
        if (x >= edge - 4 && x <= edge + 4)
            return c;
    }
    return -1;
}

static void on_pointer(const struct input_event *e)
{
    app.px = e->x;
    app.py = e->y;
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool right_down = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);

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
            int32_t w = app.resize_w0 + (e->x - app.resize_x0);
            app.widths[app.resizing] = w < MIN_COLUMN ? MIN_COLUMN : w;
            fit_columns();          /* Path takes what is left */
        } else {
            app.resizing = -1;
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
        if (gfx_rect_contains(field_rect(), e->x, e->y)) {
            app.cursor = look_field_offset(field_rect(), app.text, app.length, app.cursor, e->x);
            if (!(e->modifiers & MOD_SHIFT))
                app.anchor = app.cursor;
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
            int edge = edge_at(e->x);
            if (edge >= 0) {
                app.resizing = edge;
                app.resize_x0 = e->x;
                app.resize_w0 = app.widths[edge];
                return;
            }
            for (int c = 0; c < COL_COUNT; c++)
                if (e->x >= column_x(c) && e->x < column_x(c) + app.widths[c]) {
                    if (app.sort == (enum column)c)
                        app.descending = !app.descending;
                    else {
                        app.sort = (enum column)c;
                        app.descending = c == COL_SIZE || c == COL_DATE;
                    }
                    search();
                    break;
                }
            return;
        }
        long row = row_at(e->y);
        if (row >= 0) {
            uint64_t now = uptime_ms();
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

/* --------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return search_selftest();
    if (argc >= 2 && strcmp(argv[1], "--bench") == 0)
        return search_bench(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "--print") == 0)
        return search_print(argc, argv);
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        printf("usage: search [WORDS]    find files and folders by name\n"
               "       search --print [--in DIR] [--sort name|size|date|path] WORDS...\n"
               "                         print them (the console's 'search')\n"
               "       search --selftest check the search rules\n");
        return 2;
    }
    if (argc == 2) {
        strlcpy(app.text, argv[1], sizeof app.text);
        app.length = app.cursor = app.anchor = strlen(app.text);
    }
    app.selected = -1;
    app.resizing = -1;
    app.last_click_row = -1;
    app.focused = true;
    app.widths[COL_SIZE] = 90;
    app.widths[COL_DATE] = 140;
    load_icon(&app.icon_folder, app.icon_pixels[0], "/res/folder.bmp");
    load_icon(&app.icon_file, app.icon_pixels[1], "/res/file.bmp");

    int err = 0;
    app.window = wm_window_open("Search", 960, 600, WM_FLAG_RESIZABLE, "search", &err);
    if (app.window == NULL) {
        printf("search: can't open a window: %s\n", error_name(err));
        return 1;
    }
    app.s = wm_window_surface(app.window);
    app.w = app.s->width;
    app.h = app.s->height;
    fit_columns();

    index_init(&app.index);
    app.index.skip = skip_places;
    app.index.skip_count = sizeof skip_places / sizeof skip_places[0];
    index_start(&app.index, "/");
    search();
    draw();

    while (!app.gone) {
        /* While indexing: walk a little, then look at the events. */
        uint64_t timeout = app.index.walking ? 0 : TIMEOUT_FOREVER;
        struct wm_event e;
        int r = wm_wait_event(&e, timeout);
        if (r < 0)
            break;
        bool redraw = false;
        if (r > 0) {
            switch (e.type) {
            case WM_EVENT_GONE:
                app.gone = true;
                break;
            case WM_EVENT_CLOSE:
                app.gone = true;
                break;
            case WM_EVENT_KEY:
                if (!on_key(&e.input))
                    app.gone = true;
                redraw = true;
                break;
            case WM_EVENT_POINTER:
                on_pointer(&e.input);
                redraw = true;
                break;
            case WM_EVENT_RESIZE:
                app.s = wm_window_surface(app.window);
                app.w = app.s->width;
                app.h = app.s->height;
                fit_columns();
                clamp_scroll();
                redraw = true;
                break;
            case WM_EVENT_FOCUS:
                app.focused = e.on;
                redraw = true;
                break;
            case WM_EVENT_VISIBLE:
                redraw = e.on;
                break;
            default:
                break;
            }
            if (app.gone)
                break;
        }
        if (app.index.walking) {
            bool still = index_step(&app.index, 12);
            uint64_t now = uptime_ms();
            if (!still || now - app.last_search >= REFRESH_MS) {
                if (app.index.version != app.searched_version || !still)
                    search();
                redraw = true;
            }
        }
        if (redraw)
            draw();
    }
    wm_window_close(app.window);
    index_free(&app.index);
    free(app.results);
    return 0;
}
