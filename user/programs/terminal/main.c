/*
 * main.c - the Terminal window. See terminal.h.
 *
 *     terminal              a shell in the home of the files ("/")
 *     terminal /disk/docs   ... starting in that folder
 *     terminal --selftest   check the text grid (selftest.c)
 *
 * KEYS
 *   everything typed goes to the shell (or the program it runs)
 *   Ctrl+C                 copy when text is selected, else stop the
 *                          running program (as in Windows Terminal)
 *   Ctrl+V, Ctrl+Shift+V, Shift+Insert   paste
 *   Ctrl+Shift+C           copy
 *   Shift+Page Up / Down   scroll back / forward by a page
 * MOUSE
 *   wheel                  scroll back
 *   drag                   select (double-click: nothing special yet)
 *   right-click            copy the selection, or paste when none
 *
 * `exit` (or closing the window) ends the shell; its programs are stopped.
 */
#include "learnos.h"
#include "clipboard.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "terminal.h"

#define PAD          6              /* around the text                     */
#define SCROLLBAR_W  10
#define WHEEL_LINES  3
#define READ_BUDGET  (256 * 1024)   /* shell output taken before a redraw  */

/* Colours are 0xAARRGGBB (gfx.h): opaque. */
#define OPAQUE(rgb)  (0xFF000000u | (rgb))

/* "Campbell", the Windows Terminal colours (made opaque in main). */
static uint32_t palette[17] = {
    0x0C0C0C, 0xC50F1F, 0x13A10E, 0xC19C00, 0x0037DA, 0x881798, 0x3A96DD, 0xCCCCCC,
    0x767676, 0xE74856, 0x16C60C, 0xF9F1A5, 0x3B78FF, 0xB4009E, 0x61D6D6, 0xF2F2F2,
    0xCCCCCC,                       /* GRID_DEFAULT */
};
#define BACKGROUND   OPAQUE(0x0C0C0C)
#define SELECTION    OPAQUE(0x264F78)
#define CURSOR       OPAQUE(0xCCCCCC)

struct position {
    uint64_t line;
    int32_t  col;
};

static struct {
    struct wm_window *window;
    const struct gfx_font *font;
    int32_t  cell_w, cell_h;
    struct grid grid;
    int      shell;                 /* the terminal handle                 */
    bool     focused, visible, dirty;
    /* How far up the view is scrolled, in lines (0: following the
     * output, the normal case). */
    uint64_t back;
    /* Selection: from `anchor` to `end` (either order). */
    bool     selecting, selected;
    struct position anchor, end;
} app;

/* --------------------------------------------------------- geometry -- */

static void fit_grid(void)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    grid_resize(&app.grid, (s->width - 2 * PAD - SCROLLBAR_W) / app.cell_w,
                (s->height - 2 * PAD) / app.cell_h);
}

static uint64_t max_back(void)
{
    return grid_top(&app.grid) - grid_oldest(&app.grid);
}

static uint64_t view_top(void)
{
    uint64_t limit = max_back();
    if (app.back > limit)
        app.back = limit;
    return grid_top(&app.grid) - app.back;
}

static void scroll_by(int64_t lines)
{
    if (lines > 0) {                    /* back, into the history */
        app.back += (uint64_t)lines;
        if (app.back > max_back())
            app.back = max_back();
    } else {
        uint64_t forward = (uint64_t)-lines;
        app.back = app.back > forward ? app.back - forward : 0;
    }
    app.dirty = true;
}

/* The cell under a point of the window (clamped to the text). */
static struct position cell_at(int32_t x, int32_t y)
{
    int32_t col = (x - PAD + app.cell_w / 2) / app.cell_w;
    int32_t row = (y - PAD) / app.cell_h;
    if (col < 0)
        col = 0;
    if (col > app.grid.cols)
        col = app.grid.cols;
    if (row < 0)
        row = 0;
    if (row >= app.grid.rows)
        row = app.grid.rows - 1;
    return (struct position){ view_top() + (uint64_t)row, col };
}

