/*
 * screen.c - draw text on the screen, pixel by pixel.
 *
 * WHAT IS A FRAMEBUFFER?
 * The graphics card shows whatever is in a block of memory called the
 * framebuffer. Each pixel is 4 bytes (32 bits): 0x00RRGGBB. Pixels are stored
 * row by row, left to right, top to bottom. Write a value to that memory and
 * the pixel on screen changes colour instantly. That is ALL we need for
 * graphics: no driver, because the firmware (BIOS/UEFI) already switched the
 * video card into this mode, and Limine tells us where the memory is.
 *
 *   pixel (x, y) is at:  address + y * pitch + x * 4
 *
 * "pitch" is the number of BYTES in one row. It can be larger than width*4,
 * because the graphics card may pad each row, so always use pitch.
 *
 * PERFORMANCE: THE BACK BUFFER
 * The framebuffer is mapped "write-combining" (mm/vmm.c): writes are
 * collected and sent to the graphics card in bursts - fast. READING it is
 * very slow, though: every read goes all the way to the device, uncached.
 * Scrolling needs to read the screen (to move the lines up), which on
 * real hardware or VMware costs milliseconds per line.
 *
 * So once the kernel has memory to spare (screen_attach_back_buffer, from
 * kernel.c), we keep a copy of every pixel in normal RAM: the BACK BUFFER.
 * Every drawing operation writes both copies; anything that needs to READ
 * pixels reads the back buffer. Scrolling then moves the lines in RAM
 * (fast) and writes them to the framebuffer (fast). Before that - early in
 * the boot - drawing works the same, only scrolling is slower.
 *
 * SCROLLING MANY LINES AT ONCE (with the back buffer and the text cells,
 * inside an update: screen_update_begin/end). Moving the window's pixels
 * up costs a copy of the whole window - megabytes - per line. So inside
 * an update a scroll moves only the text cells (the grid, below) and
 * counts how many lines the pixels are behind (`lag`); text drawn
 * meanwhile goes into the cells, its rows marked to be painted. When the
 * update ends (or anything else needs the pixels: a picture, the
 * pointer, lending the screen) the pixels catch up in one step: one move
 * by `lag` lines, the rows that came in and the rows written painted from
 * the cells, then one copy to the framebuffer. A program writing 100 lines
 * at once pays for one move, not 100 (drivers.screen/lines_100_one_update).
 *
 * WHILE THE CONSOLE IS LENT (detached, below) the pixels lag for as long
 * as it is lent, not only for one update: nobody sees the back buffer
 * until the console is attached again, so a scroll moves only the cells
 * and the pixels catch up ONCE, at the attach (or when anything else
 * needs them). The lag stops growing at the window's height: past that,
 * the catch-up paints every row from its cells and moves nothing. Before
 * (K527, the Legion, 26 December 2026), every kernel log line that
 * reached the bottom while the desktop ran moved the whole window's
 * pixels - about 8 MB at 1920x1080, 2.8 ms with the console lock held
 * and another CPU spinning for it.
 *
 * The mouse pointer is drawn only on the framebuffer, never into the back
 * buffer: the back buffer always holds the picture WITHOUT the arrow, so
 * removing the arrow is just copying those pixels back.
 *
 * LOCKING
 * These functions don't lock anything themselves: they are only called by
 * kprintf.c (which holds the console lock) and by panic (which has stopped
 * everything else). Use kprintf / console_write, not these, from other code.
 *
 * WHAT THE CONSOLE UNDERSTANDS
 * The bytes written are UTF-8 text, so 'é' (two bytes, C3 A9) is one
 * character. The font has ASCII and Latin-1 (U+0000-U+00FF); anything else
 * shows as '?'. Control characters and a small part of the "ANSI escape
 * codes" every terminal knows are interpreted, so programs can edit a line
 * in place (the shell's line editor does) and use colours:
 *
 *   \n new line   \r start of line   \b back one   \t next multiple of 8
 *   \f clear the screen
 *   ESC [ n A / B / C / D   cursor up / down / right / left n (default 1);
 *                           left wraps to the end of the previous line
 *   ESC [ row ; col H       cursor to row, col (counted from 1)
 *   ESC [ K / 1 K / 2 K     erase to the end / start / all of the line
 *   ESC [ J / 2 J           erase to the end of the screen / all of it
 *   ESC [ 3 J               erase all of it, and forget the scrollback
 *   ESC [ s / u             save / restore the cursor position
 *   ESC [ n ; ... m         colours: 0 reset, 30-37 and 90-97 text,
 *                           40-47 and 100-107 background, 39/49 default
 * Unknown sequences are swallowed, so they never show as garbage.
 *
 * THE TEXT WINDOW
 * Normally text uses the whole screen. The boot screen (boot/boot_screen.c)
 * draws a logo above the text and a progress bar below it, so it narrows
 * the text to a WINDOW: a block of rows and columns. Text wraps at the
 * window's right edge, starts new lines at its left edge, and scrolls only
 * the window's rows - the pictures around it stay where they are. Cursor
 * positions in escape sequences (ESC [ row ; col H) count from the
 * window's top-left corner. screen_reset() returns to the whole screen.
 *
 * DRAWING PICTURES
 * screen_fill_rect() and screen_draw_text() draw at any pixel position,
 * outside the text grid: the boot screen's logo, lines and progress bar.
 * They clip everything to the screen, so a wrong coordinate can never
 * write outside the framebuffer.
 *
 * THE MOUSE POINTER
 * Stage 6 draws an arrow where the mouse is. Before drawing it we save the
 * pixels under it, and put them back when it moves. Text output must not
 * draw "through" the arrow (or scroll it up the screen), so kprintf hides
 * it while it prints: screen_update_begin() / screen_update_end().
 *
 * LENDING THE SCREEN TO A PROGRAM
 * A graphical program (Stage 7's demo, Stage 8's window manager) can own
 * the screen (proc/syscall_display.c). The console must then stop drawing
 * on it - but kernel messages and program output must not be lost. So
 * the console is DETACHED: it keeps drawing exactly as before, but into
 * the back buffer only. All drawing goes through `front`, which normally
 * points at the framebuffer; detached, it points at the back buffer too.
 * When the program lets go, the console is ATTACHED again: the back
 * buffer, with everything printed meanwhile, is copied to the screen.
 *
 * SCROLLBACK: TEXT, NOT PIXELS
 * Pixels that scroll off the top are gone. To let Shift+Page Up show them
 * again, we also keep the TEXT: a grid of cells (character, foreground,
 * background; struct sb_cell, 8 bytes) for every character box of the
 * screen, written by every drawing path - draw_char, clear_cells, the
 * erase sequences, scroll(), clearing - so it always says what the text
 * window shows. When scroll() pushes the window's top line away, its
 * cells go into the HISTORY, a ring of lines (drivers/scrollback.c).
 * Both get their memory once, after the back buffer
 * (screen_attach_scrollback, from kernel.c); before that, or without the
 * memory, there is simply no scrollback. Nothing is allocated later.
 *
 * Scrolling back (screen_scroll_view, for Shift+Page Up/Down - the keys
 * are caught in input/tty.c) draws the window from the cells: history
 * lines at the top, the window's own lines below, a one-line bar at the
 * bottom saying how far back we are. That picture goes to the
 * framebuffer ONLY: the back buffer keeps the live screen, so going back
 * to it (any output, any other key, a picture drawn, lending the screen,
 * a panic) is just copying the back buffer to the screen - it never
 * needs the history. Scrolling therefore needs the back buffer too.
 *
 * `\f` (the shell's `clear`) and screen_reset keep what was on the
 * window: its lines go into the history first, the way a terminal keeps
 * a cleared screen in its scrollback. ESC [ 3 J forgets the history.
 *
 * KERNEL MESSAGES SURVIVE (K1072). Kernel messages and programs' output
 * share this one screen, and a program's escape sequences used to be able
 * to wipe the kernel's lines - ESC [ 2 J, an erase of the line, the
 * cursor moved up and text written over them - or, by leaving a sequence
 * half-written (ESC [), to eat the start of the next kernel line: its
 * text completed the program's sequence ("K" erased the line). Now:
 *   - Each source has its own decoder: what the kernel prints and what a
 *     program writes (screen_text_source; the console sets it around a
 *     program's SYS_CONSOLE_WRITE, lib/kprintf.c) are parsed apart - a
 *     sequence, a UTF-8 character and the colours of one never run into
 *     the other's.
 *   - A row that kernel text was drawn into is MARKED. Before a
 *     program's text or erase touches a marked row, the row goes into
 *     the history as it is (flagged SB_LINE_KERNEL), so Shift+Page Up
 *     still shows the message; then the program's change is made. The
 *     rows above it go in first, in order, and rows kept this way are
 *     not pushed again when they scroll off unless they changed
 *     (row_touched: the history stays in order, without duplicates).
 *   - A program's ESC [ 3 J forgets the program's lines in the history,
 *     not the kernel's (scrollback_keep_flagged); the kernel's own ESC [
 *     3 J (the rescue console) forgets everything, as before.
 * The scrollback is a ring of SCROLLBACK_LINES: the record that keeps
 * every message is the kernel log (`log`, lib/klog.c), not the screen.
 * Rows past KERNEL_ROWS_MAX (a screen over 9216 pixels high) are not
 * marked. Before the scrollback's memory is there, nothing can be kept.
 */
