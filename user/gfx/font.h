/*
 * font.h - smooth proportional text.
 *
 * The fonts are pictures made ahead of time (tools/make_font.py draws
 * them with FreeType) and kept in one font file on the boot image,
 * /res/fonts/fonts.kfp, which the library maps the first time a program
 * asks for a font and shares between programs (gfx/fontpack.h: the
 * format and its checks; gfx/fonts.c: loading, and the two small fonts
 * compiled in for when the file can't be used). Each character
 * ("glyph") is a small COVERAGE MASK - how much of each pixel the letter
 * covers, 16 levels - drawn in any colour, so letters have soft,
 * anti-aliased edges. Each glyph has its own width ("advance"), so an
 * 'i' takes less room than an 'm': a PROPORTIONAL font. The Mono font is
 * the exception, every character as wide as the next, for terminals.
 *
 * Fonts available (gfx_font_get picks the nearest size):
 *   GFX_FONT_SANS       Inter Regular,      11 13 16 20 28 pixels
 *   GFX_FONT_SANS_BOLD  Inter SemiBold,        13 16 20 28 pixels
 *   GFX_FONT_MONO       JetBrains Mono,     14 16 pixels (with box drawing)
 *                       and, with gfx_font_exact only, 12 20 24 (Notepad's zoom)
 *   GFX_FONT_DISPLAY    Inter Display Regular, 120 pixels: the digits, ':'
 *                       and a space only - a clock, in its own file
 *                       /res/fonts/display.kfp (fontpack.h says why).
 *                       Without it, Sans Bold 28 is given: a caller that
 *                       wants it big checks font->size. The same file has
 *                       the lock and welcome screens' faces, reached only
 *                       by exact size (gfx_font_find): Inter Display Light
 *                       180 and 112 (digits and ':'), Inter Display Medium
 *                       168 and 80 (the capitals A-Z).
 * Both are free fonts: Inter under the SIL Open Font License 1.1, JetBrains
 * Mono under the Apache License 2.0 (see fonts/LICENSE-*.txt).
 *
 * TEXT is UTF-8, the encoding everything in Kovalen uses: ASCII characters
 * are one byte, others 2-4 bytes. Broken UTF-8 never breaks drawing: a bad
 * byte is shown as a replacement character. Characters a font doesn't
 * have are drawn as '?'.
 *
 * POSITIONS: text is placed by the TOP-LEFT of its line box. A line is
 * font->line_height pixels tall; the letters' baseline is font->ascent
 * pixels down from the top. So text drawn at y and the next line at
 * y + line_height never touch.
 *
 * A font pointer stays good for the whole life of the program.
 */
#ifndef GFX_FONT_H
#define GFX_FONT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "gfx/gfx.h"

/* Marks "no glyph" in a font's latin1 table. */
#define NONE 0xFFFF

struct gfx_glyph {
    uint32_t codepoint;     /* the Unicode character                          */
    uint16_t advance;       /* pen movement after it, in 1/16 pixels          */
    int8_t   left;          /* bitmap's left edge, pixels right of the pen    */
    int8_t   top;           /* bitmap's top edge, pixels below the line's top
                             * (a font with wide_top: gfx_glyph_top)          */
    uint8_t  width, height; /* bitmap size in pixels (0 for a space)          */
    /* 2 bytes here: 0, or in a font with wide_top the glyph's top as an
     * int16 (fontpack.h, GFX_FONT_PACK_WIDE_TOP). Not a named field, so
     * the many { cp, advance, left, top, w, h, offset } tables compiled
     * into programs stay as they are. */
    uint32_t offset;        /* where its bitmap starts in font->bitmaps       */
};

