/*
 * font.c - finding glyphs, measuring and drawing text. See font.h.
 *
 * THE PEN
 * Text is laid out by moving an imaginary pen from left to right: each
 * glyph is drawn at the pen and then the pen moves by the glyph's advance.
 * Advances are fractional (Inter's 'e' at 13 px is 7.56 px wide), kept in
 * 1/16 pixels; only where a glyph is DRAWN is the position rounded to a
 * whole pixel. So a long line ends where it should, instead of drifting by
 * the sum of all the rounding errors.
 */
#include "gfx/font.h"
#include "gfx/pixel.h"

#define ELLIPSIS 0x2026                 /* … */
#define REPLACEMENT 0xFFFD              /* what broken UTF-8 turns into */

/* The glyph index for a character, or NONE. */
static uint32_t find_glyph(const struct gfx_font *font, uint32_t codepoint)
{
    if (codepoint < 256)
        return font->latin1[codepoint];
    /* Beyond Latin-1: binary search (glyphs are sorted by code point). */
    uint32_t lo = 0, hi = font->glyph_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t c = font->glyphs[mid].codepoint;
        if (c == codepoint)
            return mid;
        if (c < codepoint)
            lo = mid + 1;
        else
            hi = mid;
    }
    return NONE;
}

bool gfx_font_has(const struct gfx_font *font, uint32_t codepoint)
{
    return find_glyph(font, codepoint) != NONE;
}

const struct gfx_glyph *gfx_font_glyph(const struct gfx_font *font, uint32_t codepoint)
{
    uint32_t index = find_glyph(font, codepoint);
    if (index == NONE || index >= font->glyph_count)
        index = font->fallback;
    return &font->glyphs[index];
}

/* ------------------------------------------------------------- UTF-8 -- */

uint32_t gfx_utf8_next(const char **p, const char *end)
{
    const uint8_t *s = (const uint8_t *)*p;
    uint32_t c = s[0];
    if (c < 0x80) {
        *p += 1;
        return c;
    }
    /* The lead byte says how many continuation bytes (10xxxxxx) follow,
     * and the smallest value that may legally use that many: anything
     * smaller is an "overlong" encoding, a classic way to sneak characters
     * like '/' past filters, so it's rejected. */
    size_t extra;
    uint32_t minimum;
    if (c >= 0xC2 && c <= 0xDF) {
        extra = 1;
        minimum = 0x80;
        c &= 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        extra = 2;
        minimum = 0x800;
        c &= 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        extra = 3;
        minimum = 0x10000;
        c &= 0x07;
    } else {
        *p += 1;                    /* a stray continuation or invalid byte */
        return REPLACEMENT;
    }
    if ((size_t)(end - *p) <= extra) {
        *p += 1;                    /* cut off at the end of the text */
        return REPLACEMENT;
    }
    for (size_t i = 1; i <= extra; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            *p += 1;
            return REPLACEMENT;
        }
        c = c << 6 | (s[i] & 0x3F);
    }
    /* Too small (overlong), a UTF-16 surrogate half, or beyond Unicode. */
    if (c < minimum || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) {
        *p += 1;
        return REPLACEMENT;
    }
    *p += 1 + extra;
    return c;
}