#include <stdint.h>
#include <stddef.h>
#include "drivers/screen.h"
#include "drivers/scrollback.h"
#include "lib/font.h"
#include "lib/format.h"
#include "lib/string.h"

#define SCALE       2                 /* draw each font pixel as 2x2        */
#define CHAR_W      (8 * SCALE)       /* width of one character cell        */
#define CHAR_H      (8 * SCALE + 2)   /* height, plus 2 pixels line spacing */

/* Everything we know about the screen. "static" = private to this file. */
static uint8_t  *fb;          /* start of framebuffer memory               */
static uint64_t  fb_width;    /* in pixels                                  */
static uint64_t  fb_height;   /* in pixels                                  */
static uint64_t  fb_pitch;    /* bytes per row                              */
static uint32_t *back;        /* the back buffer (width x height), or NULL  */
static uint8_t  *front;       /* where drawing goes: fb, or `back` while a  */
static uint64_t  front_pitch; /* program owns the screen (see the top)      */
static bool      detached;    /* a program owns the screen                  */
static bool      quiet;       /* screen_set_quiet: text is not drawn        */

static uint64_t  columns, rows;       /* size of the text grid              */
static uint64_t  cursor_col, cursor_row;
static uint64_t  saved_col, saved_row;
static uint32_t  default_fg = COLOR_GRAY;
static uint32_t  default_bg = COLOR_BLUE;
static uint32_t  fg_color = COLOR_GRAY;
static uint32_t  bg_color = COLOR_BLUE;

/* The text window: rows [win_top, win_bottom) and columns [win_left,
 * win_right). The cursor always stays inside it. */
static uint64_t  win_top, win_bottom, win_left, win_right;

/* Scrollback (see the top): the cells of the whole text grid (rows x
 * columns, or NULL), the lines that scrolled off, and how many lines
 * back the screen shows now (0 = the live screen). */
static struct sb_cell   *grid;
static struct scrollback history;
static uint64_t          view_offset;

/* SCROLLING MANY LINES AT ONCE (the top): the window's pixels in the back
 * buffer are `lag` lines behind the cells; `dirty` marks the rows whose
 * cells changed meanwhile (bit r: grid row r); `cursor_owed`: the cursor
 * bar is to be drawn when they catch up. */
#define LAG_ROWS_MAX 256
static uint64_t lag;
static uint64_t dirty[LAG_ROWS_MAX / 64];
static bool     cursor_owed;

#define SCROLLBACK_LINES     2000                   /* we aim for this ...   */
#define SCROLLBACK_MAX_BYTES (4ull * 1024 * 1024)   /* ... but no more RAM   */

/* The byte-stream decoder: escape sequences and UTF-8. */
enum parse_state { TEXT, ESCAPE, CSI };
#define CSI_MAX_PARAMS 8
static enum parse_state parse_state = TEXT;
static uint32_t csi_params[CSI_MAX_PARAMS];
static unsigned csi_count;              /* parameters started so far     */
static uint32_t utf8_codepoint;
static unsigned utf8_remaining;         /* continuation bytes still due  */

/* KERNEL MESSAGES SURVIVE (the top): whose text is being drawn, and the
 * decoder (with its colours) of the source that is NOT drawing now. The
 * drawing source's decoder is the variables above (and fg/bg_color). */
struct decoder {
    enum parse_state state;
    uint32_t params[CSI_MAX_PARAMS];
    unsigned count;
    uint32_t codepoint;
    unsigned remaining;
    uint32_t fg, bg;
    bool     fresh;                     /* never used: default colours   */
};
static enum screen_text_source text_source = SCREEN_TEXT_KERNEL;
static struct decoder parked_decoder = { .state = TEXT, .fresh = true };

/* Rows kernel text was drawn into (bit r: grid row r), not yet kept;
 * and rows already in the history as they are now (kept early, below:
 * not pushed again when they scroll off, unless they change first). */
#define KERNEL_ROWS_MAX 512
static uint64_t kernel_rows[KERNEL_ROWS_MAX / 64];
static uint64_t kept_rows[KERNEL_ROWS_MAX / 64];

/* SECRETS ARE FORGOTTEN (K1220): rows text for the screen only was drawn
 * into (screen_text_secret, around console_write_screen_only: the
 * encrypted homes' recovery key). They move with their cells; a secret
 * row that goes into the history is flagged SB_LINE_SECRET there, and
 * screen_forget_secrets blanks the rows still on the screen and removes
 * and wipes the flagged history lines - so the next person at the console
 * can't page back to the key. Rows past KERNEL_ROWS_MAX can't be marked:
 * screen_forget_secrets then blanks the whole grid below it. */
static uint64_t secret_rows[KERNEL_ROWS_MAX / 64];
static bool     secret_text;            /* screen_text_secret(true) now    */

/* The mouse pointer. */
#define POINTER_W 11
#define POINTER_H 17
static bool     pointer_enabled;        /* a mouse has reported a position */
static bool     pointer_drawn;          /* the arrow is on screen now      */
static int      hide_depth;             /* > 0: an update is in progress   */
static int64_t  pointer_x, pointer_y;   /* its tip                         */
static uint32_t under_pointer[POINTER_H][POINTER_W];

/* The arrow: 'X' = black outline, 'o' = white inside, '.' = transparent. */
static const char *const pointer_shape[POINTER_H] = {
    "X..........",
    "XX.........",
    "XoX........",
    "XooX.......",
    "XoooX......",
    "XooooX.....",
    "XoooooX....",
    "XooooooX...",
    "XoooooooX..",
    "XooooooooX.",
    "XoooooXXXXX",
    "XooXooX....",
    "XoX.XooX...",
    "XX..XooX...",
    "X....XooX..",
    ".....XooX..",
    "......XX...",
};

/* The 16 colours of escape codes 30-37 / 90-97 (the classic VGA ones). */
static const uint32_t ansi_colors[16] = {
    0x000000, 0xAA0000, 0x00AA00, 0xAA5500, 0x0000AA, 0xAA00AA, 0x00AAAA, 0xAAAAAA,
    0x555555, 0xFF5555, 0x55FF55, 0xFFFF55, 0x5555FF, 0xFF55FF, 0x55FFFF, 0xFFFFFF,
};

/* ------------------------------------------------------------ pixels -- */

static inline uint32_t *pixel_at(uint64_t x, uint64_t y)
{
    return (uint32_t *)(front + y * front_pitch + x * 4);
}

/* The same pixel in the back buffer (only if there is one). */
static inline uint32_t *back_at(uint64_t x, uint64_t y)
{
    return back + y * fb_width + x;
}