struct gfx_font {
    const char *family;     /* "Sans", "Sans Bold", "Mono"                    */
    int16_t size;           /* nominal size in pixels                         */
    int16_t ascent;         /* top of line to baseline                        */
    int16_t descent;        /* baseline to bottom of line                     */
    int16_t line_height;    /* ascent + descent                               */
    bool monospace;
    uint16_t glyph_count;
    const struct gfx_glyph *glyphs;     /* sorted by code point               */
    const uint16_t *latin1;             /* U+0000-00FF -> glyph index, NONE   */
    const uint8_t *bitmaps;             /* 4 bits a pixel, high nibble first  */
    size_t bitmaps_size;
    uint16_t fallback;                  /* glyph index of '?'                 */
    bool wide_top;                      /* tops are int16 (gfx_glyph_top)     */
};

/* Where a glyph's bitmap starts below the top of the line. A font of very
 * large type (a glyph whose top doesn't fit `top`'s byte, about 125 pixels
 * and more) keeps every top as 16 bits in the record's spare bytes. */
static inline int32_t gfx_glyph_top(const struct gfx_font *font, const struct gfx_glyph *g)
{
    if (!font->wide_top)
        return g->top;
    const uint8_t *b = (const uint8_t *)g + 10;     /* the record's bytes 10-11 */
    return (int16_t)(uint16_t)(b[0] | (uint16_t)b[1] << 8);
}

enum gfx_font_style {
    GFX_FONT_SANS,
    GFX_FONT_SANS_BOLD,
    GFX_FONT_MONO,
    GFX_FONT_DISPLAY,
};

/* The font of that style closest to `size` pixels (never NULL). The
 * first call loads the font file (gfx/fonts.c); if it can't be used,
 * every size is a built-in font. */
const struct gfx_font *gfx_font_get(enum gfx_font_style style, int32_t size);

/* That exact size if the font file has it (Mono 12, 20, 24 are only
 * reached this way), else what gfx_font_get gives (never NULL). */
const struct gfx_font *gfx_font_exact(enum gfx_font_style style, int32_t size);

/* That exact size from the font files, or NULL: no fallback, no nearest
 * size. For faces that hold only some characters (the Display faces: a
 * clock's digits, the day's capitals), where a near size could be a face
 * without the characters asked for; the caller checks gfx_font_has and
 * chooses its own fallback (owner, 31 December 2026: the lock screen). */
const struct gfx_font *gfx_font_find(enum gfx_font_style style, int32_t size);

/* The glyph for a character, or the font's '?' if it has none. */
const struct gfx_glyph *gfx_font_glyph(const struct gfx_font *font, uint32_t codepoint);

/* True if the font has its own glyph for the character. */
bool gfx_font_has(const struct gfx_font *font, uint32_t codepoint);

/*
 * Read one character from UTF-8 text at *p (not past `end`) and move *p
 * past it. Invalid or cut-off sequences give U+FFFD and skip one byte, so
 * the loop `while (p < end) c = gfx_utf8_next(&p, end);` always ends.
 */
uint32_t gfx_utf8_next(const char **p, const char *end);

/* Write a character as UTF-8 into out[4]; returns its length (0 = invalid). */
size_t gfx_utf8_encode(uint32_t codepoint, char out[4]);

/*
 * Text from outside (a Wi-Fi network's name, a message from another
 * program) made safe to show and to quote: `in` (up to `length` bytes or
 * its '\0') copied into out[size] ('\0'-ended, never cut inside a
 * character), with every character that could hide or reorder what a
 * person reads replaced by U+FFFD: invalid UTF-8, control characters
 * (C0, DEL, C1), the bidirectional controls (U+061C, U+200E-200F,
 * U+202A-202E, U+2066-2069) and the zero-width and invisible ones
 * (U+200B-200D, U+2060-2064, U+FEFF). Returns how many were replaced.
 * (K777: the login screen's network name; K778: more callers.)
 */
size_t gfx_text_safe(const char *in, size_t length, char *out, size_t size);

/* Room for gfx_text_safe's result of `bytes` input bytes, never cut:
 * each byte becomes at most 3 (a bad one, U+FFFD), plus the '\0'. */
#define GFX_TEXT_SAFE_SIZE(bytes) (3 * (bytes) + 1)

