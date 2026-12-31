/*
 * screen.h - a simple text console drawn on the graphics framebuffer,
 * plus a few drawing functions for the boot screen.
 *
 * Like the console itself, these are called with the console lock held:
 * through kprintf/console_write, or console_draw() (lib/kprintf.h).
 */
#ifndef DRIVERS_SCREEN_H
#define DRIVERS_SCREEN_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Colours are 0xRRGGBB: red, green, blue, each 0x00-0xFF. */
#define COLOR_BLACK   0x000000
#define COLOR_WHITE   0xFFFFFF
#define COLOR_GRAY    0xAAAAAA
#define COLOR_GREEN   0x55FF55
#define COLOR_CYAN    0x55FFFF
#define COLOR_YELLOW  0xFFFF55
#define COLOR_RED     0xFF5555
#define COLOR_BLUE    0x1E2A44

/* Returns false (and draws nothing, ever) if the framebuffer is unusable. */
bool screen_init(void *address, uint64_t width, uint64_t height, uint64_t pitch);
void screen_clear(void);
/* Output one byte of UTF-8 text, which may contain control characters
 * and ANSI escape sequences (see screen.c for the list). */
void screen_putc(char c);
/* Quiet: text is not drawn (the serial port still gets it). For the
 * shutdown screen, which must stay as it is drawn. A panic undoes it. */
void screen_set_quiet(bool on);

/* Whose text screen_putc draws (screen.c, KERNEL MESSAGES SURVIVE, K1072):
 * the kernel's (the default) or a program's. Each has its own escape and
 * UTF-8 decoder and colours; a program's text or erase never wipes a row
 * of kernel text without keeping it in the scrollback first. Console lock
 * held (lib/kprintf.c sets it around a program's output). */
enum screen_text_source { SCREEN_TEXT_KERNEL = 0, SCREEN_TEXT_PROGRAM = 1 };
void screen_text_source(enum screen_text_source source);
enum screen_text_source screen_text_source_now(void);
void screen_set_color(uint32_t foreground);
/* The background for text (and for "reset" escape codes); used by text
 * drawn from now on. screen_reset() paints the whole screen with it. */
void screen_set_background(uint32_t background);

/* The text grid: its size, and the size of one character cell in pixels. */
uint64_t screen_columns(void);
uint64_t screen_rows(void);
uint64_t screen_cell_width(void);
uint64_t screen_cell_height(void);

/*
 * Narrow text output to rows [top, bottom) and columns [left, right) of
 * the grid: text wraps and scrolls inside, the rest of the screen is left
 * alone. The cursor moves to the window's top-left corner. False (and no
 * change) if the window doesn't fit on the screen.
 */
bool screen_set_text_window(uint64_t top, uint64_t bottom, uint64_t left, uint64_t right);
/* Let text use the whole screen again, leaving what is on it (for crash
 * reports during the boot screen). */
void screen_use_whole_screen(void);
/* Back to the whole screen: clear it, cursor home, default colours. */
void screen_reset(void);
/* The width of the text window in characters (0 without a screen). */
uint64_t screen_window_columns(void);
/* Is the cursor at the start of a line? */
bool screen_at_line_start(void);

/* Pictures, at any pixel position (clipped to the screen). */
struct screen_text_style {
    unsigned scale;          /* each font pixel becomes scale x scale        */
    uint32_t color;          /* colour at the top of the letters             */
    uint32_t color_bottom;   /* ... at the bottom (0 = same as color)        */
    unsigned gap;            /* pixel rows left out under each font row:     *
                              * "scan lines" (0 = solid letters)             */
    unsigned slant;          /* pixels the top leans right (0 = upright)     */
};
void     screen_fill_rect(int64_t x, int64_t y, int64_t w, int64_t h, uint32_t color);
/* Draw UTF-8 text with its top-left corner at (x, y); returns the x just
 * after it. Draws only the letters, not a background. */
int64_t  screen_draw_text(int64_t x, int64_t y, const char *text,
                          const struct screen_text_style *style);
