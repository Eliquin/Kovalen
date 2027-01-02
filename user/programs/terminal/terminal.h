/*
 * terminal.h - the Terminal: the Kovalen shell in a window, with tabs.
 *
 *     main.c      the window: the event loop, keys, mouse, clipboard,
 *                 opening and closing tabs
 *     grid.c      the text grid: what the shell's output means (UTF-8,
 *                 new lines, the escape codes the console knows, titles),
 *                 the scrollback ring, words and lines for selecting
 *     find.c      finding text in the scrollback (the find bar's model)
 *     tabs.c      the list of tabs (which is active, closing, titles)
 *     scheme.c    the colour schemes
 *     prefs.c     the preferences: reading and saving terminal.conf
 *     view.c      drawing: the text (only rows that changed, from a cache
 *                 of drawn cells), the tab strip, the find bar, the
 *                 scroll bar
 *     ui.c        the view (kui): the strip, the find bar, the menu, the
 *                 Preferences dialog and the paste question
 *     paste.c     pasted text made safe, and the paste fed to the shell
 *     selftest.c  `terminal --selftest`: all of the models, without a window
 *     bench.c     `terminal --flood` and `terminal --bench`: measuring
 *
 * The shell is /bin/kosh (user/programs/kosh), a new one for every TAB,
 * started by the kernel as this window's child (audit 13):
 * SYS_TERMINAL_OPEN starts it and gives us a handle. What it (and
 * every program it runs) prints, we read from the handle and put on that
 * tab's grid; what is typed, we write to the handle (proc/terminal.h).
 * Closing a tab closes its handle: the shell ends, its programs stop.
 */
#ifndef TERMINAL_TERMINAL_H
#define TERMINAL_TERMINAL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "gfx/gfx.h"

/* ================================================================ grid == */

#define GRID_MAX_COLS   256         /* wider windows show 256 columns      */
#define GRID_MAX_ROWS   200
#define GRID_HISTORY_MIN 500        /* lines kept: screen + scrollback     */
#define GRID_HISTORY_MAX 10000
#define GRID_TITLE_MAX  128
#define GRID_PATH_MAX   256
#define GRID_OSC_MAX    600         /* an ESC ] ... BEL code, at most      */

/* The 16 colours of the escape codes: 0-7 normal (30-37), 8-15 bright
 * (90-97). GRID_DEFAULT is "no colour set" (ESC [ 0 m). */
#define GRID_DEFAULT    16

/* One character on the grid: 4 bytes, so a long scrollback stays small
 * (10000 lines x 256 columns = 10 MiB). Unicode needs 21 bits. */
struct cell {
    uint32_t ch : 24;               /* Unicode; ' ' for an empty cell      */
    uint32_t fg : 8;                /* 0-15 or GRID_DEFAULT                */
};

struct grid {
    int32_t      cols, rows;        /* the visible screen                  */
    uint32_t     history;           /* lines kept (a ring of this many)    */
    struct cell *cells;             /* `history` lines of GRID_MAX_COLS    */
    bool        *wrapped;           /* line i continues on line i + 1      */
    /* Lines are numbered from the start (uint64_t: never wraps); line n
     * lives in slot n % history. The screen is the last `rows` lines:
     * top = lines - rows. */
    uint64_t     lines;
    uint64_t     first;             /* the oldest line worth showing       */
    int32_t      row, col;          /* the cursor, on the screen           */
    int32_t      saved_row, saved_col;
    uint8_t      fg;
    /* The escape code / UTF-8 decoder. */
    int          state;
    uint32_t     params[8];
    int          param_count;
    uint32_t     utf8;              /* the character so far                */
    int          utf8_left;         /* continuation bytes still to come    */
    uint32_t     utf8_min;          /* the least the sequence may encode
                                       (shorter forms are overlong)        */
    char         osc[GRID_OSC_MAX]; /* an ESC ] code being collected       */
    size_t       osc_length;
    /* What programs told us with ESC ] codes (see grid.c). */
    char         title[GRID_TITLE_MAX];     /* ESC ] 0 or 2: "" = none     */
    char         cwd[GRID_PATH_MAX];        /* ESC ] 7: the shell's folder */
    uint64_t     title_changes;     /* goes up when title or cwd change    */
    uint64_t     bells;             /* BEL characters (outside ESC ])      */
    uint64_t     changes;           /* goes up with every change (redraw)  */
};