/* Write a run of pixels to the screen (and the back buffer). */
static inline void put_pixels(uint64_t x, uint64_t y, const uint32_t *pixels, uint64_t count)
{
    memcpy(pixel_at(x, y), pixels, count * 4);
    if (back != NULL)
        memcpy(back_at(x, y), pixels, count * 4);
}

/* Fill a rectangle with one colour. */
static void fill_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint32_t color)
{
    for (uint64_t row = y; row < y + h; row++) {
        uint32_t *p = pixel_at(x, row);
        for (uint64_t col = 0; col < w; col++)
            p[col] = color;
        if (back != NULL) {
            uint32_t *b = back_at(x, row);
            for (uint64_t col = 0; col < w; col++)
                b[col] = color;
        }
    }
}

/* The 8x8 picture of a character ('?' if the font doesn't have it). */
static const uint8_t *glyph_for(uint32_t c)
{
    if (c < 0x80)
        return font8x8[c];
    if (c >= 0xA0 && c <= 0xFF)
        return font8x8_latin1[c - 0xA0];
    return font8x8['?'];
}

/*
 * Paint one character into text cell (col, row) of a picture that starts
 * at `target` with `pitch` bytes a row: every pixel of the cell is written
 * exactly once, foreground or background.
 */
static void paint_cell(uint8_t *target, uint64_t pitch, uint32_t c, uint64_t col,
                       uint64_t row, uint32_t fg, uint32_t bg)
{
    const uint8_t *glyph = glyph_for(c);
    uint64_t px = col * CHAR_W;
    uint64_t py = row * CHAR_H;

    /* Build each pixel row once, then write it (all of its scaled copies)
     * as one run: whole runs are what write-combining is fast at. */
    uint32_t line[CHAR_W];
    for (int gy = 0; gy < 8; gy++) {
        uint8_t bits = glyph[gy];
        uint32_t *p = line;
        for (int gx = 0; gx < 8; gx++) {
            uint32_t color = (bits >> gx) & 1 ? fg : bg;
            for (int sx = 0; sx < SCALE; sx++)
                *p++ = color;
        }
        for (int sy = 0; sy < SCALE; sy++)
            memcpy(target + (py + (uint64_t)(gy * SCALE + sy)) * pitch + px * 4, line,
                   sizeof line);
    }
    /* The line spacing below the glyph. */
    for (int i = 0; i < CHAR_W; i++)
        line[i] = bg;
    for (uint64_t y = py + 8 * SCALE; y < py + CHAR_H; y++)
        memcpy(target + y * pitch + px * 4, line, sizeof line);
}

/* The cell (col, row) of the grid, or NULL without scrollback. */
static inline struct sb_cell *grid_at(uint64_t col, uint64_t row)
{
    return grid != NULL ? grid + row * columns + col : NULL;
}

static void settle(void);

/* While the pixels lag (SCROLLING MANY LINES AT ONCE), a row inside the
 * window is only marked; its pixels come from its cells when they catch
 * up. True: marked (nothing to paint now). */
static bool defer_row(uint64_t row)
{
    if (lag == 0)
        return false;
    if (row < win_top || row >= win_bottom) {
        settle();                       /* (outside the window: never, but safe) */
        return false;
    }
    dirty[row / 64] |= 1ull << (row % 64);
    return true;
}

/* KERNEL MESSAGES SURVIVE: the marks of the rows kernel text is in. */
static bool row_marked(uint64_t row)
{
    return row < KERNEL_ROWS_MAX && (kernel_rows[row / 64] >> (row % 64) & 1);
}

static void set_row_bit(uint64_t *bits, uint64_t row, bool on)
{
    if (row >= KERNEL_ROWS_MAX)
        return;
    if (on)
        bits[row / 64] |= 1ull << (row % 64);
    else
        bits[row / 64] &= ~(1ull << (row % 64));
}

static void set_row_mark(uint64_t row, bool on)
{
    set_row_bit(kernel_rows, row, on);
}

static bool row_kept(uint64_t row)
{
    return row < KERNEL_ROWS_MAX && (kept_rows[row / 64] >> (row % 64) & 1);
}

static bool row_secret(uint64_t row)
{
    return row < KERNEL_ROWS_MAX && (secret_rows[row / 64] >> (row % 64) & 1);
}

/* Secret text drawn in a row past the marks (a screen over 9216 pixels
 * high): screen_forget_secrets can't tell which, so it blanks them all. */
static bool secret_unmarked;

static void remember_line(uint64_t row);

/*
 * A row is about to change: kernel text marks it; a program about to
 * change a marked row keeps it in the history first (the top). Only
 * with the cells (the history is made from them).
 *
 * In ORDER, once (fresh review of K1072): the history is oldest at the
 * top, so the rows above the marked one - still on the screen, older on
 * it - go in first, the window's top row first; every row so kept is
 * flagged KEPT and is not pushed again when it scrolls off, unless it
 * changes before (then what it showed afterwards goes in too, later, as
 * a terminal would have scrolled it). Before, only the marked row went
 * in at once: the rows above it landed after it, and the row itself,
 * with the program's text, a second time.
 */
static void row_touched(uint64_t row, bool drawing)
{
    if (grid == NULL)
        return;
    if (text_source == SCREEN_TEXT_PROGRAM && row_marked(row) && row >= win_top &&
        row < win_bottom) {
        for (uint64_t r = win_top; r <= row; r++) {
            if (!row_kept(r))
                remember_line(r);       /* (clears the mark) */
            set_row_bit(kept_rows, r, true);
        }
    }
    set_row_bit(kept_rows, row, false);     /* it changes now */
    if (text_source == SCREEN_TEXT_KERNEL && drawing)
        set_row_mark(row, true);
    if (secret_text && drawing) {
        set_row_bit(secret_rows, row, true);
        if (row >= KERNEL_ROWS_MAX)
            secret_unmarked = true;
    }
}

/* Draw one character into text cell (col, row), in the current colours:
 * on the screen, in the back buffer, and in the grid. */
static void draw_char(uint32_t c, uint64_t col, uint64_t row)
{
    row_touched(row, true);
    struct sb_cell *cell = grid_at(col, row);
    if (cell != NULL)
        *cell = sb_cell_make(c, fg_color, bg_color);
    if (defer_row(row))
        return;
    paint_cell(front, front_pitch, c, col, row, fg_color, bg_color);
    if (back != NULL && !detached)          /* (detached: front IS back) */
        paint_cell((uint8_t *)back, fb_width * 4, c, col, row, fg_color, bg_color);
}

/* Blank text cells [from, to) of one row. */
static void clear_cells(uint64_t row, uint64_t from, uint64_t to)
{
    if (from >= to)
        return;
    row_touched(row, false);
    struct sb_cell *cell = grid_at(from, row);
    if (cell != NULL)
        for (uint64_t i = 0; i < to - from; i++)
            cell[i] = sb_cell_make(' ', fg_color, bg_color);
    if (defer_row(row))
        return;
    fill_rect(from * CHAR_W, row * CHAR_H, (to - from) * CHAR_W, CHAR_H, bg_color);
}

/*
 * Pixel rows [stale_top, stale_bottom) of the framebuffer are out of date:
 * the back buffer (always complete and current) has newer contents there.
 * Scrolling only moves lines in the back buffer and widens this range;
 * the framebuffer is brought up to date ONCE, when the update ends.
 *
 * Why: the framebuffer is uncached/write-combined video memory, the
 * slowest memory in the machine. Copying the whole text window to it for
 * every scrolled line made printing 50 lines cost 50 full-screen copies
 * (a visible stall in `ls` of a big directory, or a boot log); now it
 * costs one.
 */
static uint64_t stale_top = UINT64_MAX, stale_bottom;

static void mark_stale(uint64_t top, uint64_t bottom)
{
    if (top < stale_top)
        stale_top = top;
    if (bottom > stale_bottom)
        stale_bottom = bottom;
}

