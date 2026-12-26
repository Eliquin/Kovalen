/*
 * scrollback_test.c - tests for drivers/scrollback.c (the ring of lines)
 * and the console's scrollback in drivers/screen.c (on the real screen).
 */
#include "drivers/scrollback.h"
#include "drivers/screen.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "mm/memory.h"
#include "mm/vmm.h"
#include "test/ktest.h"

/* ------------------------------------------------------ the ring alone -- */

/* A line of `width` cells: the text, then blanks, all in one colour pair. */
static void make_line(struct sb_cell *line, uint32_t width, const char *text,
                      uint32_t fg, uint32_t bg)
{
    for (uint32_t i = 0; i < width; i++)
        line[i] = sb_cell_make(*text != '\0' ? (uint8_t)*text++ : ' ', fg, bg);
}

static bool line_starts(const struct sb_cell *line, const char *text)
{
    for (; *text != '\0'; text++, line++)
        if (sb_cell_char(*line) != (uint8_t)*text)
            return false;
    return true;
}

KTEST(scrollback_cell_packs_character_and_colours)
{
    struct sb_cell c = sb_cell_make('A', 0x123456, 0xABCDEF);
    KCHECK_EQ(sb_cell_char(c), 'A');
    KCHECK_EQ(sb_cell_fg(c), 0x123456);
    KCHECK_EQ(sb_cell_bg(c), 0xABCDEF);
    /* Latin-1 is kept; beyond it the font draws '?', and so do we. */
    KCHECK_EQ(sb_cell_char(sb_cell_make(0xE9, 0, 0)), 0xE9);
    KCHECK_EQ(sb_cell_char(sb_cell_make(0x20AC, 0, 0)), '?');
}

KTEST(scrollback_keeps_lines_newest_first_and_overwrites_the_oldest)
{
    enum { WIDTH = 6, LINES = 3 };
    struct sb_cell memory[WIDTH * LINES], line[WIDTH];
    KCHECK_EQ(scrollback_bytes(WIDTH, LINES), sizeof memory);
    struct scrollback sb;
    scrollback_init(&sb, memory, WIDTH, LINES);
    struct sb_cell blank = sb_cell_make(' ', 7, 1);
    KCHECK_EQ(sb.count, 0);
    KCHECK(scrollback_line(&sb, 1) == NULL);

    const char *names[] = { "one", "two", "three", "four", "five" };
    for (int i = 0; i < 5; i++) {
        make_line(line, WIDTH, names[i], 0x100 + (uint32_t)i, 0x200 + (uint32_t)i);
        scrollback_push(&sb, line, WIDTH, blank);
        KCHECK_EQ(sb.count, i + 1 < LINES ? i + 1 : LINES);
    }
    /* The newest three, newest first; "one" and "two" were overwritten. */
    KCHECK(line_starts(scrollback_line(&sb, 1), "five"));
    KCHECK(line_starts(scrollback_line(&sb, 2), "four"));
    KCHECK(line_starts(scrollback_line(&sb, 3), "three"));
    KCHECK(scrollback_line(&sb, 4) == NULL);
    KCHECK(scrollback_line(&sb, 0) == NULL);
    KCHECK_EQ(sb_cell_fg(scrollback_line(&sb, 2)[0]), 0x103);
    KCHECK_EQ(sb_cell_bg(scrollback_line(&sb, 3)[5]), 0x202);

    scrollback_clear(&sb);
    KCHECK_EQ(sb.count, 0);
    KCHECK(scrollback_line(&sb, 1) == NULL);
}

KTEST(scrollback_pads_short_lines_and_cuts_long_ones)
{
    enum { WIDTH = 4, LINES = 2 };
    struct sb_cell memory[WIDTH * LINES], line[8];
    struct scrollback sb;
    scrollback_init(&sb, memory, WIDTH, LINES);
    struct sb_cell blank = sb_cell_make(' ', 0xAAAAAA, 0x1E2A44);
    make_line(line, 8, "ab", 1, 2);
    scrollback_push(&sb, line, 2, blank);           /* 2 of 4 cells */
    const struct sb_cell *kept = scrollback_line(&sb, 1);
    KCHECK(line_starts(kept, "ab"));
    KCHECK_EQ(sb_cell_bg(kept[1]), 2);
    KCHECK_EQ(sb_cell_char(kept[2]), ' ');
    KCHECK_EQ(sb_cell_bg(kept[3]), 0x1E2A44);       /* the blank's colours */

    make_line(line, 8, "abcdefgh", 1, 2);
    scrollback_push(&sb, line, 8, blank);           /* only 4 fit */
    KCHECK(line_starts(scrollback_line(&sb, 1), "abcd"));

    struct scrollback none;                         /* no memory: no-op */
    scrollback_init(&none, NULL, WIDTH, LINES);
    scrollback_push(&none, line, 4, blank);
    KCHECK_EQ(none.count, 0);
}