/* 0, or -ENOMEM. `history`: lines to keep (clamped to MIN..MAX). */
int  grid_init(struct grid *g, int32_t cols, int32_t rows, uint32_t history);
void grid_free(struct grid *g);
/* The window changed size: keep the cursor's line in view. */
void grid_resize(struct grid *g, int32_t cols, int32_t rows);
/* Keep a different number of lines (the newest move over). 0 or -ENOMEM
 * (then nothing changed). */
int  grid_set_history(struct grid *g, uint32_t history);
/* Bytes from the shell. */
void grid_feed(struct grid *g, const char *bytes, size_t length);
/* "Clear" (the menu): forget the scrollback and the screen, except the
 * line the cursor is on (the prompt being typed), which moves to the top. */
void grid_clear(struct grid *g);

/* A line (by number) and its cells. */
static inline struct cell *grid_line(const struct grid *g, uint64_t line)
{
    return g->cells + (size_t)(line % g->history) * GRID_MAX_COLS;
}
static inline bool grid_wrapped(const struct grid *g, uint64_t line)
{
    return g->wrapped[line % g->history];
}
static inline uint64_t grid_top(const struct grid *g)
{
    return g->lines - (uint64_t)g->rows;
}
/* The oldest line still kept (scrolling up stops there). */
uint64_t grid_oldest(const struct grid *g);

/* The text from (line a, col ca) up to, not including, (line b, col cb),
 * as UTF-8 with '\n' between lines (not where a line only wrapped), and
 * no trailing blanks on a line. Returns the length; `out` gets at most
 * size - 1 bytes and a '\0'. */
size_t grid_text(const struct grid *g, uint64_t a, int32_t ca, uint64_t b, int32_t cb,
                 char *out, size_t size);

/* A place on the grid: a line number and a column. */
struct grid_pos {
    uint64_t line;
    int32_t  col;
};
static inline bool grid_pos_before(struct grid_pos a, struct grid_pos b)
{
    return a.line < b.line || (a.line == b.line && a.col < b.col);
}
/* Double-click: the word around a cell, [*from, *to). Letters, digits and
 * the characters of paths (/ . - _ ~ : ...) make a word; a run of blanks
 * or one other character is its own "word". Follows wrapped lines. */
void grid_word_at(const struct grid *g, struct grid_pos at, struct grid_pos *from,
                  struct grid_pos *to);
/* Triple-click: the whole line around `line` (with the lines it wraps
 * onto), [*from, *to). */
void grid_line_at(const struct grid *g, uint64_t line, struct grid_pos *from,
                  struct grid_pos *to);

/* =============================================================== paste == */

#define PASTE_MAX        (1024u * 1024u)    /* bytes at most; more is refused */
#define PASTE_LARGE      5120u      /* more than this asks first (Windows
                                       Terminal's largePasteWarning)       */
#define PASTE_PREVIEW_LINES   4     /* the question shows this much of it  */
#define PASTE_PREVIEW_COLUMNS 72

/* Make pasted text safe for a shell, in place (paste.c has the rules: no
 * control characters but tab and new line, "\r\n" -> "\n", no C1 or bidi
 * controls, no invalid UTF-8, a single line without its Enter). The new
 * length. */
size_t   paste_clean(char *text, size_t length);
/* Lines in it (a last line without '\n' counts). */
uint32_t paste_lines(const char *text, size_t length);
/* Ask before pasting it: a new line left in it, or more than PASTE_LARGE. */
bool     paste_should_ask(const char *text, size_t length);
/* Its first PASTE_PREVIEW_LINES lines, each cut at PASTE_PREVIEW_COLUMNS
 * bytes (on a character's boundary, "..." after), for the question; at
 * most size - 1 bytes and a '\0'. The length. */
