/*
 * terminal.h - the Terminal: the LearnOS shell in a window.
 *
 *     main.c      the window: drawing, keys, mouse, selection, clipboard
 *     grid.c      the text grid: what the shell's output means (UTF-8,
 *                 new lines, the escape codes the console knows), and
 *                 the scrollback
 *     selftest.c  `terminal --selftest`: the grid, checked without a window
 *
 * The shell itself runs in the kernel (src/shell), a new one for every
 * window: SYS_TERMINAL_OPEN starts it and gives us a handle. What it (and
 * every program it runs) prints, we read from the handle and put on the
 * grid; what is typed, we write to the handle (proc/terminal.h).
 */
#ifndef TERMINAL_TERMINAL_H
#define TERMINAL_TERMINAL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define GRID_MAX_COLS   256         /* wider windows show 256 columns      */
#define GRID_MAX_ROWS   200
#define GRID_HISTORY    1000        /* lines kept: screen + scrollback     */

/* The 16 colours of the escape codes: 0-7 normal (30-37), 8-15 bright
 * (90-97). GRID_DEFAULT is "no colour set" (ESC [ 0 m). */
#define GRID_DEFAULT    16

struct cell {
    uint32_t ch;                    /* Unicode; ' ' for an empty cell      */
    uint8_t  fg;                    /* 0-15 or GRID_DEFAULT                */
};

struct grid {
    int32_t      cols, rows;        /* the visible screen                  */
    struct cell *cells;             /* GRID_HISTORY lines of GRID_MAX_COLS */
    bool        *wrapped;           /* line i continues on line i + 1      */
    /* Lines are numbered from the start (uint64_t: never wraps); line n
     * lives in slot n % GRID_HISTORY. The screen is the last `rows`
     * lines: top = lines - rows. */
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
    uint64_t     changes;           /* goes up with every change (redraw)  */
};

/* 0, or -ENOMEM. */
int  grid_init(struct grid *g, int32_t cols, int32_t rows);
void grid_free(struct grid *g);
/* The window changed size: keep the cursor's line in view. */
void grid_resize(struct grid *g, int32_t cols, int32_t rows);
/* Bytes from the shell. */
void grid_feed(struct grid *g, const char *bytes, size_t length);

/* A line (by number) and its cells. */
static inline struct cell *grid_line(const struct grid *g, uint64_t line)
{
    return g->cells + (size_t)(line % GRID_HISTORY) * GRID_MAX_COLS;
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

int terminal_selftest(void);

#endif