static bool before(struct position a, struct position b)
{
    return a.line < b.line || (a.line == b.line && a.col < b.col);
}

static void selection_range(struct position *from, struct position *to)
{
    if (before(app.end, app.anchor)) {
        *from = app.end;
        *to = app.anchor;
    } else {
        *from = app.anchor;
        *to = app.end;
    }
}

static bool cell_selected(uint64_t line, int32_t col)
{
    if (!app.selected)
        return false;
    struct position from, to, here = { line, col };
    selection_range(&from, &to);
    return !before(here, from) && before(here, to);
}

/* ---------------------------------------------------------- drawing -- */

static void draw(void)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    gfx_reset_clip(s);
    gfx_fill_rect(s, gfx_rect_make(0, 0, s->width, s->height), BACKGROUND);
    const struct grid *g = &app.grid;
    uint64_t top = view_top();
    char utf8[4];
    for (int32_t r = 0; r < g->rows; r++) {
        uint64_t line = top + (uint64_t)r;
        const struct cell *c = grid_line(g, line);
        int32_t y = PAD + r * app.cell_h;
        for (int32_t col = 0; col < g->cols; col++) {
            int32_t x = PAD + col * app.cell_w;
            bool cursor = line == grid_top(g) + (uint64_t)g->row && col == g->col;
            uint32_t ink = palette[c[col].fg <= GRID_DEFAULT ? c[col].fg : GRID_DEFAULT];
            if (cell_selected(line, col))
                gfx_fill_rect(s, gfx_rect_make(x, y, app.cell_w, app.cell_h), SELECTION);
            if (cursor && app.focused) {
                gfx_fill_rect(s, gfx_rect_make(x, y, app.cell_w, app.cell_h), CURSOR);
                ink = BACKGROUND;
            } else if (cursor) {
                gfx_draw_rect(s, gfx_rect_make(x, y, app.cell_w, app.cell_h), 1, CURSOR);
            }
            if (c[col].ch == ' ')
                continue;
            size_t n = gfx_utf8_encode(c[col].ch, utf8);
            if (n > 0)
                gfx_draw_text_n(s, app.font, x, y, utf8, n, ink);
        }
    }
    /* The scroll bar: only when there is something to scroll to. */
    uint64_t history = grid_top(g) - grid_oldest(g);
    if (history > 0) {
        int32_t track_h = s->height - 2 * PAD;
        uint64_t total = history + (uint64_t)g->rows;
        int32_t thumb_h = (int32_t)((uint64_t)track_h * (uint64_t)g->rows / total);
        if (thumb_h < 20)
            thumb_h = 20;
        uint64_t above = top - grid_oldest(g);
        int32_t thumb_y = PAD + (int32_t)((uint64_t)(track_h - thumb_h) * above /
                                          (history > 0 ? history : 1));
        /* A slim rounded pill with no track, like the other apps' scroll
         * bars (look/look.h): brighter while scrolled back. */
        int32_t x = s->width - SCROLLBAR_W + 2;
        gfx_fill_round_rect(s, gfx_rect_make(x, thumb_y, SCROLLBAR_W - 4, thumb_h),
                            (SCROLLBAR_W - 4) / 2,
                            app.back > 0 ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x90)
                                         : gfx_rgba(0xFF, 0xFF, 0xFF, 0x50));
    }
    wm_window_present(app.window, NULL, 0);
    app.dirty = false;
}

/* -------------------------------------------------------- clipboard -- */

static void copy_selection(void)
{
    if (!app.selected)
        return;
    struct position from, to;
    selection_range(&from, &to);
    size_t length = grid_text(&app.grid, from.line, from.col, to.line, to.col, NULL, 0);
    char *text = malloc(length + 1);
    if (text == NULL)
        return;
    grid_text(&app.grid, from.line, from.col, to.line, to.col, text, length + 1);
    if (length > 0)
        clipboard_put_text(text, length);
    free(text);
    app.selected = false;
    app.dirty = true;
}