/* True for a character gfx_text_safe replaces (controls, bidirectional
 * and invisible ones); for code that escapes them instead (kui's
 * meaning tree, K778). */
bool gfx_text_hides(uint32_t codepoint);

/* ---------------------------------------------------------- measuring -- */

/* Width in pixels of text on one line ('\n' and other controls take no
 * room; a tab is 4 spaces). The _n forms take a length instead of a NUL. */
int32_t gfx_text_width(const struct gfx_font *font, const char *text);
int32_t gfx_text_width_n(const struct gfx_font *font, const char *text, size_t length);

/* How many bytes of text fit in max_width pixels (whole characters only). */
size_t gfx_text_fit(const struct gfx_font *font, const char *text, size_t length,
                    int32_t max_width);

/* The character boundary (a byte offset into text, 0..length) whose
 * distance from the line's start, gfx_text_width_n(text, offset), is
 * nearest x pixels; on a tie the earlier one. One walk over the text, so a
 * click in a long line costs O(length), not O(length^2) (audit 15). */
size_t gfx_text_nearest(const struct gfx_font *font, const char *text, size_t length,
                        int32_t x);

/*
 * Word wrapping: how many bytes of text go on the first line when lines
 * are at most max_width pixels. Breaks after spaces and hyphens and at
 * '\n'; a word longer than a line is split. *next is set to where the next
 * line starts (spaces at the break are skipped). Always >= 1 character of
 * progress, so a wrapping loop ends.
 */
size_t gfx_text_line(const struct gfx_font *font, const char *text, size_t length,
                     int32_t max_width, size_t *next);

/* ------------------------------------------------------------ drawing -- */

/* Draw one line of text with its line box's top-left at (x, y); returns
 * the x where the next character would go. Clipped like everything else. */
int32_t gfx_draw_text(struct gfx_surface *s, const struct gfx_font *font, int32_t x,
                      int32_t y, const char *text, uint32_t color);
int32_t gfx_draw_text_n(struct gfx_surface *s, const struct gfx_font *font, int32_t x,
                        int32_t y, const char *text, size_t length, uint32_t color);

/* Like gfx_draw_text, but if it's wider than max_width it is cut and ends
 * with "…" - for file names in a narrow column. */
void gfx_draw_text_fit(struct gfx_surface *s, const struct gfx_font *font, int32_t x,
                       int32_t y, const char *text, int32_t max_width, uint32_t color);

/* Text placement inside a box. */
enum gfx_align { GFX_ALIGN_LEFT, GFX_ALIGN_CENTER, GFX_ALIGN_RIGHT };

/* One line in box r: aligned horizontally, centred vertically, cut with
 * "…" if too wide. For buttons, labels, title bars. */
void gfx_draw_text_in(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                      const char *text, enum gfx_align align, uint32_t color);
/* The _n forms of these three take a length instead of a NUL, so a caller
 * that measures text_len bytes draws the same bytes (kui, audit 15). */
void gfx_draw_text_in_n(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                        const char *text, size_t length, enum gfx_align align, uint32_t color);

/* A paragraph wrapped to box r's width, from its top; lines below the box
 * are not drawn. Returns the height the whole text needs (also the part
 * that didn't fit), so a caller can size the box. */
int32_t gfx_draw_text_wrapped(struct gfx_surface *s, const struct gfx_font *font,
                              struct gfx_rect r, const char *text, enum gfx_align align,
                              uint32_t color);
int32_t gfx_draw_text_wrapped_n(struct gfx_surface *s, const struct gfx_font *font,
                                struct gfx_rect r, const char *text, size_t length,
                                enum gfx_align align, uint32_t color);

/* The height gfx_draw_text_wrapped would need, without drawing. */
int32_t gfx_text_wrapped_height(const struct gfx_font *font, const char *text, int32_t width);
int32_t gfx_text_wrapped_height_n(const struct gfx_font *font, const char *text, size_t length,
                                  int32_t width);

#endif
