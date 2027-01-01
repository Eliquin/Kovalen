/*
 * grid.c - the Terminal's text grid. See terminal.h.
 *
 * It understands what the console (src/drivers/screen.c) understands, the
 * same way, because the same shell and programs write to both:
 *
 *   \n new line   \r start of line   \b back one and erase   \t to the
 *   next multiple of 8   \f clear (here: the old screen scrolls up into
 *   the scrollback, as in Windows Terminal)   \a the bell (counted; the
 *   window flashes or beeps)
 *   ESC [ n A/B/C/D  cursor up/down/right/left (left wraps to the end of
 *                    the line above: the shell's line editor relies on it)
 *   ESC [ r ; c H    cursor to row r, column c (from 1)
 *   ESC [ K / 1K / 2K, ESC [ J / 2J   erase line / screen parts
 *   ESC [ s / u      save / restore the cursor
 *   ESC [ ... m      colours 30-37, 90-97, 39, 0 (and 1: brighter)
 *
 * and, which only windows need, the "operating system commands" of xterm:
 *
 *   ESC ] 0 ; text BEL   (or 2; or ended by ESC \)   the title: the tab
 *                        and the window are named after it
 *   ESC ] 7 ; file://host/path BEL   the shell's working directory (new
 *                        tabs and "Open in Files" start there)
 *
 * The shell (/bin/kosh, user/programs/kosh) sends both at every prompt,
 * and the title of a program while it runs.
 *
 * A full line wraps AT ONCE (the cursor goes to the next line as soon as
 * the last column is written), again like the console.
 */
#include "kovalen.h"
#include "terminal.h"

enum { TEXT, ESCAPE, CSI, OSC, OSC_ESCAPE };

/* ------------------------------------------------------------ lines -- */

static void clear_cells(struct grid *g, uint64_t line, int32_t from, int32_t to)
{
    struct cell *c = grid_line(g, line);
    for (int32_t i = from; i < to; i++)
        c[i] = (struct cell){ ' ', GRID_DEFAULT };
}

static void clear_line(struct grid *g, uint64_t line)
{
    clear_cells(g, line, 0, GRID_MAX_COLS);
    g->wrapped[line % g->history] = false;
}

/* A new, empty line at the bottom; the screen moves up by one. */
static void add_line(struct grid *g)
{
    g->lines++;
    clear_line(g, g->lines - 1);
}

static uint64_t cursor_line(const struct grid *g)
{
    return grid_top(g) + (uint64_t)g->row;
}

uint64_t grid_oldest(const struct grid *g)
{
    uint64_t kept = g->lines > g->history ? g->lines - g->history : 0;
    return kept > g->first ? kept : g->first;
}

/* The screen always fits in the ring, each line in a slot of its own. */
_Static_assert(GRID_MAX_ROWS < GRID_HISTORY_MIN, "the screen must fit in the kept lines");

static uint32_t clamp_history(uint32_t history)
{
    return history < GRID_HISTORY_MIN ? GRID_HISTORY_MIN
         : history > GRID_HISTORY_MAX ? GRID_HISTORY_MAX : history;
}

int grid_init(struct grid *g, int32_t cols, int32_t rows, uint32_t history)
{
    memset(g, 0, sizeof *g);
    g->history = clamp_history(history);
    g->cells = malloc((size_t)g->history * GRID_MAX_COLS * sizeof *g->cells);
    g->wrapped = malloc(g->history * sizeof *g->wrapped);
    if (g->cells == NULL || g->wrapped == NULL) {
        grid_free(g);
        return -ENOMEM;
    }
    g->cols = cols < 1 ? 1 : cols > GRID_MAX_COLS ? GRID_MAX_COLS : cols;
    g->rows = rows < 1 ? 1 : rows > GRID_MAX_ROWS ? GRID_MAX_ROWS : rows;
    g->fg = GRID_DEFAULT;
    for (int32_t i = 0; i < g->rows; i++)
        add_line(g);
    return 0;
}