/* Copy the stale rows from the back buffer to the framebuffer (the
 * lagging pixels caught up first). Lent: nothing to copy, and the pixels
 * go on lagging (WHILE THE CONSOLE IS LENT). */
static void flush_stale(void)
{
    if (detached)
        return;
    settle();
    if (stale_top >= stale_bottom)
        return;
    if (back != NULL && !detached)
        for (uint64_t y = stale_top; y < stale_bottom; y++)
            memcpy(pixel_at(0, y), back_at(0, y), fb_width * 4);
    stale_top = UINT64_MAX;
    stale_bottom = 0;
}

/* What a never-written part of a history line holds. */
static struct sb_cell blank_cell(void)
{
    return sb_cell_make(' ', default_fg, default_bg);
}

/* Keep the window's line `row` in the history - flagged as a kernel
 * message if it is marked; it is kept now, so the mark goes. */
static void remember_line(uint64_t row)
{
    /* Kept already, unchanged since (row_touched): it is in the history. */
    if (grid != NULL && !row_kept(row))
        scrollback_push_flags(&history, grid_at(win_left, row),
                              (uint32_t)(win_right - win_left), blank_cell(),
                              (row_marked(row) ? SB_LINE_KERNEL : 0) |
                              (row_secret(row) || (row >= KERNEL_ROWS_MAX && secret_unmarked)
                               ? SB_LINE_SECRET : 0));
    set_row_mark(row, false);
    set_row_bit(kept_rows, row, false);
}

/* Move the window's pixel rows [src, src + count) up to dst, in a picture
 * at `base` with `pitch` bytes a row. Only the window's columns move: the
 * boot screen's pictures beside a narrowed window stay where they are. A
 * window as wide as the screen is one memmove of whole rows. */
static uint64_t pixel_rows_moved;      /* screen_pixel_rows_moved (tests) */

static void move_window_rows(uint8_t *base, uint64_t pitch, uint64_t dst, uint64_t src,
                             uint64_t count)
{
    pixel_rows_moved += count;
    if (win_left == 0 && win_right == columns && pitch == fb_width * 4) {
        memmove(base + dst * pitch, base + src * pitch, count * pitch);
        return;
    }
    uint64_t x = win_left * CHAR_W * 4, bytes = (win_right - win_left) * CHAR_W * 4;
    for (uint64_t y = 0; y < count; y++)
        memmove(base + (dst + y) * pitch + x, base + (src + y) * pitch + x, bytes);
}

/* Paint text row `row` of the window from its cells, into the back buffer
 * (which is also `front` while the console is lent). */
static void paint_row_from_cells(uint64_t row)
{
    const struct sb_cell *cell = grid_at(win_left, row);
    for (uint64_t c = 0; c < win_right - win_left; c++)
        paint_cell((uint8_t *)back, fb_width * 4, sb_cell_char(cell[c]), win_left + c, row,
                   sb_cell_fg(cell[c]), sb_cell_bg(cell[c]));
}

static void draw_cursor(bool shown);

/* The lagging pixels catch up (SCROLLING MANY LINES AT ONCE): one move by
 * `lag` lines, the rows that came in and the rows written painted from
 * their cells, all of the window then stale (one copy to the screen). */
static void settle(void)
{
    if (lag == 0)
        return;
    uint64_t height = win_bottom - win_top;
    uint64_t shift = lag;
    lag = 0;
    if (shift < height)
        move_window_rows((uint8_t *)back, fb_width * 4, win_top * CHAR_H,
                         (win_top + shift) * CHAR_H, (height - shift) * CHAR_H);
    for (uint64_t r = win_top; r < win_bottom; r++)
        if (r >= win_bottom - shift || (dirty[r / 64] >> (r % 64) & 1))
            paint_row_from_cells(r);
    memset(dirty, 0, sizeof dirty);
    if (!detached)
        mark_stale(win_top * CHAR_H, win_bottom * CHAR_H);
    if (cursor_owed) {
        cursor_owed = false;
        draw_cursor(true);
    }
}

/* May this scroll leave the pixels behind (SCROLLING MANY LINES AT
 * ONCE)? Inside an update, or while the console is lent (WHILE THE
 * CONSOLE IS LENT), with the back buffer and the cells. */
static bool can_lag(void)
{
    return (hide_depth > 0 || detached) && back != NULL && grid != NULL && view_offset == 0 &&
           rows <= LAG_ROWS_MAX;
}

/*
 * The cursor reached the bottom of the window: move the window's lines up
 * by one - its cells, its pixels (only the window's columns, see
 * move_window_rows) - and clear its last line. Inside an update the
 * pixels may lag (settle); else, with a back buffer, the lines move in
 * RAM and the framebuffer is written (never read); without one, early in
 * the boot, they move in the framebuffer itself.
 */
static void scroll(void)
{
    remember_line(win_top);
    if (grid != NULL)                       /* the cells move up with the pixels */
        memmove(grid_at(0, win_top), grid_at(0, win_top + 1),
                (win_bottom - win_top - 1) * columns * sizeof *grid);
    /* ... and so do the kernel marks (bit r+1 to bit r); the new last
     * line has none. */
    for (uint64_t r = win_top; r + 1 < win_bottom; r++) {
        set_row_mark(r, row_marked(r + 1));
        set_row_bit(kept_rows, r, row_kept(r + 1));
        set_row_bit(secret_rows, r, row_secret(r + 1));
    }
    set_row_mark(win_bottom - 1, false);
    set_row_bit(kept_rows, win_bottom - 1, false);
    set_row_bit(secret_rows, win_bottom - 1, false);
    uint64_t first = win_top * CHAR_H;                     /* pixel rows */
    uint64_t count = (win_bottom - win_top - 1) * CHAR_H;
    if (can_lag()) {
        uint64_t height = win_bottom - win_top;
        if (lag < height)
            lag++;
        /* The marks move up with their cells (bit r+1 to bit r). */
        for (uint64_t r = win_top; r + 1 < win_bottom; r++) {
            uint64_t below = dirty[(r + 1) / 64] >> ((r + 1) % 64) & 1;
            dirty[r / 64] = (dirty[r / 64] & ~(1ull << (r % 64))) | below << (r % 64);
        }
        dirty[(win_bottom - 1) / 64] &= ~(1ull << ((win_bottom - 1) % 64));
    } else if (back != NULL) {
        /* Move the lines in RAM, then write the result to the screen:
         * no slow framebuffer reads at all. */
        move_window_rows((uint8_t *)back, fb_width * 4, first, first + CHAR_H, count);
        if (!detached) {
            mark_stale(first, first + count);
            /* Outside an update (nobody will call screen_update_end):
             * copy now, as before. */
            if (hide_depth == 0)
                flush_stale();
        }
    } else {
        move_window_rows(fb, fb_pitch, first, first + CHAR_H, count);
    }
    clear_cells(win_bottom - 1, win_left, win_right);
    cursor_row = win_bottom - 1;
}

/* Draw (or erase) a thin bar under the cell where the next character
 * will go. */
static void draw_cursor(bool shown)
{
    if (lag > 0) {
        cursor_owed = shown;            /* the repaint erases; settle draws */
        return;
    }
    uint32_t color = shown ? fg_color : bg_color;
    /* Erasing: the cell's own background, as a redraw from the grid
     * would paint it (the current colour may have changed since). */
    struct sb_cell *cell = grid_at(cursor_col, cursor_row);
    if (!shown && cell != NULL)
        color = sb_cell_bg(*cell);
    /* In the 2-pixel line spacing under the glyph (rows 8*SCALE ..
     * CHAR_H-1), which no glyph pixel uses: erasing the bar can then never
     * wipe part of a character (it used to cover the glyph's last pixel
     * row, cutting the bottom off "g", "j", "_" next to the cursor). */
    fill_rect(cursor_col * CHAR_W, cursor_row * CHAR_H + 8 * SCALE, CHAR_W,
              CHAR_H - 8 * SCALE, color);
}

/* ----------------------------------------------------------- pointer -- */