/* ------------------------------------------------ the console's history -- */

/*
 * These draw on the real screen, holding the console (console_draw), so
 * nothing else prints in between. A failure can't be reported while the
 * console is held (kprintf would wait for it): the drawing functions
 * only note what they saw, the test checks it afterwards.
 */

static void put(const char *text)
{
    while (*text != '\0')
        screen_putc(*text++);
}

/* Is the console the whole screen, with scrollback? (Not in a test boot
 * without a screen.) */
static bool console_has_scrollback(void)
{
    return screen_scrollback_ready() && screen_window_rows() == screen_rows() &&
           screen_window_columns() == screen_columns() && screen_scrollback_offset() == 0;
}

/* The newest history line starting with `text` (how far back), 0 if none
 * among the newest `within`. */
static uint64_t find_line(const char *text, uint64_t within)
{
    for (uint64_t back = 1; back <= within; back++) {
        const struct sb_cell *line = screen_scrollback_line(back);
        if (line == NULL)
            return 0;
        if (line_starts(line, text))
            return back;
    }
    return 0;
}

struct history_check {
    bool     ready;
    uint64_t back_a, back_b;            /* where the two lines ended up */
    struct sb_cell a[16];               /* the first cells of line A    */
    uint64_t back_wrap, back_tail;
    bool     wrap_full, tail_ok;
    uint64_t back_cleared;
    uint64_t offset_after_clear;
};

static void history_draw(void *context)
{
    struct history_check *c = context;
    c->ready = console_has_scrollback();
    if (!c->ready)
        return;
    uint64_t rows = screen_rows(), width = screen_window_columns();
    char text[32];

    /* Two lines, the first with colours, then pushed off the top. */
    put("\x1b[0m\nSB-A \x1b[31;44mred\x1b[0m end\nSB-B\n");
    for (uint64_t i = 0; i < rows; i++)
        put("\n");
    c->back_b = find_line("SB-B", rows + 2);
    c->back_a = find_line("SB-A", rows + 3);
    if (c->back_a != 0)
        memcpy(c->a, screen_scrollback_line(c->back_a), sizeof c->a);

    /* A line one and a bit times the window's width wraps into two. */
    put("SB-W");
    for (uint64_t i = 4; i < width; i++)
        put("x");
    put("TAIL!\n");
    for (uint64_t i = 0; i < rows; i++)
        put("\n");
    c->back_wrap = find_line("SB-Wxx", rows + 2);
    if (c->back_wrap > 1) {
        const struct sb_cell *line = screen_scrollback_line(c->back_wrap);
        c->wrap_full = sb_cell_char(line[width - 1]) == 'x';
        const struct sb_cell *tail = screen_scrollback_line(c->back_wrap - 1);
        c->tail_ok = line_starts(tail, "TAIL!") && sb_cell_char(tail[5]) == ' ';
        c->back_tail = c->back_wrap - 1;
    }

    /* Form feed (`clear`): the screen's lines go into the history. */
    ksnprintf(text, sizeof text, "\nSB-CLEAR %lu\n", rows);
    put(text);
    put("\f");
    c->back_cleared = find_line("SB-CLEAR", 1);

    /* Scroll back, then new output: back at the bottom. */
    screen_scroll_view(3);
    put("\n");
    c->offset_after_clear = screen_scrollback_offset();
}