void grid_free(struct grid *g)
{
    free(g->cells);
    free(g->wrapped);
    g->cells = NULL;
    g->wrapped = NULL;
}

int grid_set_history(struct grid *g, uint32_t history)
{
    history = clamp_history(history);
    if (history == g->history)
        return 0;
    struct cell *cells = malloc((size_t)history * GRID_MAX_COLS * sizeof *cells);
    bool *wrapped = malloc(history * sizeof *wrapped);
    if (cells == NULL || wrapped == NULL) {
        free(cells);
        free(wrapped);
        return -ENOMEM;
    }
    /* The newest lines move over, each to its slot in the new ring. */
    uint64_t from = grid_oldest(g);
    if (g->lines - from > history)
        from = g->lines - history;
    for (uint64_t line = from; line < g->lines; line++) {
        memcpy(cells + (size_t)(line % history) * GRID_MAX_COLS, grid_line(g, line),
               GRID_MAX_COLS * sizeof *cells);
        wrapped[line % history] = grid_wrapped(g, line);
    }
    free(g->cells);
    free(g->wrapped);
    g->cells = cells;
    g->wrapped = wrapped;
    g->history = history;
    if (g->first < from)
        g->first = from;
    g->changes++;
    return 0;
}

void grid_resize(struct grid *g, int32_t cols, int32_t rows)
{
    cols = cols < 1 ? 1 : cols > GRID_MAX_COLS ? GRID_MAX_COLS : cols;
    rows = rows < 1 ? 1 : rows > GRID_MAX_ROWS ? GRID_MAX_ROWS : rows;
    uint64_t cursor = cursor_line(g);
    if (rows < g->rows) {
        /* Fewer rows: drop empty lines below the cursor first, so what
         * is above it stays in view. */
        uint64_t below = g->lines - 1 - cursor;
        uint64_t drop = (uint64_t)(g->rows - rows);
        g->lines -= drop < below ? drop : below;
    }
    g->rows = rows;
    while (g->lines < (uint64_t)rows)
        add_line(g);
    /* A taller screen reaches back past `first` (the lines "Clear"
     * forgot, or ones grid_set_history never copied into its new ring):
     * show them blank, never what was there - forgotten text, or memory
     * never written (audit 17 L5, found by the fuzzer). The screen's
     * lines all have slots of their own (rows <= GRID_MAX_ROWS < history),
     * so clearing them touches nothing newer. */
    for (uint64_t line = grid_top(g); line < g->first; line++)
        clear_line(g, line);
    if (g->first > grid_top(g))
        g->first = grid_top(g);
    g->row = (int32_t)(cursor - grid_top(g));
    if (g->row >= rows)
        g->row = rows - 1;
    if (g->row < 0)
        g->row = 0;
    g->cols = cols;
    if (g->col >= cols)
        g->col = cols - 1;
    if (g->saved_row >= rows)
        g->saved_row = rows - 1;
    if (g->saved_col >= cols)
        g->saved_col = cols - 1;
    g->changes++;
}

void grid_clear(struct grid *g)
{
    /* The cursor's whole line, also the part on the rows above it when
     * it wrapped (a long command being typed). */
    uint64_t cursor = cursor_line(g);
    uint64_t start = cursor;
    while (start > grid_oldest(g) && start > grid_top(g) && grid_wrapped(g, start - 1))
        start--;
    int32_t keep = (int32_t)(cursor - start) + 1;
    /* Push the screen up into the history, as \f does... */
    for (int32_t i = 0; i < g->rows; i++)
        add_line(g);
    /* ... copy the kept rows to the top of the new screen ... */
    for (int32_t i = 0; i < keep && i < g->rows; i++) {
        memcpy(grid_line(g, grid_top(g) + (uint64_t)i), grid_line(g, start + (uint64_t)i),
               GRID_MAX_COLS * sizeof(struct cell));
        g->wrapped[(grid_top(g) + (uint64_t)i) % g->history] =
            i + 1 < keep && grid_wrapped(g, start + (uint64_t)i);
    }
    /* ... and forget everything above. */
    g->first = grid_top(g);
    g->row = keep - 1 < g->rows ? keep - 1 : g->rows - 1;
    g->changes++;
}