static void send_text(const char *text, size_t length)
{
    while (length > 0) {
        long taken = terminal_write(app.shell, text, length, TERMINAL_INPUT_TEXT);
        if (taken <= 0)
            return;                     /* full: the rest is dropped */
        text += taken;
        length -= (size_t)taken;
    }
}

static void paste(void)
{
    size_t length;
    char *text = clipboard_get_text(&length, NULL);
    if (text == NULL)
        return;
    /* Windows line ends become plain ones; a pasted line ends with Enter. */
    size_t n = 0;
    for (size_t i = 0; i < length; i++)
        if (text[i] != '\r')
            text[n++] = text[i];
    send_text(text, n);
    free(text);
    app.back = 0;
    app.dirty = true;
}

/* ------------------------------------------------------------ input -- */

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;
    bool alt = (e->modifiers & MOD_ALT) != 0;

    if (ctrl && !alt && e->key == KEY_C && (shift || app.selected)) {
        copy_selection();
        return;
    }
    if ((ctrl && !alt && e->key == KEY_V) || (shift && !ctrl && e->key == KEY_INSERT)) {
        paste();
        return;
    }
    if (shift && !ctrl && (e->key == KEY_PAGE_UP || e->key == KEY_PAGE_DOWN)) {
        int64_t page = app.grid.rows > 1 ? app.grid.rows - 1 : 1;
        scroll_by(e->key == KEY_PAGE_UP ? page : -page);
        return;
    }
    if (e->key == KEY_LEFT_SHIFT || e->key == KEY_RIGHT_SHIFT || e->key == KEY_LEFT_CTRL ||
        e->key == KEY_RIGHT_CTRL || e->key == KEY_LEFT_ALT || e->key == KEY_RIGHT_ALT)
        return;                         /* modifiers alone: nothing to type */

    /* Typing: back to the bottom, the selection goes. */
    if (app.back != 0 || app.selected) {
        app.back = 0;
        app.selected = false;
        app.dirty = true;
    }
    struct input_event key = *e;
    terminal_write(app.shell, &key, sizeof key, TERMINAL_INPUT_KEYS);
}

static void on_pointer(const struct input_event *e)
{
    if (e->wheel != 0) {
        scroll_by((int64_t)e->wheel * WHEEL_LINES);
        return;
    }
    bool left_down = (e->changed & e->buttons & BUTTON_LEFT) != 0;
    bool left_up = (e->changed & ~e->buttons & BUTTON_LEFT) != 0;
    bool right_down = (e->changed & e->buttons & BUTTON_RIGHT) != 0;

    if (right_down) {
        if (app.selected)
            copy_selection();
        else
            paste();
        return;
    }
    if (left_down) {
        app.anchor = app.end = cell_at(e->x, e->y);
        app.selecting = true;
        app.selected = false;
        app.dirty = true;
        return;
    }
    if (app.selecting) {
        /* Dragging past the top or bottom edge scrolls. */
        struct gfx_surface *s = wm_window_surface(app.window);
        if (e->y < 0)
            scroll_by(1);
        else if (e->y >= s->height)
            scroll_by(-1);
        struct position at = cell_at(e->x, e->y);
        if (at.line != app.end.line || at.col != app.end.col) {
            app.end = at;
            app.selected = at.line != app.anchor.line || at.col != app.anchor.col;
            app.dirty = true;
        }
        if (left_up)
            app.selecting = false;
    }
}