KTEST(screen_scrollback_keeps_lines_with_colours_wraps_and_clear)
{
    struct history_check c;
    memset(&c, 0, sizeof c);
    console_draw(history_draw, &c);
    if (!c.ready) {
        kprintf("    (no screen with scrollback here: nothing to check)\n");
        return;
    }
    /* In order: A just above B. */
    KCHECK(c.back_b != 0);
    KCHECK_EQ(c.back_a, c.back_b + 1);
    /* "SB-A red end": the colours of each part. */
    uint32_t plain_fg = sb_cell_fg(c.a[0]), plain_bg = sb_cell_bg(c.a[0]);
    KCHECK_EQ(sb_cell_char(c.a[5]), 'r');
    KCHECK_EQ(sb_cell_fg(c.a[5]), 0xAA0000);
    KCHECK_EQ(sb_cell_bg(c.a[5]), 0x0000AA);
    KCHECK_EQ(sb_cell_bg(c.a[7]), 0x0000AA);
    KCHECK_EQ(sb_cell_char(c.a[9]), 'e');
    KCHECK_EQ(sb_cell_fg(c.a[9]), plain_fg);
    KCHECK_EQ(sb_cell_bg(c.a[9]), plain_bg);
    /* Wrapped at the window's width. */
    KCHECK(c.back_wrap > 1);
    KCHECK(c.wrap_full);
    KCHECK(c.tail_ok);
    /* Clear kept the line, and output ended the scrolling. */
    KCHECK_EQ(c.back_cleared, 1);
    KCHECK_EQ(c.offset_after_clear, 0);
}

/*
 * The picture: scrolled back, the screen must show exactly (pixel for
 * pixel, colours too) what it showed when those lines were live - drawn
 * from the cells, not copied pixels.
 */
struct picture_check {
    bool     ready, memory;
    uint64_t rows;
    uint64_t offset_full, offset_one, offset_end;
    int64_t  bad_history_row;           /* first row that differs, or -1 */
    int64_t  bad_live_row;
    int64_t  bad_return_row;
    bool     bar_drawn;
    bool     lent_ignored;
};

static uint32_t *snapshot_a, *snapshot_b;
static size_t snapshot_pages;

static void snapshot(uint32_t *to, uint64_t text_rows)
{
    uint64_t width = screen_width();
    screen_flush();                     /* (scrolling updates it at the end) */
    for (uint64_t y = 0; y < text_rows * screen_cell_height(); y++)
        memcpy(to + y * width, screen_framebuffer_row(y), width * 4);
}

/* Do text rows [from, from + count) of the screen show what text rows
 * [at, ...) of the snapshot had? -1 if all do, else the first that doesn't. */
static int64_t compare(const uint32_t *shot, uint64_t at, uint64_t from, uint64_t count)
{
    uint64_t width = screen_width(), cell_h = screen_cell_height();
    for (uint64_t r = 0; r < count; r++)
        for (uint64_t y = 0; y < cell_h; y++)
            if (memcmp(screen_framebuffer_row((from + r) * cell_h + y),
                       shot + ((at + r) * cell_h + y) * width, width * 4) != 0)
                return (int64_t)r;
    return -1;
}

/* Text row `rows - 1` differs from the snapshot's? (The bar.) */
static bool last_row_differs(const uint32_t *shot, uint64_t rows)
{
    return compare(shot, rows - 1, rows - 1, 1) == 0;
}

/* Lines [first, first + count) of the set `name` (as `lines` prints). */
static void lines_from(uint64_t first, uint64_t count, char name, unsigned colour)
{
    char text[96];
    for (uint64_t i = first; i < first + count; i++) {
        unsigned fg = (colour + (unsigned)i) % 8, bg = (colour + 3 + (unsigned)i) % 8;
        ksnprintf(text, sizeof text, "%c%02lu \x1b[3%um fg \x1b[4%um bg+fg \x1b[0m\x1b[10%umx\x1b[0m"
                  " plain \xC3\xA9\n", name, i, fg, bg, bg);
        put(text);
    }
}

static void lines(uint64_t count, char name, unsigned colour)
{
    lines_from(0, count, name, colour);
}