/* ----------------------------------------------------------- cursor -- */

static void new_line(struct grid *g)
{
    g->col = 0;
    if (g->row < g->rows - 1)
        g->row++;
    else
        add_line(g);
}

static void step_back(struct grid *g)
{
    if (g->col > 0) {
        g->col--;
    } else if (g->row > 0) {
        g->row--;
        g->col = g->cols - 1;
    }
}

static void put_char(struct grid *g, uint32_t c)
{
    switch (c) {
    case '\n':
        new_line(g);
        return;
    case '\r':
        g->col = 0;
        return;
    case '\t':
        do {
            grid_line(g, cursor_line(g))[g->col] = (struct cell){ ' ', g->fg };
            g->col++;
        } while (g->col % 8 != 0 && g->col < g->cols);
        if (g->col >= g->cols) {
            g->wrapped[cursor_line(g) % g->history] = true;
            new_line(g);
        }
        return;
    case '\b':
        step_back(g);
        grid_line(g, cursor_line(g))[g->col] = (struct cell){ ' ', GRID_DEFAULT };
        return;
    case '\f':
        /* Clear: the old screen goes up into the scrollback. */
        for (int32_t i = 0; i < g->rows; i++)
            add_line(g);
        g->row = g->col = 0;
        return;
    case '\a':
        g->bells++;
        return;
    default:
        break;
    }
    if (c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0))
        return;                         /* other control characters */
    if (c > 0x10FFFF)
        c = 0xFFFD;
    grid_line(g, cursor_line(g))[g->col] = (struct cell){ c, g->fg };
    g->col++;
    if (g->col >= g->cols) {            /* full: wrap at once */
        g->wrapped[cursor_line(g) % g->history] = true;
        new_line(g);
    }
}

/* ---------------------------------------------------- escape codes -- */

static uint32_t param(const struct grid *g, int i, uint32_t fallback)
{
    return i < g->param_count && g->params[i] != 0 ? g->params[i] : fallback;
}

static void colours(struct grid *g)
{
    if (g->param_count == 0) {
        g->fg = GRID_DEFAULT;
        return;
    }
    for (int i = 0; i < g->param_count; i++) {
        uint32_t p = g->params[i];
        if (p == 0 || p == 39)
            g->fg = GRID_DEFAULT;
        else if (p >= 30 && p <= 37)
            g->fg = (uint8_t)(p - 30);
        else if (p >= 90 && p <= 97)
            g->fg = (uint8_t)(p - 90 + 8);
        else if (p == 1 && g->fg < 8)
            g->fg = (uint8_t)(g->fg + 8);
        /* backgrounds and the rest: ignored */
    }
}