/* Does the back buffer hold what is under the arrow? Not while the
 * screen shows the history: the back buffer has the live screen. (The
 * arrow is always hidden while that changes: see show_live.) */
static bool back_under_pointer(void)
{
    return back != NULL && view_offset == 0;
}

static void pointer_restore(void)
{
    if (!pointer_drawn || detached)
        return;
    settle();                           /* the pixels under it, current */
    for (int y = 0; y < POINTER_H; y++) {
        int64_t sy = pointer_y + y;
        if (sy < 0 || (uint64_t)sy >= fb_height)
            continue;
        for (int x = 0; x < POINTER_W; x++) {
            int64_t sx = pointer_x + x;
            if (sx >= 0 && (uint64_t)sx < fb_width && pointer_shape[y][x] != '.')
                *pixel_at((uint64_t)sx, (uint64_t)sy) =
                    back_under_pointer() ? *back_at((uint64_t)sx, (uint64_t)sy)
                                         : under_pointer[y][x];
        }
    }
    pointer_drawn = false;
}

static void pointer_draw(void)
{
    if (pointer_drawn || !pointer_enabled || hide_depth > 0 || detached)
        return;
    flush_stale();              /* the arrow goes on top of current pixels */
    for (int y = 0; y < POINTER_H; y++) {
        int64_t sy = pointer_y + y;
        if (sy < 0 || (uint64_t)sy >= fb_height)
            continue;
        for (int x = 0; x < POINTER_W; x++) {
            int64_t sx = pointer_x + x;
            char shape = pointer_shape[y][x];
            if (sx < 0 || (uint64_t)sx >= fb_width || shape == '.')
                continue;
            uint32_t *p = pixel_at((uint64_t)sx, (uint64_t)sy);
            if (!back_under_pointer())
                under_pointer[y][x] = *p;   /* (else the back buffer has it) */
            *p = shape == 'X' ? 0x000000 : 0xFFFFFF;
        }
    }
    pointer_drawn = true;
}

void screen_pointer_set(int64_t x, int64_t y)
{
    if (fb == NULL)
        return;
    pointer_restore();
    pointer_x = x;
    pointer_y = y;
    pointer_enabled = true;
    pointer_draw();
}

void screen_update_begin(void)
{
    if (fb != NULL && hide_depth++ == 0)
        pointer_restore();
}

void screen_update_end(void)
{
    if (fb != NULL && hide_depth > 0 && --hide_depth == 0) {
        flush_stale();
        pointer_draw();
    }
}

void screen_flush(void)
{
    if (fb != NULL && view_offset == 0)
        flush_stale();
}

/* --------------------------------------------------------- scrollback -- */

/* Back to the live screen, if the history is shown: the back buffer has
 * the live picture (see the top), so this never reads the history. */
static void show_live(void)
{
    if (view_offset == 0)
        return;
    bool had_pointer = pointer_drawn;
    pointer_restore();                  /* (the arrow is over the history) */
    view_offset = 0;
    if (!detached && back != NULL)
        for (uint64_t y = win_top * CHAR_H; y < win_bottom * CHAR_H; y++)
            memcpy(pixel_at(0, y), back_at(0, y), fb_width * 4);
    if (had_pointer)
        pointer_draw();
}

/* Does a row of the window have any text (not only spaces)? */
static bool row_has_text(uint64_t row)
{
    const struct sb_cell *cell = grid_at(win_left, row);
    for (uint64_t i = 0; i < win_right - win_left; i++)
        if (sb_cell_char(cell[i]) != ' ')
            return true;
    return false;
}

/* The window is about to be cleared: keep its lines (down to the last one
 * with text) in the history, as a terminal keeps a cleared screen. */
static void remember_window(void)
{
    if (grid == NULL)
        return;
    uint64_t end = win_top;             /* one past the last row with text */
    for (uint64_t r = win_top; r < win_bottom; r++)
        if (row_has_text(r))
            end = r + 1;
    for (uint64_t r = win_top; r < end; r++)
        remember_line(r);
}

/* The bar on the window's last line while scrolled back: inverted colours. */
static void draw_view_bar(uint64_t row, uint64_t width)
{
    char text[96];
    ksnprintf(text, sizeof text,
              "-- scrolled back %lu lines: Shift+Page Down, or type to return --", view_offset);
    if (strlen(text) > width)
        ksnprintf(text, sizeof text, "-- %lu lines back --", view_offset);
    size_t length = strlen(text);
    for (uint64_t i = 0; i < width; i++)
        paint_cell(front, front_pitch, i < length ? (uint8_t)text[i] : ' ', win_left + i, row,
                   default_bg, default_fg);
}

/*
 * Draw the window as it looked `view_offset` lines ago - from the cells:
 * history lines at the top, then the window's own lines - on the
 * framebuffer only, with the bar on the last line. The pointer must be
 * hidden.
 */
static void draw_view(void)
{
    flush_stale();                      /* nothing may overwrite it later */
    uint64_t height = win_bottom - win_top, width = win_right - win_left;
    for (uint64_t i = 0; i + 1 < height; i++) {
        const struct sb_cell *line = i >= view_offset
            ? grid_at(win_left, win_top + i - view_offset)
            : scrollback_line(&history, (uint32_t)(view_offset - i));
        for (uint64_t c = 0; c < width; c++) {
            struct sb_cell cell = line != NULL ? line[c] : blank_cell();
            paint_cell(front, front_pitch, sb_cell_char(cell), win_left + c, win_top + i,
                       sb_cell_fg(cell), sb_cell_bg(cell));
        }
    }
    draw_view_bar(win_bottom - 1, width);
}

bool screen_scrollback_ready(void)
{
    return fb != NULL && back != NULL && grid != NULL && !detached && !quiet;
}

void screen_scroll_view(int64_t lines)
{
    if (!screen_scrollback_ready())
        return;
    uint64_t target = view_offset;
    if (lines >= 0) {
        target += (uint64_t)lines < history.count ? (uint64_t)lines : history.count;
        if (target > history.count)
            target = history.count;
    } else {
        uint64_t down = (uint64_t)(-(lines + 1)) + 1;   /* (also INT64_MIN) */
        target = down < target ? target - down : 0;
    }
    if (target == view_offset)
        return;
    if (target == 0) {
        show_live();
        return;
    }
    bool had_pointer = pointer_drawn;
    pointer_restore();                  /* from where it is now ... */
    view_offset = target;
    draw_view();
    if (had_pointer)
        pointer_draw();                 /* ... to over the history */
}

uint64_t screen_scrollback_offset(void) { return view_offset; }
uint64_t screen_scrollback_count(void)  { return grid != NULL ? history.count : 0; }
uint64_t screen_window_rows(void)       { return fb == NULL ? 0 : win_bottom - win_top; }

const struct sb_cell *screen_scrollback_line(uint64_t back_lines)
{
    if (grid == NULL || back_lines > UINT32_MAX)
        return NULL;
    return scrollback_line(&history, (uint32_t)back_lines);
}

void screen_scrollback_stop(void)
{
    settle();                           /* (from the cells, before they go) */
    show_live();
    grid = NULL;                        /* nothing is recorded or shown now */
    /* A panic may have struck in the middle of an update, which nobody
     * will end now: from here every character shows (and every scroll is
     * copied to the screen) at once, the pointer hidden for good. */
    pointer_restore();
    pointer_enabled = false;
    hide_depth = 0;
    flush_stale();
}

void screen_text_secret(bool on)
{
    secret_text = on;
}