static void picture_draw(void *context)
{
    struct picture_check *c = context;
    c->ready = console_has_scrollback();
    if (!c->ready || snapshot_a == NULL)
        return;
    c->memory = true;
    uint64_t rows = screen_rows();
    c->rows = rows;

    put("\x1b[0m\n");
    lines(rows, 'L', 1);                /* screen: L01..L(rows-1), blank */
    snapshot(snapshot_a, rows);
    lines(rows, 'M', 4);                /* screen: M01..M(rows-1), blank */
    snapshot(snapshot_b, rows);

    /* A whole screen back: L01.. at the top again, from the history. */
    screen_scroll_view((int64_t)rows);
    c->offset_full = screen_scrollback_offset();
    c->bad_history_row = compare(snapshot_a, 0, 0, rows - 1);
    c->bar_drawn = last_row_differs(snapshot_b, rows);

    /* One line back: M00 from the history, then the live lines (drawn
     * from the cells) one row lower than they really are. */
    screen_scroll_view(-(int64_t)(rows - 1));
    c->offset_one = screen_scrollback_offset();
    c->bad_live_row = compare(snapshot_b, 0, 1, rows - 2);

    /* Back to the bottom: the live screen, cursor and all. */
    screen_scroll_view(INT64_MIN);
    c->offset_end = screen_scrollback_offset();
    c->bad_return_row = compare(snapshot_b, 0, 0, rows);

    /* A program owns the screen: no scrolling. */
    c->lent_ignored = true;
    if (screen_console_detach()) {
        c->lent_ignored = !screen_scrollback_ready();
        screen_scroll_view(5);
        c->lent_ignored = c->lent_ignored && screen_scrollback_offset() == 0;
        screen_console_attach();
    }
}

