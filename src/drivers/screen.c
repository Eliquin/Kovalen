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
 *   ESC [ s / u             save / restore the cursor position
 *   ESC [ n ; ... m         colours: 0 reset, 30-37 and 90-97 text,
 *                           40-47 and 100-107 background, 39/49 default
 * Unknown sequences are swallowed, so they never show as garbage.
 *
 * THE MOUSE POINTER
 * Stage 6 draws an arrow where the mouse is. Before drawing it we save the
 * pixels under it, and put them back when it moves. Text output must not
 * draw "through" the arrow (or scroll it up the screen), so kprintf hides
 * it while it prints: screen_update_begin() / screen_update_end().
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
static uint64_t  saved_col, saved_row;
static uint32_t  default_fg = COLOR_GRAY;
static uint32_t  fg_color = COLOR_GRAY;
static uint32_t  bg_color = COLOR_BLUE;

/* The byte-stream decoder: escape sequences and UTF-8. */
enum parse_state { TEXT, ESCAPE, CSI };
#define CSI_MAX_PARAMS 8
static enum parse_state parse_state = TEXT;
static uint32_t csi_params[CSI_MAX_PARAMS];
static unsigned csi_count;              /* parameters started so far     */
static uint32_t utf8_codepoint;
static unsigned utf8_remaining;         /* continuation bytes still due  */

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
    return (uint32_t *)(fb + y * fb_pitch + x * 4);
}

/* Fill a rectangle with one colour. */
static void fill_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint32_t color)
{
    for (uint64_t row = y; row < y + h; row++) {
        uint32_t *p = pixel_at(x, row);
        for (uint64_t col = 0; col < w; col++)
            p[col] = color;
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

/* Draw one character into text cell (col, row): every pixel of the cell
 * is written exactly once, foreground or background. */
static void draw_char(uint32_t c, uint64_t col, uint64_t row)
{
    const uint8_t *glyph = glyph_for(c);
    uint64_t px = col * CHAR_W;
    uint64_t py = row * CHAR_H;

    for (int gy = 0; gy < 8; gy++) {
        uint8_t bits = glyph[gy];
        for (int sy = 0; sy < SCALE; sy++) {
            uint32_t *p = pixel_at(px, py + (uint64_t)(gy * SCALE + sy));
            for (int gx = 0; gx < 8; gx++) {
                uint32_t color = (bits >> gx) & 1 ? fg_color : bg_color;
                for (int sx = 0; sx < SCALE; sx++)
                    *p++ = color;
            }
        }
    }
    /* The line spacing below the glyph. */
    fill_rect(px, py + 8 * SCALE, CHAR_W, CHAR_H - 8 * SCALE, bg_color);
}

/* Blank text cells [from, to) of one row. */
static void clear_cells(uint64_t row, uint64_t from, uint64_t to)
{
    if (from < to)
        fill_rect(from * CHAR_W, row * CHAR_H, (to - from) * CHAR_W, CHAR_H, bg_color);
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

/* Draw a thin bar under the cell where the next character will go. */
static void draw_cursor(uint32_t color)
{
    fill_rect(cursor_col * CHAR_W, cursor_row * CHAR_H + CHAR_H - 3, CHAR_W, 2, color);
}

/* ----------------------------------------------------------- pointer -- */

static void pointer_restore(void)
{
    if (!pointer_drawn)
        return;
    for (int y = 0; y < POINTER_H; y++) {
        int64_t sy = pointer_y + y;
        if (sy < 0 || (uint64_t)sy >= fb_height)
            continue;
        for (int x = 0; x < POINTER_W; x++) {
            int64_t sx = pointer_x + x;
            if (sx >= 0 && (uint64_t)sx < fb_width && pointer_shape[y][x] != '.')
                *pixel_at((uint64_t)sx, (uint64_t)sy) = under_pointer[y][x];
        }
    }
    pointer_drawn = false;
}

static void pointer_draw(void)
{
    if (pointer_drawn || !pointer_enabled || hide_depth > 0)
        return;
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
            under_pointer[y][x] = *p;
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
    if (fb != NULL && hide_depth > 0 && --hide_depth == 0)
        pointer_draw();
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
    bool had_pointer = pointer_drawn;
    pointer_drawn = false;      /* the pixels under it are gone anyway */
    fill_rect(0, 0, fb_width, fb_height, bg_color);
    cursor_col = 0;
    cursor_row = 0;
    if (had_pointer)
        pointer_draw();
}

void screen_set_color(uint32_t foreground)
{
    fg_color = foreground;
    default_fg = foreground;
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
        bg_color = COLOR_BLUE;
        return;
    }
    for (unsigned i = 0; i < csi_count && i < CSI_MAX_PARAMS; i++) {
        uint32_t p = csi_params[i];
        if (p == 0) {
            fg_color = default_fg;
            bg_color = COLOR_BLUE;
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
            bg_color = COLOR_BLUE;
        }
        /* Bold, underline etc.: not supported, ignored. */
    }
}

static void run_csi(char final)
{
    uint64_t n = param(0, 1);
    switch (final) {
    case 'A':
        cursor_row = cursor_row > n ? cursor_row - n : 0;
        break;
    case 'B':
        cursor_row = cursor_row + n < rows ? cursor_row + n : rows - 1;
        break;
    case 'C':
        cursor_col = cursor_col + n < columns ? cursor_col + n : columns - 1;
        break;
    case 'D':
        /* Unlike most terminals we wrap to the previous line: the shell's
         * line editor relies on it for lines longer than the screen. */
        while (n-- > 0) {
            if (cursor_col > 0) {
                cursor_col--;
            } else if (cursor_row > 0) {
                cursor_row--;
                cursor_col = columns - 1;
            } else {
                break;
            }
        }
        break;
    case 'H':
    case 'f': {
        uint64_t row = param(0, 1), col = param(1, 1);
        cursor_row = row <= rows ? row - 1 : rows - 1;
        cursor_col = col <= columns ? col - 1 : columns - 1;
        break;
    }
    case 'K': {
        uint32_t mode = csi_count > 0 ? csi_params[0] : 0;
        if (mode == 0)
            clear_cells(cursor_row, cursor_col, columns);
        else if (mode == 1)
            clear_cells(cursor_row, 0, cursor_col + 1);
        else if (mode == 2)
            clear_cells(cursor_row, 0, columns);
        break;
    }
    case 'J': {
        uint32_t mode = csi_count > 0 ? csi_params[0] : 0;
        if (mode == 0) {
            clear_cells(cursor_row, cursor_col, columns);
            for (uint64_t r = cursor_row + 1; r < rows; r++)
                clear_cells(r, 0, columns);
        } else if (mode == 2 || mode == 3) {
            for (uint64_t r = 0; r < rows; r++)
                clear_cells(r, 0, columns);
        }
        break;
    }
    case 's':
        saved_col = cursor_col;
        saved_row = cursor_row;
        break;
    case 'u':
        cursor_col = saved_col < columns ? saved_col : columns - 1;
        cursor_row = saved_row < rows ? saved_row : rows - 1;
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
    cursor_col = 0;
    cursor_row++;
    if (cursor_row >= rows)
        scroll();
}

static void put_codepoint(uint32_t c)
{
    switch (c) {
    case '\n':
        new_line();
        return;
    case '\r':
        cursor_col = 0;
        return;
    case '\t':
        do {
            draw_char(' ', cursor_col, cursor_row);
            cursor_col++;
        } while (cursor_col % 8 != 0 && cursor_col < columns);
        if (cursor_col >= columns)
            new_line();
        return;
    case '\b':                          /* step back and erase */
        if (cursor_col > 0) {
            cursor_col--;
        } else if (cursor_row > 0) {
            cursor_row--;
            cursor_col = columns - 1;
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
    if (cursor_col >= columns)          /* line full: wrap around */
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

void screen_putc(char c)
{
    if (fb == NULL)
        return;                     /* no screen (yet): silently ignore */

    /* The arrow must not be drawn over (or scrolled). If nobody called
     * screen_update_begin (panic output), hide it for this character. */
    bool own_update = hide_depth == 0;
    if (own_update)
        screen_update_begin();
    draw_cursor(bg_color);          /* erase cursor at the old position */
    feed_byte((uint8_t)c);
    draw_cursor(fg_color);          /* draw cursor at the new position */
    if (own_update)
        screen_update_end();
}

uint64_t screen_width(void)  { return fb_width; }
uint64_t screen_height(void) { return fb_height; }