uint64_t screen_forget_secrets(void)
{
    if (fb == NULL)
        return 0;
    settle();                           /* (lagging pixels come from the cells) */
    show_live();                        /* (the history may be on the screen) */
    /* The pixels saved under the arrow may hold part of the key: put them
     * back first, so the blanking covers them and the arrow saves blank. */
    bool had_pointer = pointer_drawn;
    pointer_restore();
    uint64_t forgotten = 0;
    /* The rows on the screen: cells and pixels, the whole row (the text
     * window may have changed since the key was drawn). */
    for (uint64_t r = 0; r < rows; r++) {
        if (!row_secret(r) && !(secret_unmarked && r >= KERNEL_ROWS_MAX))
            continue;
        if (grid != NULL)
            for (uint64_t c = 0; c < columns; c++)
                *grid_at(c, r) = sb_cell_make(' ', default_fg, default_bg);
        fill_rect(0, r * CHAR_H, fb_width, CHAR_H, default_bg);
        set_row_bit(secret_rows, r, false);
        forgotten++;
    }
    secret_unmarked = false;
    if (had_pointer)
        pointer_draw();
    if (grid != NULL)
        forgotten += scrollback_forget_flagged(&history, SB_LINE_SECRET);
    return forgotten;
}

/* How many lines the history gets: SCROLLBACK_LINES, unless that is more
 * than SCROLLBACK_MAX_BYTES (a very wide screen). */
static uint32_t history_capacity(void)
{
    size_t line = columns * sizeof(struct sb_cell);
    size_t lines = SCROLLBACK_MAX_BYTES / line;
    return lines < SCROLLBACK_LINES ? (uint32_t)lines : SCROLLBACK_LINES;
}

size_t screen_scrollback_size(void)
{
    if (fb == NULL)
        return 0;
    return rows * columns * sizeof(struct sb_cell) +
           scrollback_bytes((uint32_t)columns, history_capacity());
}

bool screen_attach_scrollback(void *memory, size_t size)
{
    if (fb == NULL || back == NULL || grid != NULL || memory == NULL ||
        size < screen_scrollback_size())
        return false;
    /* What is on the screen now was never recorded: the cells start
     * blank, and only text drawn from now on is kept. */
    struct sb_cell *cells = memory;
    for (uint64_t i = 0; i < rows * columns; i++)
        cells[i] = blank_cell();
    scrollback_init(&history, cells + rows * columns, (uint32_t)columns, history_capacity());
    grid = cells;
    return true;
}

/* -------------------------------------------------------------- setup -- */

bool screen_init(void *address, uint64_t width, uint64_t height, uint64_t pitch)
{
    /*
     * Refuse a framebuffer we can't use safely, instead of drawing outside
     * it: too small for even one character, or rows shorter than the width.
     * The kernel then keeps running with serial output only.
     */
    if (address == NULL || width / CHAR_W == 0 || height / CHAR_H == 0 ||
        pitch < width * 4)
        return false;

    fb_width = width;
    fb_height = height;
    fb_pitch = pitch;
    front_pitch = pitch;
    columns = width / CHAR_W;
    rows = height / CHAR_H;
    win_top = 0;
    win_bottom = rows;
    win_left = 0;
    win_right = columns;
    front = address;
    fb = address;               /* set last: from now on, drawing is on */
    screen_clear();
    return true;
}

/* Clear the whole framebuffer (not just the window). */
static void clear_everything(void)
{
    bool had_pointer = pointer_drawn;
    pointer_drawn = false;      /* the pixels under it are gone anyway */
    fill_rect(0, 0, fb_width, fb_height, bg_color);
    if (grid != NULL)
        for (uint64_t i = 0; i < rows * columns; i++)
            grid[i] = sb_cell_make(' ', fg_color, bg_color);
    memset(kernel_rows, 0, sizeof kernel_rows);
    memset(kept_rows, 0, sizeof kept_rows);     /* (callers kept them first) */
    memset(secret_rows, 0, sizeof secret_rows); /* (kept flagged SB_LINE_SECRET) */
    if (had_pointer)
        pointer_draw();
}

void screen_clear(void)
{
    if (fb == NULL)
        return;
    settle();
    show_live();
    remember_window();
    if (win_top == 0 && win_bottom == rows && win_left == 0 && win_right == columns) {
        clear_everything();
    } else {
        for (uint64_t r = win_top; r < win_bottom; r++)
            clear_cells(r, win_left, win_right);
    }
    cursor_col = win_left;
    cursor_row = win_top;
}

void screen_set_color(uint32_t foreground)
{
    fg_color = foreground;
    default_fg = foreground;
}

void screen_set_background(uint32_t background)
{
    bg_color = background;
    default_bg = background;
}

bool screen_set_text_window(uint64_t top, uint64_t bottom, uint64_t left, uint64_t right)
{
    if (fb == NULL || top >= bottom || bottom > rows || left >= right || right > columns)
        return false;
    settle();                           /* the old window's pixels first */
    show_live();
    win_top = top;
    win_bottom = bottom;
    win_left = left;
    win_right = right;
    cursor_row = top;
    cursor_col = left;
    saved_row = top;
    saved_col = left;
    return true;
}

void screen_use_whole_screen(void)
{
    if (fb == NULL)
        return;
    settle();
    show_live();
    win_top = 0;
    win_bottom = rows;
    win_left = 0;
    win_right = columns;
    /* The cursor stays where it is (inside the old window, so inside the
     * screen); the next line simply starts at the left edge. */
}

void screen_reset(void)
{
    if (fb == NULL)
        return;
    settle();
    show_live();
    remember_window();                  /* (e.g. the boot screen's log) */
    win_top = 0;
    win_bottom = rows;
    win_left = 0;
    win_right = columns;
    parse_state = TEXT;
    utf8_remaining = 0;
    fg_color = default_fg;
    bg_color = default_bg;
    parked_decoder = (struct decoder){ .state = TEXT, .fresh = true };
    clear_everything();
    cursor_col = 0;
    cursor_row = 0;
    saved_col = 0;
    saved_row = 0;
}

size_t screen_back_buffer_size(void)
{
    return fb == NULL ? 0 : fb_width * fb_height * 4;
}

bool screen_attach_back_buffer(void *memory, size_t size)
{
    if (fb == NULL || back != NULL || memory == NULL || size < screen_back_buffer_size())
        return false;
    /*
     * Copy what is on the screen now (the last slow read we'll ever do),
     * minus the mouse arrow: the back buffer holds the picture without it.
     */
    bool had_pointer = pointer_drawn;
    pointer_restore();
    uint32_t *copy = memory;
    for (uint64_t y = 0; y < fb_height; y++)
        memcpy(copy + y * fb_width, pixel_at(0, y), fb_width * 4);
    back = copy;
    if (had_pointer)
        pointer_draw();
    return true;
}

bool screen_console_detach(void)
{
    if (fb == NULL || back == NULL)
        return false;
    if (detached)
        return true;
    flush_stale();              /* the screen as it is, before the program's */
    pointer_restore();          /* the program draws its own pointer */
    view_offset = 0;            /* (the screen is the program's now) */
    detached = true;
    front = (uint8_t *)back;
    front_pitch = fb_width * 4;
    return true;
}

void screen_console_attach(void)
{
    if (fb == NULL || !detached)
        return;
    settle();                   /* into the back buffer, then all of it shown */
    detached = false;
    front = fb;
    front_pitch = fb_pitch;
    /* Everything printed while the program had the screen is in the back
     * buffer: show it, replacing the program's last picture. */
    for (uint64_t y = 0; y < fb_height; y++)
        memcpy(pixel_at(0, y), back_at(0, y), fb_width * 4);
    stale_top = UINT64_MAX;         /* all of it is current now */
    stale_bottom = 0;
    pointer_drawn = false;
    pointer_draw();
}

bool screen_console_detached(void)
{
    return detached;
}

uint64_t screen_pixel_rows_moved(void)
{
    return pixel_rows_moved;
}

bool screen_can_detach(void)
{
    return fb != NULL && back != NULL;
}

uint32_t *screen_framebuffer_row(uint64_t y)
{
    if (fb == NULL || y >= fb_height)
        return NULL;
    return (uint32_t *)(fb + y * fb_pitch);
}

uint64_t screen_window_columns(void) { return fb == NULL ? 0 : win_right - win_left; }
bool     screen_at_line_start(void)  { return fb == NULL || cursor_col == win_left; }
uint64_t screen_columns(void)        { return fb == NULL ? 0 : columns; }
uint64_t screen_rows(void)           { return fb == NULL ? 0 : rows; }
uint64_t screen_cell_width(void)     { return CHAR_W; }
uint64_t screen_cell_height(void)    { return CHAR_H; }