static void run_csi(struct grid *g, char final)
{
    uint32_t n = param(g, 0, 1);
    uint64_t line = cursor_line(g);
    switch (final) {
    case 'A':
        g->row = (uint32_t)g->row >= n ? g->row - (int32_t)n : 0;
        break;
    case 'B':
        g->row = (uint32_t)g->row + n < (uint32_t)g->rows ? g->row + (int32_t)n : g->rows - 1;
        break;
    case 'C':
        g->col = (uint32_t)g->col + n < (uint32_t)g->cols ? g->col + (int32_t)n : g->cols - 1;
        break;
    case 'D':
        while (n-- > 0 && (g->col > 0 || g->row > 0))
            step_back(g);
        break;
    case 'H':
    case 'f': {
        uint32_t r = param(g, 0, 1), c = param(g, 1, 1);
        g->row = r <= (uint32_t)g->rows ? (int32_t)r - 1 : g->rows - 1;
        g->col = c <= (uint32_t)g->cols ? (int32_t)c - 1 : g->cols - 1;
        break;
    }
    case 'K': {
        uint32_t mode = g->param_count > 0 ? g->params[0] : 0;
        if (mode == 0)
            clear_cells(g, line, g->col, GRID_MAX_COLS);
        else if (mode == 1)
            clear_cells(g, line, 0, g->col + 1);
        else if (mode == 2)
            clear_cells(g, line, 0, GRID_MAX_COLS);
        break;
    }
    case 'J': {
        uint32_t mode = g->param_count > 0 ? g->params[0] : 0;
        if (mode == 0) {
            clear_cells(g, line, g->col, GRID_MAX_COLS);
            for (uint64_t l = line + 1; l < g->lines; l++)
                clear_line(g, l);
        } else if (mode == 2 || mode == 3) {
            for (uint64_t l = grid_top(g); l < g->lines; l++)
                clear_line(g, l);
        }
        break;
    }
    case 's':
        g->saved_row = g->row;
        g->saved_col = g->col;
        break;
    case 'u':
        g->row = g->saved_row < g->rows ? g->saved_row : 0;
        g->col = g->saved_col < g->cols ? g->saved_col : 0;
        break;
    case 'm':
        colours(g);
        break;
    default:
        break;                          /* unknown: swallowed */
    }
}