KTEST(screen_scrollback_redraws_exactly_what_was_shown)
{
    struct picture_check c;
    memset(&c, 0, sizeof c);
    snapshot_pages = (screen_width() * screen_height() * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
    snapshot_a = snapshot_pages > 0 ? vmm_alloc(snapshot_pages, VMM_WRITE) : NULL;
    snapshot_b = snapshot_pages > 0 ? vmm_alloc(snapshot_pages, VMM_WRITE) : NULL;
    if (snapshot_a != NULL && snapshot_b != NULL)
        console_draw(picture_draw, &c);
    if (snapshot_a != NULL)
        vmm_free(snapshot_a, snapshot_pages);
    if (snapshot_b != NULL)
        vmm_free(snapshot_b, snapshot_pages);
    snapshot_a = snapshot_b = NULL;
    if (!c.ready) {
        kprintf("    (no screen with scrollback here: nothing to check)\n");
        return;
    }
    KCHECK(c.memory);
    KCHECK_EQ(c.offset_full, c.rows);
    KCHECK_EQ(c.bad_history_row, -1);
    KCHECK(c.bar_drawn);
    KCHECK_EQ(c.offset_one, 1);
    KCHECK_EQ(c.bad_live_row, -1);
    KCHECK_EQ(c.offset_end, 0);
    KCHECK_EQ(c.bad_return_row, -1);
    KCHECK(c.lent_ignored);
}

/*
 * K527: while the console is lent (the desktop owns the screen), a scroll
 * moves no pixels; at the attach the pixels catch up from the cells, and
 * the screen shows exactly what printing the same lines attached shows.
 */
struct lent_check {
    bool     ready, memory, detached;
    uint64_t rows, moved_while_lent;
    int64_t  bad_row;
};

static void lent_draw(void *context)
{
    struct lent_check *c = context;
    c->ready = console_has_scrollback();
    if (!c->ready || snapshot_a == NULL)
        return;
    c->memory = true;
    uint64_t rows = screen_rows();
    c->rows = rows;
    /* Attached: three screens of lines, then a picture of the result. */
    put("\x1b[0m\n");
    lines(3 * rows, 'A', 2);
    snapshot(snapshot_a, rows);
    /* Lent: the same lines (the scroll and its colours as before). */
    put("\x1b[0m\n");
    lines(3 * rows, 'B', 5);            /* other text in the cells first */
    if (!screen_console_detach())
        return;
    c->detached = true;
    uint64_t moved = screen_pixel_rows_moved();
    put("\x1b[0m\n");
    screen_flush();
    /* One line at a time, each followed by an update's end: what each
     * kernel log line does (console_write_line). Before the fix every
     * one of them moved the window's pixels. */
    for (uint64_t i = 0; i < 3 * rows; i++) {
        lines_from(i, 1, 'A', 2);
        screen_flush();
    }
    c->moved_while_lent = screen_pixel_rows_moved() - moved;
    screen_console_attach();
    c->bad_row = compare(snapshot_a, 0, 0, rows);
}

KTEST(a_lent_console_scrolls_no_pixels_and_catches_up_when_attached)
{
    struct lent_check c;
    memset(&c, 0, sizeof c);
    c.bad_row = -2;
    snapshot_pages = (screen_width() * screen_height() * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
    snapshot_a = snapshot_pages > 0 ? vmm_alloc(snapshot_pages, VMM_WRITE) : NULL;
    if (snapshot_a != NULL)
        console_draw(lent_draw, &c);
    if (snapshot_a != NULL)
        vmm_free(snapshot_a, snapshot_pages);
    snapshot_a = NULL;
    if (!c.ready) {
        kprintf("    (no screen with scrollback here: nothing to check)\n");
        return;
    }
    KCHECK(c.memory);
    KCHECK(c.detached);
    KCHECK_EQ(c.moved_while_lent, 0u);
    KCHECK_EQ(c.bad_row, -1);
}

/*
 * A narrowed text window, as the boot screen makes: lines are kept as
 * wide as the window (wrapping at its edge, padded with blanks), and
 * scrolling back draws only inside it - the pictures around it stay.
 */
struct narrow_check {
    bool     ready;
    uint64_t width, half, offset, offset_after;
    bool     wrapped_ok, outside_kept, outside_after;
};

#define OUTSIDE_MAX 8192                /* pixels of a row compared, at most */
static uint32_t outside_row[OUTSIDE_MAX], outside_margin[OUTSIDE_MAX];

/* Are pixel row 0 (above the window) and the left margin of the window's
 * first pixel row as they were? */
static bool outside_unchanged(uint64_t margin_y, uint64_t margin_w)
{
    uint64_t width = screen_width() < OUTSIDE_MAX ? screen_width() : OUTSIDE_MAX;
    return memcmp(screen_framebuffer_row(0), outside_row, width * 4) == 0 &&
           memcmp(screen_framebuffer_row(margin_y), outside_margin, margin_w * 4) == 0;
}

static void narrow_draw(void *context)
{
    struct narrow_check *c = context;
    c->ready = console_has_scrollback() && screen_rows() >= 8 && screen_columns() >= 20;
    if (!c->ready)
        return;
    uint64_t rows = screen_rows(), columns = screen_columns();
    uint64_t top = 2, bottom = rows - 2, left = 4, right = columns - 4;
    uint64_t width = right - left, height = bottom - top;
    c->width = width;
    char text[32];

    put("\x1b[0m\n");
    screen_set_text_window(top, bottom, left, right);
    for (uint64_t i = 0; i < height + 3; i++) {
        ksnprintf(text, sizeof text, "SB-N%02lu\n", i);
        put(text);
    }
    /* A line of the window's width and one more character. */
    put("SB-NW");
    for (uint64_t i = 5; i < width; i++)
        put("y");
    put("Z\n");
    for (uint64_t i = 0; i < height; i++)
        put("\n");
    uint64_t back = find_line("SB-NWyy", height + 3);
    if (back > 1) {
        const struct sb_cell *line = screen_scrollback_line(back);
        const struct sb_cell *next = screen_scrollback_line(back - 1);
        c->wrapped_ok = sb_cell_char(line[width - 1]) == 'y' &&
                        sb_cell_char(line[width]) == ' ' &&     /* padding */
                        line_starts(next, "Z ");
    }

    /* What is around the window, then scroll back and forth. */
    screen_flush();
    uint64_t scan = screen_width() < OUTSIDE_MAX ? screen_width() : OUTSIDE_MAX;
    uint64_t margin_y = top * screen_cell_height(), margin_w = left * screen_cell_width();
    if (margin_w > OUTSIDE_MAX)
        margin_w = OUTSIDE_MAX;
    memcpy(outside_row, screen_framebuffer_row(0), scan * 4);
    memcpy(outside_margin, screen_framebuffer_row(margin_y), margin_w * 4);
    c->half = height / 2;
    screen_scroll_view((int64_t)c->half);
    c->offset = screen_scrollback_offset();
    c->outside_kept = outside_unchanged(margin_y, margin_w);
    screen_scroll_view(INT64_MIN);
    c->offset_after = screen_scrollback_offset();
    c->outside_after = outside_unchanged(margin_y, margin_w);

    screen_use_whole_screen();
    put("\n");
}

KTEST(screen_scrollback_in_a_narrow_window_stays_inside_it)
{
    struct narrow_check c;
    memset(&c, 0, sizeof c);
    console_draw(narrow_draw, &c);
    if (!c.ready) {
        kprintf("    (no screen with scrollback here: nothing to check)\n");
        return;
    }
    KCHECK(c.wrapped_ok);
    KCHECK(c.half > 0);
    KCHECK_EQ(c.offset, c.half);
    KCHECK(c.outside_kept);
    KCHECK_EQ(c.offset_after, 0);
    KCHECK(c.outside_after);
}