uint64_t screen_text_width(const char *text, unsigned scale);

/* The mouse pointer: draw the arrow with its tip at pixel (x, y). It
 * stays hidden until the first call. */
void screen_pointer_set(int64_t x, int64_t y);

/* Bracket a batch of output: the pointer is hidden during it, so text
 * never draws over it and scrolling never moves it. May be nested. */
void screen_update_begin(void);
void screen_update_end(void);
/* Bring the screen up to date now, in the middle of an update (which
 * otherwise does it at its end): for tests that read the screen. */
void screen_flush(void);

/*
 * The back buffer (see screen.c): a copy of the screen in normal RAM that
 * makes scrolling fast. Give it `screen_back_buffer_size()` bytes, once,
 * holding the console lock (console_draw). False if not used.
 */
size_t screen_back_buffer_size(void);
bool   screen_attach_back_buffer(void *memory, size_t size);

/*
 * Scrollback (see screen.c): the text of lines that scrolled off the top.
 * Like the back buffer, it gets `screen_scrollback_size()` bytes once,
 * after the back buffer, holding the console lock. False if not used.
 */
size_t screen_scrollback_size(void);
bool   screen_attach_scrollback(void *memory, size_t size);
/* Can the console scroll back now (memory attached, not lent to a
 * program, not quiet)? Read without the lock by input/tty.c: a hint. */
bool   screen_scrollback_ready(void);
/* Show the history: `lines` further back (> 0) or forward (< 0), within
 * what there is; INT64_MAX = the oldest line, INT64_MIN = back to the
 * live screen. Console lock held. */
void   screen_scroll_view(int64_t lines);
/* How many lines back the screen shows (0 = the live screen). */
uint64_t screen_scrollback_offset(void);
/* The text window's height in lines (0 without a screen). */
uint64_t screen_window_rows(void);
/* For tests: the number of lines kept, and line `back` (1 = the newest),
 * screen_columns() cells long; NULL if there is none. */
struct sb_cell;
uint64_t screen_scrollback_count(void);
const struct sb_cell *screen_scrollback_line(uint64_t back);
/* SECRETS ARE FORGOTTEN (screen.c, K1220). While on, every row text is
 * drawn into is marked secret (lib/kprintf.c's console_write_screen_only
 * sets it around the text, under the console lock). screen_forget_secrets
 * blanks the secret rows still on the screen (cells and pixels) and
 * removes the secret lines from the scrollback, wiping their memory;
 * returns how many rows and lines it forgot. Console lock held. Called
 * after the recovery key is shown and at every logout. */
void     screen_text_secret(bool on);
uint64_t screen_forget_secrets(void);
/* For a panic: the live screen, and no scrollback from now on (nothing
 * more is recorded, the history is never read again); an update the
 * panic interrupted is ended, so everything printed shows at once. */
void   screen_scrollback_stop(void);

/*
 * Lending the screen to a program (proc/syscall_display.c; see screen.c).
 * Detaching makes the console draw into the back buffer only - it needs
 * one, so it fails without. Attaching copies the back buffer to the
 * screen. Both with the console lock held (console_draw), except during a
 * panic, which takes the screen back by force.
 */
bool screen_console_detach(void);
void screen_console_attach(void);
bool screen_console_detached(void);
/* Pixel rows moved by scrolling since boot (for the tests: a lent
 * console's scroll moves none, screen.c WHILE THE CONSOLE IS LENT). */
uint64_t screen_pixel_rows_moved(void);
/* True if the console can be detached at all (a screen and a back buffer). */
bool screen_can_detach(void);
/* The real framebuffer's row y (NULL if out of range): for the program
 * that owns the screen. Pixels are 0x00RRGGBB, 4 bytes each. */
uint32_t *screen_framebuffer_row(uint64_t y);

uint64_t screen_width(void);
uint64_t screen_height(void);

#ifdef KOVALEN_HOST_FUZZ
void screen_fuzz_forget(void);      /* tools/fuzz/drivers: a fresh screen */
#endif

#endif