/* ----------------------------------------------------- drawing pictures -- */

/* Clip the rectangle (x, y, w, h) to the screen; false if nothing is left. */
static bool clip(int64_t *x, int64_t *y, int64_t *w, int64_t *h)
{
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > (int64_t)fb_width)  *w = (int64_t)fb_width - *x;
    if (*y + *h > (int64_t)fb_height) *h = (int64_t)fb_height - *y;
    return *w > 0 && *h > 0;
}

void screen_fill_rect(int64_t x, int64_t y, int64_t w, int64_t h, uint32_t color)
{
    if (fb == NULL || !clip(&x, &y, &w, &h))
        return;
    settle();                   /* a picture is drawn over current pixels */
    show_live();
    fill_rect((uint64_t)x, (uint64_t)y, (uint64_t)w, (uint64_t)h, color);
}

/* Mix two colours: weight 0 = all `a`, `total` = all `b`. */
static uint32_t blend(uint32_t a, uint32_t b, uint64_t weight, uint64_t total)
{
    if (total == 0)
        return a;
    uint32_t result = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        uint64_t ca = (a >> shift) & 0xFF, cb = (b >> shift) & 0xFF;
        uint64_t c = (ca * (total - weight) + cb * weight) / total;
        result |= (uint32_t)c << shift;
    }
    return result;
}

/* Next character of a UTF-8 string (advancing *s); '?' for broken bytes. */
static uint32_t next_utf8(const char **s)
{
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t c = *p++;
    unsigned more = 0;
    if (c >= 0x80) {
        if ((c & 0xE0) == 0xC0)      { c &= 0x1F; more = 1; }
        else if ((c & 0xF0) == 0xE0) { c &= 0x0F; more = 2; }
        else if ((c & 0xF8) == 0xF0) { c &= 0x07; more = 3; }
        else                         { *s = (const char *)p; return '?'; }
        while (more > 0 && (*p & 0xC0) == 0x80) {
            c = (c << 6) | (*p++ & 0x3F);
            more--;
        }
        if (more > 0)
            c = '?';                    /* cut short */
    }
    *s = (const char *)p;
    return c;
}

uint64_t screen_text_width(const char *text, unsigned scale)
{
    uint64_t n = 0;
    while (*text != '\0') {
        next_utf8(&text);
        n++;
    }
    return n * 8 * scale;
}

/*
 * Draw text at pixel (x, y) - its top-left corner - with the font scaled
 * up `scale` times. Only the letters' own pixels are drawn: whatever is
 * behind them stays (draw a background first with screen_fill_rect).
 * The style can add a vertical colour gradient, "scan lines" (the last
 * `gap` pixel rows of every font row left out) and a slant to the right.
 */
int64_t screen_draw_text(int64_t x, int64_t y, const char *text,
                         const struct screen_text_style *style)
{
    if (fb == NULL || style == NULL || style->scale == 0)
        return x;
    int64_t s = style->scale;
    int64_t height = 8 * s;
    unsigned gap = style->gap < style->scale ? style->gap : 0;
    uint32_t bottom = style->color_bottom != 0 ? style->color_bottom : style->color;
    settle();
    show_live();

    while (*text != '\0') {
        const uint8_t *glyph = glyph_for(next_utf8(&text));
        for (int64_t py = 0; py < height; py++) {
            int64_t gy = py / s;
            if ((uint64_t)(py % s) >= style->scale - gap)
                continue;                               /* a scan-line gap */
            int64_t sy = y + py;
            if (sy < 0 || sy >= (int64_t)fb_height)
                continue;
            uint32_t color = blend(style->color, bottom, (uint64_t)py, (uint64_t)height - 1);
            /* Slant: the top row moves right by `slant` pixels, the
             * bottom row not at all. */
            int64_t shift = (int64_t)style->slant * (height - 1 - py) / (height - 1 ? height - 1 : 1);
            uint32_t *row = pixel_at(0, (uint64_t)sy);
            uint32_t *back_row = back != NULL ? back_at(0, (uint64_t)sy) : NULL;
            uint8_t bits = glyph[gy];
            for (int gx = 0; gx < 8; gx++) {
                if (!((bits >> gx) & 1))
                    continue;
                int64_t sx = x + shift + gx * s;
                for (int64_t k = 0; k < s; k++, sx++) {
                    if (sx < 0 || sx >= (int64_t)fb_width)
                        continue;
                    row[sx] = color;
                    if (back_row != NULL)
                        back_row[sx] = color;
                }
            }
        }
        x += 8 * s;
    }
    return x;
}

/* ------------------------------------------------- escape sequences -- */

static uint32_t param(unsigned index, uint32_t fallback)
{
    if (index >= csi_count || csi_params[index] == 0)
        return fallback;
    return csi_params[index];
}

static void select_graphic_rendition(void)
{
    if (csi_count == 0) {
        fg_color = default_fg;
        bg_color = default_bg;
        return;
    }
    for (unsigned i = 0; i < csi_count && i < CSI_MAX_PARAMS; i++) {
        uint32_t p = csi_params[i];
        if (p == 0) {
            fg_color = default_fg;
            bg_color = default_bg;
        } else if (p >= 30 && p <= 37) {
            fg_color = ansi_colors[p - 30];
        } else if (p >= 90 && p <= 97) {
            fg_color = ansi_colors[p - 90 + 8];
        } else if (p == 39) {
            fg_color = default_fg;
        } else if (p >= 40 && p <= 47) {
            bg_color = ansi_colors[p - 40];
        } else if (p >= 100 && p <= 107) {
            bg_color = ansi_colors[p - 100 + 8];
        } else if (p == 49) {
            bg_color = default_bg;
        }
        /* Bold, underline etc.: not supported, ignored. */
    }
}

static void run_csi(char final)
{
    uint64_t n = param(0, 1);
    switch (final) {
    case 'A':
        cursor_row = cursor_row >= win_top + n ? cursor_row - n : win_top;
        break;
    case 'B':
        cursor_row = cursor_row + n < win_bottom ? cursor_row + n : win_bottom - 1;
        break;
    case 'C':
        cursor_col = cursor_col + n < win_right ? cursor_col + n : win_right - 1;
        break;
    case 'D':
        /* Unlike most terminals we wrap to the previous line: the shell's
         * line editor relies on it for lines longer than the screen. */
        while (n-- > 0) {
            if (cursor_col > win_left) {
                cursor_col--;
            } else if (cursor_row > win_top) {
                cursor_row--;
                cursor_col = win_right - 1;
            } else {
                break;
            }
        }
        break;
    case 'H':
    case 'f': {
        /* Counted from the window's corner (the whole screen normally). */
        uint64_t row = param(0, 1), col = param(1, 1);
        uint64_t height = win_bottom - win_top, width = win_right - win_left;
        cursor_row = win_top + (row <= height ? row - 1 : height - 1);
        cursor_col = win_left + (col <= width ? col - 1 : width - 1);
        break;
    }
    case 'K': {
        uint32_t mode = csi_count > 0 ? csi_params[0] : 0;
        if (mode == 0)
            clear_cells(cursor_row, cursor_col, win_right);
        else if (mode == 1)
            clear_cells(cursor_row, win_left, cursor_col + 1);
        else if (mode == 2)
            clear_cells(cursor_row, win_left, win_right);
        break;
    }
    case 'J': {
        uint32_t mode = csi_count > 0 ? csi_params[0] : 0;
        if (mode == 0) {
            clear_cells(cursor_row, cursor_col, win_right);
            for (uint64_t r = cursor_row + 1; r < win_bottom; r++)
                clear_cells(r, win_left, win_right);
        } else if (mode == 2 || mode == 3) {
            for (uint64_t r = win_top; r < win_bottom; r++)
                clear_cells(r, win_left, win_right);
            /* As xterm: forget the history too - but a program forgets
             * only its own lines, never the kernel's (the top, KERNEL
             * MESSAGES SURVIVE; the loop above has just kept the ones
             * on the screen). */
            if (mode == 3 && text_source == SCREEN_TEXT_PROGRAM)
                scrollback_keep_flagged(&history, SB_LINE_KERNEL);
            else if (mode == 3)
                scrollback_clear(&history);
        }
        break;
    }
    case 's':
        saved_col = cursor_col;
        saved_row = cursor_row;
        break;
    case 'u':
        cursor_col = saved_col >= win_left && saved_col < win_right ? saved_col : win_left;
        cursor_row = saved_row >= win_top && saved_row < win_bottom ? saved_row : win_top;
        break;
    case 'm':
        select_graphic_rendition();
        break;
    default:
        break;                          /* unknown: swallowed */
    }
}