size_t gfx_utf8_encode(uint32_t c, char out[4])
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if ((c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF)
        return 0;
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | c >> 12);
        out[1] = (char)(0x80 | (c >> 6 & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | c >> 18);
    out[1] = (char)(0x80 | (c >> 12 & 0x3F));
    out[2] = (char)(0x80 | (c >> 6 & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* Characters that change or hide what a person reads (gfx_text_safe). */
bool gfx_text_hides(uint32_t c)
{
    return c < 0x20 || (c >= 0x7F && c <= 0x9F) || c == 0x061C ||
           (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) ||
           (c >= 0x2060 && c <= 0x2064) || (c >= 0x2066 && c <= 0x2069) || c == 0xFEFF;
}

size_t gfx_text_safe(const char *in, size_t length, char *out, size_t size)
{
    if (size == 0)
        return 0;
    size_t n = 0;
    while (n < length && in[n] != '\0')
        n++;
    const char *p = in, *end = in + n;
    size_t used = 0, replaced = 0;
    while (p < end) {
        const char *was = p;
        uint32_t c = gfx_utf8_next(&p, end);
        /* U+FFFD itself, as written, is kept; one that stands for a bad
         * byte counts as replaced. */
        bool bad = (c == REPLACEMENT && !(p - was == 3 && (uint8_t)was[0] == 0xEF)) ||
                   gfx_text_hides(c);
        if (bad) {
            c = REPLACEMENT;
            replaced++;
        }
        char bytes[4];
        size_t len = gfx_utf8_encode(c, bytes);
        if (len == 0 || used + len >= size)
            break;
        for (size_t i = 0; i < len; i++)
            out[used++] = bytes[i];
    }
    out[used] = '\0';
    return replaced;
}

static size_t length_of(const char *text)
{
    size_t n = 0;
    while (text[n] != '\0')
        n++;
    return n;
}

/* --------------------------------------------------------- measuring -- */

/* Control characters: nothing is drawn and the pen doesn't move. */
static bool is_control(uint32_t c)
{
    return c < 0x20 || (c >= 0x7F && c < 0xA0);
}

/* How far the pen moves for a character, in 1/16 pixels. */
static int64_t advance_of(const struct gfx_font *font, uint32_t c)
{
    if (c == '\t')
        return 4 * (int64_t)gfx_font_glyph(font, ' ')->advance;
    if (is_control(c))
        return 0;
    return gfx_font_glyph(font, c)->advance;
}

/* 1/16 pixels -> pixels, rounded. */
static inline int32_t pen_pixels(int64_t pen)
{
    int64_t px = (pen + 8) >> 4;
    return px > INT32_MAX ? INT32_MAX : (int32_t)px;
}

int32_t gfx_text_width_n(const struct gfx_font *font, const char *text, size_t length)
{
    const char *p = text, *end = text + length;
    int64_t pen = 0;
    while (p < end)
        pen += advance_of(font, gfx_utf8_next(&p, end));
    return pen_pixels(pen);
}

int32_t gfx_text_width(const struct gfx_font *font, const char *text)
{
    return gfx_text_width_n(font, text, length_of(text));
}

size_t gfx_text_fit(const struct gfx_font *font, const char *text, size_t length,
                    int32_t max_width)
{
    const char *p = text, *end = text + length;
    int64_t pen = 0;
    while (p < end) {
        const char *start = p;
        pen += advance_of(font, gfx_utf8_next(&p, end));
        if (pen_pixels(pen) > max_width)
            return (size_t)(start - text);
    }
    return length;
}

size_t gfx_text_nearest(const struct gfx_font *font, const char *text, size_t length,
                        int32_t x)
{
    const char *p = text, *end = text + length;
    int64_t pen = 0;
    size_t best = 0;
    int64_t best_gap = x < 0 ? -(int64_t)x : x;
    while (p < end) {
        pen += advance_of(font, gfx_utf8_next(&p, end));
        int64_t gap = (int64_t)pen_pixels(pen) - x;
        if (gap >= 0 && gap >= best_gap)
            break;                      /* widths only grow: no nearer one */
        gap = gap < 0 ? -gap : gap;
        if (gap < best_gap) {
            best_gap = gap;
            best = (size_t)(p - text);
        }
    }
    return best;
}

/* Length of text[0..length) without the spaces and tabs at its end. */
static size_t trim_end(const char *text, size_t length)
{
    while (length > 0 && (text[length - 1] == ' ' || text[length - 1] == '\t'))
        length--;
    return length;
}

/* True for characters a line may break AFTER. */
static bool breaks_after(uint32_t c)
{
    return c == ' ' || c == '\t' || c == '-' || c == 0x2013 || c == 0x2014 || c == '/';
}

size_t gfx_text_line(const struct gfx_font *font, const char *text, size_t length,
                     int32_t max_width, size_t *next)
{
    const char *p = text, *end = text + length;
    int64_t pen = 0;
    size_t last_break = 0;              /* 0 = no break point seen yet */
    while (p < end) {
        const char *start = p;
        uint32_t c = gfx_utf8_next(&p, end);
        if (c == '\n') {
            *next = (size_t)(p - text);
            return trim_end(text, (size_t)(start - text));
        }
        pen += advance_of(font, c);
        /* Spaces may hang past the edge: they are trimmed anyway. */
        if (pen_pixels(pen) > max_width && c != ' ' && c != '\t') {
            /* Break at the last break point; with none (one long word),
             * split the word before this character - but always take at
             * least one character, or wrapping would never end. */
            size_t cut = last_break ? last_break
                                    : (start > text ? (size_t)(start - text)
                                                    : (size_t)(p - text));
            size_t n = cut;
            while (n < length && (text[n] == ' ' || text[n] == '\t'))
                n++;
            if (n < length && text[n] == '\n')
                n++;                    /* the break already ends the line */
            *next = n;
            return trim_end(text, cut);
        }
        if (breaks_after(c))
            last_break = (size_t)(p - text);
    }
    *next = length;
    return trim_end(text, length);
}

/* ----------------------------------------------------------- drawing -- */

/* Draw one glyph's coverage mask with its top-left at (x, y). */
static void draw_glyph(struct gfx_surface *s, const struct gfx_font *font,
                       const struct gfx_glyph *g, int32_t x, int32_t y, uint32_t value)
{
    if (g->width == 0 || g->height == 0)
        return;
    /* The bitmap must lie inside the font's data (it always should; a
     * broken font must still not make us read random memory). */
    size_t bytes = ((size_t)g->width * g->height + 1) / 2;
    if (g->offset > font->bitmaps_size || bytes > font->bitmaps_size - g->offset)
        return;
    struct gfx_rect area = gfx_rect_intersect(gfx_rect_make(x, y, g->width, g->height),
                                              s->clip);
    if (gfx_rect_empty(area))
        return;
    const uint8_t *bits = font->bitmaps + g->offset;
    bool opaque = (value >> 24) == 255;
    for (int32_t py = area.y; py < area.y + area.h; py++) {
        size_t index = (size_t)(py - y) * g->width + (size_t)(area.x - x);
        uint32_t *p = s->pixels + (size_t)py * (size_t)s->stride + (size_t)area.x;
        for (int32_t i = 0; i < area.w; i++, index++, p++) {
            uint32_t level = index & 1 ? bits[index >> 1] & 0x0F : bits[index >> 1] >> 4;
            if (level == 0)
                continue;
            if (level == 15 && opaque)
                *p = value;
            else
                *p = px_over_coverage(*p, value, level * 17);  /* 0-15 -> 0-255 */
        }
    }
}

int32_t gfx_draw_text_n(struct gfx_surface *s, const struct gfx_font *font, int32_t x,
                        int32_t y, const char *text, size_t length, uint32_t color)
{
    const char *p = text, *end = text + length;
    int64_t pen = 0;
    uint32_t value = px_premultiply(color);
    bool visible = s->pixels != NULL && !gfx_rect_empty(s->clip) && (value >> 24) != 0;
    /* Lines entirely above or below the clip need only measuring. */
    if (visible && ((int64_t)y + font->line_height + 64 < s->clip.y ||
                    (int64_t)y - 64 > (int64_t)s->clip.y + s->clip.h))
        visible = false;
    int64_t clip_right = (int64_t)s->clip.x + s->clip.w;
    while (p < end) {
        uint32_t c = gfx_utf8_next(&p, end);
        if (c == '\t' || is_control(c)) {
            pen += advance_of(font, c);
            continue;
        }
        const struct gfx_glyph *g = gfx_font_glyph(font, c);
        int64_t gx = (int64_t)x + pen_pixels(pen) + g->left;
        if (visible && gx < clip_right && gx + g->width > s->clip.x &&
            gx >= INT32_MIN && gx <= INT32_MAX)
            draw_glyph(s, font, g, (int32_t)gx, y + gfx_glyph_top(font, g), value);
        pen += g->advance;
    }
    int64_t right = (int64_t)x + pen_pixels(pen);
    return right > INT32_MAX ? INT32_MAX : (int32_t)right;
}

int32_t gfx_draw_text(struct gfx_surface *s, const struct gfx_font *font, int32_t x,
                      int32_t y, const char *text, uint32_t color)
{
    return gfx_draw_text_n(s, font, x, y, text, length_of(text), color);
}

/* Draw at most max_width pixels of text, ending with "…" if it's cut. */
static void draw_fit_n(struct gfx_surface *s, const struct gfx_font *font, int32_t x,
                       int32_t y, const char *text, size_t length, int32_t max_width,
                       uint32_t color)
{
    if (max_width <= 0)
        return;
    if (gfx_text_width_n(font, text, length) <= max_width) {
        gfx_draw_text_n(s, font, x, y, text, length, color);
        return;
    }
    /* "…" if the font has it, else three dots. */
    char ellipsis[4];
    size_t ellipsis_length = 3;
    if (gfx_font_has(font, ELLIPSIS))
        ellipsis_length = gfx_utf8_encode(ELLIPSIS, ellipsis);
    else
        ellipsis[0] = ellipsis[1] = ellipsis[2] = '.';
    int32_t ellipsis_width = gfx_text_width_n(font, ellipsis, ellipsis_length);
    if (ellipsis_width > max_width)
        return;                         /* not even "…" fits */
    size_t keep = trim_end(text, gfx_text_fit(font, text, length, max_width - ellipsis_width));
    int32_t end = gfx_draw_text_n(s, font, x, y, text, keep, color);
    gfx_draw_text_n(s, font, end, y, ellipsis, ellipsis_length, color);
}

void gfx_draw_text_fit(struct gfx_surface *s, const struct gfx_font *font, int32_t x,
                       int32_t y, const char *text, int32_t max_width, uint32_t color)
{
    draw_fit_n(s, font, x, y, text, length_of(text), max_width, color);
}

/* Draw a line of `length` bytes in r at row y with the given alignment. */
static void draw_aligned(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                         int32_t y, const char *text, size_t length, enum gfx_align align,
                         uint32_t color)
{
    int32_t width = gfx_text_width_n(font, text, length);
    int32_t x = r.x;
    if (width < r.w) {
        if (align == GFX_ALIGN_CENTER)
            x = r.x + (r.w - width) / 2;
        else if (align == GFX_ALIGN_RIGHT)
            x = r.x + r.w - width;
    }
    draw_fit_n(s, font, x, y, text, length, r.w, color);
}

void gfx_draw_text_in(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                      const char *text, enum gfx_align align, uint32_t color)
{
    gfx_draw_text_in_n(s, font, r, text, length_of(text), align, color);
}

void gfx_draw_text_in_n(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                        const char *text, size_t length, enum gfx_align align, uint32_t color)
{
    if (gfx_rect_empty(r))
        return;
    /* Centre the line box (ascent + descent) in r. The box has room for
     * descenders below and accents above, so it balances out visually. */
    int32_t y = r.y + (r.h - font->line_height) / 2;
    /* Only draw within r. */
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, r);
    size_t line = 0;
    while (line < length && text[line] != '\n')
        line++;
    draw_aligned(s, font, r, y, text, line, align, color);
    s->clip = saved;
}

/* Lay out (and if `s` is set, draw) a wrapped paragraph; returns its height. */
static int32_t wrap(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                    const char *text, size_t length, enum gfx_align align, uint32_t color)
{
    size_t at = 0;
    int64_t y = r.y;
    int32_t width = r.w > 1 ? r.w : 1;
    while (at < length) {
        size_t next;
        size_t line = gfx_text_line(font, text + at, length - at, width, &next);
        if (s != NULL && y + font->line_height > r.y && y < (int64_t)r.y + r.h)
            draw_aligned(s, font, r, (int32_t)y, text + at, line, align, color);
        y += font->line_height;
        at += next > 0 ? next : 1;      /* (always progresses; belt and braces) */
    }
    int64_t height = y - r.y;
    return height > INT32_MAX ? INT32_MAX : (int32_t)height;
}

int32_t gfx_draw_text_wrapped(struct gfx_surface *s, const struct gfx_font *font,
                              struct gfx_rect r, const char *text, enum gfx_align align,
                              uint32_t color)
{
    return gfx_draw_text_wrapped_n(s, font, r, text, length_of(text), align, color);
}

int32_t gfx_draw_text_wrapped_n(struct gfx_surface *s, const struct gfx_font *font,
                                struct gfx_rect r, const char *text, size_t length,
                                enum gfx_align align, uint32_t color)
{
    if (gfx_rect_empty(r))
        return wrap(NULL, font, gfx_rect_make(r.x, r.y, r.w, 0), text, length, align, color);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, r);
    int32_t height = wrap(s, font, r, text, length, align, color);
    s->clip = saved;
    return height;
}

int32_t gfx_text_wrapped_height(const struct gfx_font *font, const char *text, int32_t width)
{
    return gfx_text_wrapped_height_n(font, text, length_of(text), width);
}

int32_t gfx_text_wrapped_height_n(const struct gfx_font *font, const char *text, size_t length,
                                  int32_t width)
{
    return wrap(NULL, font, gfx_rect_make(0, 0, width, 0), text, length, GFX_ALIGN_LEFT, 0);
}