size_t   paste_preview(const char *text, size_t length, char *out, size_t size);
/* A paste stopped after `at` of its `length` bytes: how many bytes from
 * `at` finish the character begun before it (0-3; 0 at a boundary), so a
 * stop never leaves a lone lead byte in the shell's line (audit 17 review
 * L-5, K1697). The text is clean UTF-8 (paste_clean). */
size_t   paste_char_tail(const char *text, size_t length, size_t at);

/* ================================================================ find == */

#define FIND_QUERY_MAX  128         /* bytes of what is searched for       */
#define FIND_MATCHES_MAX 20000      /* found at most (then "20000+")       */

/* A match covers `length` cells from cell `start` = line * cols + col of
 * the grid as it was searched (a match may run on over a wrapped line). */
struct find_match {
    uint64_t start;
    uint32_t length;
};

struct finder {
    char      query[FIND_QUERY_MAX];        /* UTF-8                       */
    bool      match_case;
    struct find_match *matches;             /* sorted, `count` of them     */
    size_t    count, capacity;
    bool      more;                         /* stopped at FIND_MATCHES_MAX */
    long      current;                      /* index, -1: none             */
    /* What the matches were found in: search again when these change. */
    uint64_t  searched_changes;
    int32_t   searched_cols;
    uint64_t  searched_lines;
    bool      searched;
};

void finder_init(struct finder *f);
void finder_free(struct finder *f);
/* Search `g` for f->query again (after the query, the case setting or
 * the grid changed). The current match stays the same text if it is
 * still there. 0 or -ENOMEM (then fewer matches, `more` set). */
int  finder_run(struct finder *f, const struct grid *g);
/* Does the grid need searching again? */
bool finder_stale(const struct finder *f, const struct grid *g);
/* Make the newest match at or above `line` current (a new search starts
 * at the bottom of what is shown). */
void finder_pick_near(struct finder *f, uint64_t line, int32_t cols);
/* Next (+1: further down, newer) or previous (-1: up, older), wrapping. */
void finder_step(struct finder *f, int direction);
/* Is cell (line, col) in a match? 0 no, 1 a match, 2 the current one. */
int  finder_cell(const struct finder *f, uint64_t line, int32_t col, int32_t cols);
/* The first line of the current match (only if current >= 0). */
uint64_t finder_current_line(const struct finder *f, int32_t cols);

/* ============================================================ schemes == */

/* A colour scheme: the 16 colours, the default text and background, the
 * cursor and the selection (0xRRGGBB). */
struct scheme {
    const char *id;                 /* in terminal.conf: "campbell"         */
    const char *name;               /* shown: "Campbell"                    */
    uint32_t    colors[16];
    uint32_t    foreground, background, cursor, selection;
    uint32_t    match, match_current;   /* find highlights                  */
    uint32_t    selection_text;     /* the letters on the selection, opaque
                                       0xFFRRGGBB; 0: the cell's own colour
                                       (only high contrast sets it)         */
};

struct kui_theme;

#define SCHEME_COUNT 4
extern const struct scheme schemes[SCHEME_COUNT];
/* The scheme with that id (the first one if there is none). */
const struct scheme *scheme_find(const char *id);
int scheme_index(const char *id);
/* The contrast of two colours, times 100 (WCAG: 100 = none, 2100 = black
 * on white). The selftest checks every scheme's text is readable. */
uint32_t scheme_contrast(uint32_t a, uint32_t b);
/* High contrast (TK9, K582): `base` with what is not content taken from
 * the high-contrast theme's tokens - the ground (WINDOW), the default
 * text (TEXT), the cursor (TEXT), the selection (TEXT_SELECTION, with
 * ON_ACCENT letters on it), the find marks (HOVER; the current one
 * FOCUS_RING, with the ground's colour on it). The 16 colours programs
 * choose are their content and are kept. Into *out (id and name kept). */