/* "file://host/disk/my%20docs" -> "/disk/my docs" (false: not a path). */
static bool path_of_url(const char *url, char *out, size_t size)
{
    const char *p = url;
    if (strncmp(p, "file://", 7) == 0) {
        p += 7;
        while (*p != '\0' && *p != '/')
            p++;                        /* the host name */
    }
    if (*p != '/' || size == 0)
        return false;
    size_t n = 0;
    while (*p != '\0' && n + 1 < size) {
        unsigned char c = (unsigned char)*p;
        if (c == '%' && p[1] != '\0' && p[2] != '\0') {
            unsigned value = 0;
            bool ok = true;
            for (int i = 1; i <= 2; i++) {
                char h = p[i];
                value <<= 4;
                if (h >= '0' && h <= '9')
                    value |= (unsigned)(h - '0');
                else if (h >= 'a' && h <= 'f')
                    value |= (unsigned)(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F')
                    value |= (unsigned)(h - 'A' + 10);
                else
                    ok = false;
            }
            if (ok && value != 0) {
                out[n++] = (char)value;
                p += 3;
                continue;
            }
        }
        out[n++] = (char)c;
        p++;
    }
    out[n] = '\0';
    return true;
}

/* A complete ESC ] number ; text code. */
static void run_osc(struct grid *g)
{
    g->osc[g->osc_length] = '\0';
    char *text = strchr(g->osc, ';');
    if (text == NULL)
        return;
    *text++ = '\0';
    if (strcmp(g->osc, "0") == 0 || strcmp(g->osc, "2") == 0) {
        /* Keep it printable: control bytes become spaces. */
        size_t n = 0;
        for (; text[n] != '\0' && n + 1 < sizeof g->title; n++)
            g->title[n] = (unsigned char)text[n] < ' ' ? ' ' : text[n];
        g->title[n] = '\0';
        g->title_changes++;
    } else if (strcmp(g->osc, "7") == 0) {
        if (path_of_url(text, g->cwd, sizeof g->cwd))
            g->title_changes++;
    }
    /* Other numbers (colours, hyperlinks, ...): ignored. */
}

/* ------------------------------------------------------------ bytes -- */

static void feed_byte(struct grid *g, uint8_t b)
{
    if (g->state == ESCAPE) {
        if (b == '[') {
            g->state = CSI;
            g->param_count = 0;
            memset(g->params, 0, sizeof g->params);
        } else if (b == ']') {
            g->state = OSC;
            g->osc_length = 0;
        } else {
            g->state = TEXT;            /* ESC + something we don't know */
        }
        return;
    }
    if (g->state == CSI) {
        if (b >= '0' && b <= '9') {
            if (g->param_count == 0)
                g->param_count = 1;
            uint32_t *p = &g->params[g->param_count - 1];
            if (*p < 100000)
                *p = *p * 10 + (b - '0');
        } else if (b == ';') {
            if (g->param_count == 0)
                g->param_count = 1;
            if (g->param_count < (int)(sizeof g->params / sizeof g->params[0]))
                g->param_count++;
        } else if (b >= 0x40 && b <= 0x7E) {
            g->state = TEXT;
            run_csi(g, (char)b);
        } else if (b < 0x20 || b > 0x7E) {
            g->state = TEXT;            /* broken sequence: give up */
        }
        /* '?' and other intermediates: ignored */
        return;
    }
    if (g->state == OSC || g->state == OSC_ESCAPE) {
        /* Ends with BEL, or ESC \ ("string terminator"). */
        if (b == 0x07 || (g->state == OSC_ESCAPE && b == '\\')) {
            g->state = TEXT;
            run_osc(g);
        } else if (b == 0x1B) {
            g->state = OSC_ESCAPE;
        } else if (g->state == OSC_ESCAPE || b == '\n' || b == '\r') {
            g->state = TEXT;            /* broken: dropped */
        } else if (g->osc_length + 1 < sizeof g->osc) {
            g->osc[g->osc_length++] = (char)b;
        }
        /* (too long: the rest is dropped, what fits is used) */
        return;
    }

    /* UTF-8. */
    if (g->utf8_left > 0) {
        if ((b & 0xC0) == 0x80) {
            g->utf8 = (g->utf8 << 6) | (b & 0x3F);
            if (--g->utf8_left == 0) {
                /* Strictly RFC 3629 (audit 17 L6): an overlong form, a
                 * surrogate or anything past U+10FFFF is not a character
                 * - stored, Copy would hand invalid UTF-8 on. */
                uint32_t c = g->utf8;
                if (c < g->utf8_min || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF)
                    c = 0xFFFD;
                put_char(g, c);
            }
            return;
        }
        g->utf8_left = 0;
        put_char(g, 0xFFFD);            /* cut short: then the new byte */
    }
    if (b == 0x1B) {
        g->state = ESCAPE;
    } else if (b < 0x80) {
        put_char(g, b);
    } else if (b >= 0xC2 && b <= 0xDF) {
        g->utf8 = b & 0x1F;
        g->utf8_left = 1;
        g->utf8_min = 0x80;
    } else if (b >= 0xE0 && b <= 0xEF) {
        g->utf8 = b & 0x0F;
        g->utf8_left = 2;
        g->utf8_min = 0x800;
    } else if (b >= 0xF0 && b <= 0xF4) {
        g->utf8 = b & 0x07;
        g->utf8_left = 3;
        g->utf8_min = 0x10000;
    } else {
        put_char(g, 0xFFFD);
    }
}

void grid_feed(struct grid *g, const char *bytes, size_t length)
{
    /* The common case first: printable ASCII outside any escape code
     * goes straight onto the line, without the state machine. A flood
     * of `ls` or a log is mostly that. */
    for (size_t i = 0; i < length; i++) {
        uint8_t b = (uint8_t)bytes[i];
        if (g->state == TEXT && g->utf8_left == 0 && b >= 0x20 && b < 0x7F) {
            grid_line(g, cursor_line(g))[g->col] = (struct cell){ b, g->fg };
            if (++g->col >= g->cols) {
                g->wrapped[cursor_line(g) % g->history] = true;
                new_line(g);
            }
            continue;
        }
        feed_byte(g, b);
    }
    if (length > 0)
        g->changes++;
}

/* ------------------------------------------------------------- text -- */

static size_t put_utf8(char *out, uint32_t c)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

size_t grid_text(const struct grid *g, uint64_t a, int32_t ca, uint64_t b, int32_t cb,
                 char *out, size_t size)
{
    size_t n = 0;
    char bytes[4];
    if (a < grid_oldest(g)) {
        a = grid_oldest(g);
        ca = 0;
    }
    for (uint64_t line = a; line <= b && line < g->lines; line++) {
        const struct cell *c = grid_line(g, line);
        int32_t from = line == a ? ca : 0;
        int32_t to = line == b ? cb : g->cols;
        if (to > g->cols)
            to = g->cols;
        /* No blanks at the end of a line (unless it wraps on). */
        int32_t end = to;
        bool wraps = grid_wrapped(g, line) && line != b;
        if (!wraps)
            while (end > from && c[end - 1].ch == ' ')
                end--;
        for (int32_t i = from; i < end; i++) {
            size_t k = put_utf8(bytes, c[i].ch);
            if (n + k < size)
                memcpy(out + n, bytes, k);
            n += k;
        }
        if (line != b && !wraps) {
            if (n + 1 < size)
                out[n] = '\n';
            n++;
        }
    }
    if (size > 0)
        out[n < size ? n : size - 1] = '\0';
    return n;
}

/* ------------------------------------------------- words and lines -- */

/* What a double-click takes together: letters and digits (any script),
 * and what paths, options and addresses are made of. */
static int char_class(uint32_t c)
{
    if (c == ' ' || c == '\t' || c == 0)
        return 0;                       /* blank */
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        c >= 0x80 || (c != 0 && strchr("/._-~:+=%@#$?&*!,", (int)c) != NULL))
        return 1;                       /* word */
    return 2 + (int)c;                  /* punctuation: each its own */
}

