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
 * PERFORMANCE NOTE
 * Reading from framebuffer memory is very slow (it is not cached), and
 * scroll() reads the whole screen. Stage 7 fixes this with a "back buffer"
 * in normal RAM. For a text console it's fast enough.
 *
 * LOCKING
 * These functions don't lock anything themselves: they are only called by
 * kprintf (which holds the console lock) and by panic (which has stopped
 * everything else). Use kprintf, not these, from other code.
 *
 * HOW WE DRAW TEXT
 * We split the screen into a grid of character cells. Each character from
 * font.c is 8x8 pixels; we draw it SCALE times bigger so it is easy to read.
 */
#include <stdint.h>
#include <stddef.h>
#include "drivers/screen.h"
#include "lib/font.h"
#include "lib/string.h"

#define SCALE       2                 /* draw each font pixel as 2x2        */
#define CHAR_W      (8 * SCALE)       /* width of one character cell        */
#define CHAR_H      (8 * SCALE + 2)   /* height, plus 2 pixels line spacing */

/* Everything we know about the screen. "static" = private to this file. */
static uint8_t  *fb;          /* start of framebuffer memory               */
static uint64_t  fb_width;    /* in pixels                                  */
static uint64_t  fb_height;   /* in pixels                                  */
static uint64_t  fb_pitch;    /* bytes per row                              */

static uint64_t  columns, rows;       /* size of the text grid              */
static uint64_t  cursor_col, cursor_row;
static uint32_t  fg_color = COLOR_GRAY;
static uint32_t  bg_color = COLOR_BLUE;

/* Colour one pixel. */
static void put_pixel(uint64_t x, uint64_t y, uint32_t color)
{
    uint32_t *pixel = (uint32_t *)(fb + y * fb_pitch + x * 4);
    *pixel = color;
}

/* Fill a rectangle with one colour. */
static void fill_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint32_t color)
{
    for (uint64_t row = y; row < y + h; row++)
        for (uint64_t col = x; col < x + w; col++)
            put_pixel(col, row, color);
}

/* Draw one character into text cell (col, row). */
static void draw_char(char c, uint64_t col, uint64_t row)
{
    uint64_t px = col * CHAR_W;   /* top-left pixel of the cell */
    uint64_t py = row * CHAR_H;

    /* Clear the cell first, so we can draw over an old character. */
    fill_rect(px, py, CHAR_W, CHAR_H, bg_color);

    /* Only ASCII 0-127 exists in our font; other bytes show as '?'. */
    uint8_t index = (uint8_t)c < 128 ? (uint8_t)c : '?';
    const uint8_t *glyph = font8x8[index];

    for (int y = 0; y < 8; y++) {          /* 8 rows in the glyph          */
        uint8_t bits = glyph[y];
        for (int x = 0; x < 8; x++) {      /* 8 pixels in each row         */
            if (bits & (1 << x)) {         /* bit set = draw this pixel    */
                fill_rect(px + x * SCALE, py + y * SCALE, SCALE, SCALE, fg_color);
            }
        }
    }
}

/*
 * The cursor reached the bottom: move everything up by one text line.
 * We copy every pixel row up by CHAR_H rows, then clear the last line.
 */
static void scroll(void)
{
    uint64_t line_bytes = CHAR_H * fb_pitch;
    memmove(fb, fb + line_bytes, (rows - 1) * line_bytes);
    fill_rect(0, (rows - 1) * CHAR_H, fb_width, CHAR_H, bg_color);
    cursor_row = rows - 1;
}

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
    columns = width / CHAR_W;
    rows = height / CHAR_H;
    fb = address;               /* set last: from now on, drawing is on */
    screen_clear();
    return true;
}

void screen_clear(void)
{
    if (fb == NULL)
        return;
    fill_rect(0, 0, fb_width, fb_height, bg_color);
    cursor_col = 0;
    cursor_row = 0;
}

void screen_set_color(uint32_t foreground)
{
    fg_color = foreground;
}

/* Draw a solid block where the next character will go (our "cursor"). */
static void draw_cursor(uint32_t color)
{
    fill_rect(cursor_col * CHAR_W, cursor_row * CHAR_H + CHAR_H - 3, CHAR_W, 2, color);
}

void screen_putc(char c)
{
    if (fb == NULL)
        return;                     /* no screen (yet): silently ignore */

    if (c == '\f') {               /* "form feed" = start a new page: clear */
        screen_clear();
        draw_cursor(fg_color);
        return;
    }

    draw_cursor(bg_color);          /* erase cursor at the old position */

    if (c == '\n') {                /* new line */
        cursor_col = 0;
        cursor_row++;
    } else if (c == '\b') {         /* backspace: step back and erase */
        if (cursor_col > 0) {
            cursor_col--;
        } else if (cursor_row > 0) {
            cursor_row--;
            cursor_col = columns - 1;
        }
        draw_char(' ', cursor_col, cursor_row);
    } else {                        /* a normal character */
        draw_char(c, cursor_col, cursor_row);
        cursor_col++;
        if (cursor_col >= columns) {    /* line full: wrap around */
            cursor_col = 0;
            cursor_row++;
        }
    }

    if (cursor_row >= rows)
        scroll();

    draw_cursor(fg_color);          /* draw cursor at the new position */
}

uint64_t screen_width(void)  { return fb_width; }
uint64_t screen_height(void) { return fb_height; }