void scheme_for_contrast(const struct scheme *base, const struct kui_theme *theme,
                         struct scheme *out);

/* =============================================================== prefs == */

enum cursor_shape { CURSOR_BLOCK, CURSOR_BAR, CURSOR_UNDERLINE };
enum right_click  { RIGHT_CLICK_MENU, RIGHT_CLICK_COPY_PASTE };

#define PREFS_FONT_SMALL 14         /* the Mono font's two sizes (font.h)  */
#define PREFS_FONT_LARGE 16
#define PREFS_SCROLLBACK_CHOICES 4
extern const uint32_t prefs_scrollback_choices[PREFS_SCROLLBACK_CHOICES];

struct prefs {
    char              scheme[24];
    int32_t           font_size;            /* 14 or 16                    */
    enum cursor_shape cursor;
    bool              cursor_blink;
    uint32_t          scrollback;           /* lines (one of the choices)  */
    bool              bell_flash;
    bool              bell_sound;
    bool              copy_on_select;
    bool              paste_warning;        /* ask before several lines or
                                               a lot of text (audit 17 F3) */
    enum right_click  right_click;
    int32_t           width, height;        /* the window's, remembered    */
};

/* The defaults (also what terminal.conf in /res/defaults says). */
void prefs_defaults(struct prefs *p);
/* Read them (missing or bad values: the defaults). */
struct settings;
void prefs_load(struct prefs *p, struct settings *s);
/* Write those that differ from `was` (NULL: all) into `s`; saving the
 * file (settings_save) is the caller's. 0 or an error. */
int  prefs_store(const struct prefs *p, const struct prefs *was, struct settings *s);
/* Parsing the words of terminal.conf (false: not one of them). */
bool prefs_parse_cursor(const char *text, enum cursor_shape *out);
bool prefs_parse_right_click(const char *text, enum right_click *out);
const char *prefs_cursor_name(enum cursor_shape shape);
const char *prefs_right_click_name(enum right_click r);
/* The nearest of the scrollback choices / font sizes. */
uint32_t prefs_nearest_scrollback(int64_t lines);
int32_t  prefs_nearest_font(int64_t size);

/* ================================================================ tabs == */

#define TABS_MAX 8                  /* per window (the kernel allows 16
                                       terminals in all)                   */

/* Selecting: by character, by word (double-click) or by line (triple). */
enum select_unit { SELECT_CHARS, SELECT_WORDS, SELECT_LINES };

struct tab {
    struct grid   grid;
    int           shell;            /* the terminal handle; -1: none       */
    bool          ended;            /* the shell ended (`exit`)            */
    uint64_t      back;             /* lines scrolled back (0: following)  */
    /* The selection: from `anchor` to `end`, either order. `click_from`
     * and `click_to` are the word or line clicked first (double / triple
     * click): dragging grows the selection from it by whole units. */
    bool          selecting, selected;
    enum select_unit unit;
    struct grid_pos anchor, end;
    struct grid_pos click_from, click_to;
    /* Find: the bar is open in this tab, and its text field. */
    bool          find_open;
    struct finder find;
    size_t        find_cursor, find_anchor;
    uint64_t      bells_seen;
    uint64_t      title_seen;       /* grid.title_changes shown            */
    /* A paste going in (audit 17 F2): fed as the shell's input ring has
     * room, never cut; a key the person types stops what is left. */
    char         *paste;            /* malloc'd, NULL: none                */
    size_t        paste_length, paste_sent;
};

struct tab_list {
    struct tab *tabs[TABS_MAX];
    int         count;
    int         active;             /* index; -1 when there are none       */
};

/* Add a tab after the active one and make it active. False when full. */
bool tabs_add(struct tab_list *l, struct tab *t);
/* Take tab `index` out (the caller frees it). The next tab to the right
 * becomes active (or the last one). Returns it, NULL for a bad index. */