/* One cell back / forward, across wrapped lines. False at the end. */
static bool step_left(const struct grid *g, struct grid_pos *p)
{
    if (p->col > 0) {
        p->col--;
        return true;
    }
    if (p->line > grid_oldest(g) && grid_wrapped(g, p->line - 1)) {
        p->line--;
        p->col = g->cols - 1;
        return true;
    }
    return false;
}

static bool step_right(const struct grid *g, struct grid_pos *p)
{
    if (p->col + 1 < g->cols) {
        p->col++;
        return true;
    }
    if (grid_wrapped(g, p->line) && p->line + 1 < g->lines) {
        p->line++;
        p->col = 0;
        return true;
    }
    return false;
}

static uint32_t char_at(const struct grid *g, struct grid_pos p)
{
    return grid_line(g, p.line)[p.col].ch;
}

void grid_word_at(const struct grid *g, struct grid_pos at, struct grid_pos *from,
                  struct grid_pos *to)
{
    if (at.line < grid_oldest(g))
        at = (struct grid_pos){ grid_oldest(g), 0 };
    if (at.line >= g->lines)
        at = (struct grid_pos){ g->lines - 1, g->cols - 1 };
    if (at.col >= g->cols)
        at.col = g->cols - 1;
    if (at.col < 0)
        at.col = 0;
    int kind = char_class(char_at(g, at));
    struct grid_pos start = at, end = at;
    if (kind < 2) {
        struct grid_pos p = at;
        while (step_left(g, &p) && char_class(char_at(g, p)) == kind)
            start = p;
        p = at;
        while (step_right(g, &p) && char_class(char_at(g, p)) == kind)
            end = p;
    }
    *from = start;
    /* `to` is just past the last cell. */
    *to = end;
    to->col++;
}

void grid_line_at(const struct grid *g, uint64_t line, struct grid_pos *from,
                  struct grid_pos *to)
{
    if (line < grid_oldest(g))
        line = grid_oldest(g);
    if (line >= g->lines)
        line = g->lines - 1;
    uint64_t start = line, end = line;
    while (start > grid_oldest(g) && grid_wrapped(g, start - 1))
        start--;
    while (end + 1 < g->lines && grid_wrapped(g, end))
        end++;
    *from = (struct grid_pos){ start, 0 };
    *to = (struct grid_pos){ end, g->cols };
}