/* --------------------------------------------------------- characters -- */

static void new_line(void)
{
    cursor_col = win_left;
    cursor_row++;
    if (cursor_row >= win_bottom)
        scroll();
}

static void put_codepoint(uint32_t c)
{
    switch (c) {
    case '\n':
        new_line();
        return;
    case '\r':
        cursor_col = win_left;
        return;
    case '\t':
        do {
            draw_char(' ', cursor_col, cursor_row);
            cursor_col++;
        } while ((cursor_col - win_left) % 8 != 0 && cursor_col < win_right);
        if (cursor_col >= win_right)
            new_line();
        return;
    case '\b':                          /* step back and erase */
        if (cursor_col > win_left) {
            cursor_col--;
        } else if (cursor_row > win_top) {
            cursor_row--;
            cursor_col = win_right - 1;
        }
        draw_char(' ', cursor_col, cursor_row);
        return;
    case '\f':
        screen_clear();
        return;
    default:
        break;
    }
    if (c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0))
        return;                         /* other control characters */

    draw_char(c, cursor_col, cursor_row);
    cursor_col++;
    if (cursor_col >= win_right)        /* line full: wrap around */
        new_line();
}

/* One byte of the stream: escape sequences, UTF-8, or plain ASCII. */
static void feed_byte(uint8_t byte)
{
    if (parse_state == ESCAPE) {
        if (byte == '[') {
            parse_state = CSI;
            csi_count = 0;
            memset(csi_params, 0, sizeof csi_params);
        } else {
            parse_state = TEXT;         /* ESC + something we don't know */
        }
        return;
    }
    if (parse_state == CSI) {
        if (byte >= '0' && byte <= '9') {
            if (csi_count == 0)
                csi_count = 1;
            uint32_t *p = &csi_params[(csi_count - 1) % CSI_MAX_PARAMS];
            if (*p < 10000)             /* no overflow from silly numbers */
                *p = *p * 10 + (byte - '0');
        } else if (byte == ';') {
            if (csi_count == 0)
                csi_count = 1;          /* ";5" = an empty first parameter */
            if (csi_count < CSI_MAX_PARAMS)
                csi_count++;
        } else if (byte == '?' || byte == '>' || byte == ' ') {
            /* Private-mode markers: accepted and ignored. */
        } else if (byte >= 0x40 && byte <= 0x7E) {
            parse_state = TEXT;
            run_csi((char)byte);
        } else {
            parse_state = TEXT;         /* malformed: drop it */
        }
        return;
    }

    /* UTF-8: 0xxxxxxx = ASCII; 110xxxxx / 1110xxxx / 11110xxx start a
     * character of 2 / 3 / 4 bytes; 10xxxxxx continues one. */
    if (utf8_remaining > 0) {
        if ((byte & 0xC0) == 0x80) {
            utf8_codepoint = (utf8_codepoint << 6) | (byte & 0x3F);
            if (--utf8_remaining == 0)
                put_codepoint(utf8_codepoint);
            return;
        }
        utf8_remaining = 0;             /* cut short: show the damage */
        put_codepoint('?');
    }
    if (byte == 0x1B) {
        parse_state = ESCAPE;
    } else if (byte < 0x80) {
        put_codepoint(byte);
    } else if ((byte & 0xE0) == 0xC0) {
        utf8_codepoint = byte & 0x1F;
        utf8_remaining = 1;
    } else if ((byte & 0xF0) == 0xE0) {
        utf8_codepoint = byte & 0x0F;
        utf8_remaining = 2;
    } else if ((byte & 0xF8) == 0xF0) {
        utf8_codepoint = byte & 0x07;
        utf8_remaining = 3;
    } else {
        put_codepoint('?');             /* a stray continuation byte */
    }
}

void screen_set_quiet(bool on)
{
    quiet = on;
}

/* KERNEL MESSAGES SURVIVE (the top): swap the decoders. */
void screen_text_source(enum screen_text_source source)
{
    if (source != SCREEN_TEXT_KERNEL && source != SCREEN_TEXT_PROGRAM)
        source = SCREEN_TEXT_KERNEL;    /* (internal callers only: fail safe) */
    if (source == text_source)
        return;
    struct decoder drawing = {
        .state = parse_state, .count = csi_count, .codepoint = utf8_codepoint,
        .remaining = utf8_remaining, .fg = fg_color, .bg = bg_color, .fresh = false,
    };
    memcpy(drawing.params, csi_params, sizeof csi_params);
    struct decoder next = parked_decoder;
    parked_decoder = drawing;
    text_source = source;
    if (next.fresh) {
        next = (struct decoder){ .state = TEXT, .fg = default_fg, .bg = default_bg };
    }
    parse_state = next.state;
    csi_count = next.count;
    memcpy(csi_params, next.params, sizeof csi_params);
    utf8_codepoint = next.codepoint;
    utf8_remaining = next.remaining;
    fg_color = next.fg;
    bg_color = next.bg;
}

enum screen_text_source screen_text_source_now(void)
{
    return text_source;
}

void screen_putc(char c)
{
    if (fb == NULL || quiet)
        return;                     /* no screen (yet), or quiet: ignore */

    /* The arrow must not be drawn over (or scrolled). If nobody called
     * screen_update_begin (panic output), hide it for this character. */
    bool own_update = hide_depth == 0;
    if (own_update)
        screen_update_begin();
    show_live();                    /* scrolled back: new text, back down */
    draw_cursor(false);             /* erase cursor at the old position */
    feed_byte((uint8_t)c);
    draw_cursor(true);              /* draw cursor at the new position */
    if (own_update)
        screen_update_end();
}

uint64_t screen_width(void)  { return fb_width; }
uint64_t screen_height(void) { return fb_height; }

#ifdef KOVALEN_HOST_FUZZ
/*
 * The host fuzzer (tools/fuzz/drivers/fuzz_screen.c) gives every input a
 * new framebuffer: everything here goes back to how it was at boot.
 * Never in the kernel: a screen is set up once there.
 */
void screen_fuzz_forget(void)
{
    fb = front = NULL;
    back = NULL;
    grid = NULL;
    memset(&history, 0, sizeof history);
    fb_width = fb_height = fb_pitch = front_pitch = 0;
    detached = quiet = false;
    view_offset = 0;
    lag = 0;
    memset(dirty, 0, sizeof dirty);
    cursor_owed = false;
    stale_top = UINT64_MAX;
    stale_bottom = 0;
    pointer_enabled = pointer_drawn = false;
    hide_depth = 0;
    parse_state = TEXT;
    csi_count = 0;
    utf8_remaining = 0;
    text_source = SCREEN_TEXT_KERNEL;
    parked_decoder = (struct decoder){ .state = TEXT, .fresh = true };
    memset(kernel_rows, 0, sizeof kernel_rows);
    memset(kept_rows, 0, sizeof kept_rows);
    memset(secret_rows, 0, sizeof secret_rows);
    secret_text = secret_unmarked = false;
    fg_color = default_fg = COLOR_GRAY;
    bg_color = default_bg = COLOR_BLUE;
    cursor_col = cursor_row = saved_col = saved_row = 0;
}
#endif