struct tab *tabs_remove(struct tab_list *l, int index);
/* Activate by index; +1 / -1 from the active one, wrapping. */
void tabs_activate(struct tab_list *l, int index);
void tabs_cycle(struct tab_list *l, int direction);
static inline struct tab *tabs_active(const struct tab_list *l)
{
    return l->active >= 0 && l->active < l->count ? l->tabs[l->active] : NULL;
}
/* A tab's label: a program's title, else the folder's name ("docs"; "/"
 * for the root), else "Terminal". */
void tab_label(const struct tab *t, char *out, size_t size);

/* Selecting with the mouse. A press starts at `at` (by character: nothing
 * selected yet; by word or line: that word or line is); dragging to `at`
 * grows it, by whole words or lines when it started so; `extend` (Shift+
 * click) moves the end of the selection there instead. */
void tab_select_start(struct tab *t, struct grid_pos at, enum select_unit unit);
void tab_select_to(struct tab *t, struct grid_pos at);
void tab_select_all(struct tab *t);
/* The selection in order: [*from, *to). False when nothing is selected. */
bool tab_selection(const struct tab *t, struct grid_pos *from, struct grid_pos *to);

/* ========================================================= the window == */

/* The models' checks, then the window's reference pictures (golden.h);
 * golden_out (NULL: none) is where the pictures are saved too. */
int terminal_selftest(const char *golden_out);
int terminal_flood(long lines);
int terminal_bench(void);

/* ---- view.c: drawing. The window (main.c) owns `struct view`. ---- */

#define TAB_STRIP_H   38
#define FIND_BAR_H    44
#define PAD           6             /* around the text                     */
#define SCROLLBAR_W   12

struct cell_cache;

struct view {
    const struct gfx_font *font;
    int32_t  cell_w, cell_h;
    const struct scheme *scheme;
    uint32_t palette[17];           /* opaque; [16] = default text         */
    enum cursor_shape cursor;
    bool     cursor_on;             /* blink phase (true: drawn)           */
    bool     focused;
    struct cell_cache *cache;
    /* What each text row shows now (to redraw only rows that change). */
    struct shown_cell *shown;
    int32_t  shown_cols, shown_rows;
    bool     shown_valid;
};

int  view_init(struct view *v, int32_t font_size, const struct scheme *scheme);
void view_free(struct view *v);
void view_set_font(struct view *v, int32_t font_size);
void view_set_scheme(struct view *v, const struct scheme *scheme);
/* Forget what is on the screen: the next text draw redraws every row. */
static inline void view_invalidate(struct view *v)
{
    v->shown_valid = false;
}
/* Where the text is in a window of that size (with / without find bar). */
struct gfx_rect view_text_area(const struct gfx_surface *s, bool find_bar);
/* Work out what each text row shows now (from the tab, scrolled to `top`)
 * and compare with the last time: the bands of rows that changed (pixels,
 * from the text area's top-left, `area` its size) go to bands[] (at most
 * max; then one around the rest). Returns how many; *all: every row
 * changed (the first time, a new size, view_invalidate). */
size_t view_update(struct view *v, struct gfx_rect area, const struct tab *t, uint64_t top,
                   struct gfx_rect *bands, size_t max, bool *all);
/* Draw the rows as view_update last worked them out, only inside s->clip
 * (a painter draws each changed part so); `area` is the text area in s. */
void view_paint(struct view *v, struct gfx_surface *s, struct gfx_rect area);
/* Both: draw the rows of the tab's text that changed since the last call into
 * `s`; their rectangles go to rects[] (at most max; then one around all).
 * Returns how many. Everything: view_invalidate() first. */
size_t view_draw_text(struct view *v, struct gfx_surface *s, struct gfx_rect area,
                      const struct tab *t, uint64_t top, struct gfx_rect *rects, size_t max);

#endif