/* The shell printed something (or ended). False when it has ended. */
static bool on_shell(void)
{
    char buffer[4096];
    size_t taken = 0;
    while (taken < READ_BUDGET) {
        long n = terminal_read(app.shell, buffer, sizeof buffer);
        if (n < 0)
            return false;               /* -EPIPE: the shell has ended */
        if (n == 0)
            break;
        uint64_t old_lines = app.grid.lines;
        grid_feed(&app.grid, buffer, (size_t)n);
        /* Scrolled back: keep looking at the same lines. */
        if (app.back > 0)
            app.back += app.grid.lines - old_lines;
        taken += (size_t)n;
        app.dirty = true;
    }
    return true;
}

/* ------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return terminal_selftest();
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        printf("usage: terminal [FOLDER] | --selftest\n");
        return 2;
    }

    for (size_t i = 0; i < sizeof palette / sizeof palette[0]; i++)
        palette[i] = OPAQUE(palette[i]);
    app.font = gfx_font_get(GFX_FONT_MONO, 16);
    const struct gfx_glyph *m = gfx_font_glyph(app.font, 'M');
    app.cell_w = (m->advance + 8) / 16;
    app.cell_h = app.font->line_height;
    if (app.cell_w < 1)
        app.cell_w = 8;

    int32_t cols = 90, rows = 28;
    int err = 0;
    app.window = wm_window_open("Terminal", cols * app.cell_w + 2 * PAD + SCROLLBAR_W,
                                rows * app.cell_h + 2 * PAD, WM_FLAG_RESIZABLE, "terminal", &err);
    if (app.window == NULL) {
        printf("terminal: can't open a window: %s\n", error_name(err));
        return 1;
    }
    if (wm_standalone()) {
        /* Without a desktop there is the console already. */
        wm_window_close(app.window);
        printf("terminal: it runs on the desktop; here, the console is the terminal\n");
        return 1;
    }
    struct gfx_surface *s = wm_window_surface(app.window);
    cols = (s->width - 2 * PAD - SCROLLBAR_W) / app.cell_w;
    rows = (s->height - 2 * PAD) / app.cell_h;
    if (grid_init(&app.grid, cols, rows) < 0) {
        wm_window_close(app.window);
        printf("terminal: out of memory\n");
        return 1;
    }
    app.shell = terminal_open(argc == 2 ? argv[1] : NULL);
    if (app.shell < 0) {
        static const char text[] = "\x1b[91mThe shell could not be started: ";
        grid_feed(&app.grid, text, sizeof text - 1);
        const char *why = error_name(app.shell);
        grid_feed(&app.grid, why, strlen(why));
    }
    app.focused = true;
    app.visible = true;
    draw();

    bool running = true;
    while (running) {
        struct wm_event e;
        uint32_t ready = 0;
        int r = app.shell >= 0 ? wm_wait_event_or(&e, TIMEOUT_FOREVER, app.shell, &ready)
                               : wm_wait_event(&e, TIMEOUT_FOREVER);
        if (r < 0)
            break;
        if (r == 2) {
            if (!on_shell())
                running = false;        /* `exit`: the window goes too */
        } else if (r == 1) {
            switch (e.type) {
            case WM_EVENT_GONE:
            case WM_EVENT_CLOSE:
                running = false;
                break;
            case WM_EVENT_KEY:
                if (app.shell >= 0)
                    on_key(&e.input);
                break;
            case WM_EVENT_POINTER:
                on_pointer(&e.input);
                break;
            case WM_EVENT_RESIZE:
                fit_grid();
                app.dirty = true;
                break;
            case WM_EVENT_FOCUS:
                app.focused = e.on;
                app.dirty = true;
                break;
            case WM_EVENT_VISIBLE:
                app.visible = e.on;
                app.dirty = e.on;
                break;
            default:
                break;
            }
        }
        if (app.dirty && app.visible && running)
            draw();
    }
    /* Closing the handle hangs up: the shell ends, its programs stop. */
    if (app.shell >= 0)
        handle_close(app.shell);
    wm_window_close(app.window);
    grid_free(&app.grid);
    return 0;
}
