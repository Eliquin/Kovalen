/*
 * gfxtest_fonts.h - what every font looked like when the fonts were still
 * compiled into the programs, to prove the font file draws the same.
 *
 * For each font: a hash of its CONTENT (metrics, every glyph's numbers
 * and coverage bitmap, the Latin-1 table) and a hash of what the drawing
 * code makes of it (DRAWN: every glyph drawn on its own, then lines of
 * text at fractional pen positions, in an opaque and a see-through
 * colour, cut with an ellipsis and wrapped). The numbers below were
 * computed from the compiled-in fonts (the files in user/gfx/fonts/ and Notepad's
 * font_mono_*.c, as they were in December 2026) just before they were
 * removed; gfxtest (in Kovalen, from /res/fonts/fonts.kfp) and the host
 * test (tests/host/font_test.c, from res/fonts/fonts.kfp) must get the
 * same. A font drawn again with another FreeType will differ: then the
 * new file is checked by eye (tests/font-shots.sh) and these numbers are
 * made again (font_test --print).
 *
 * K1449 (1 January 2027) gave the Sans, Sans Bold and Mono fonts Latin
 * Extended-A and Romanian's ș ț Ș Ț (tools/make_font.py extend), keeping
 * every glyph they had byte for byte. So font_golden, December's numbers,
 * still holds for each font WITHOUT the added characters
 * (font_before_k1449) - proof that nothing drawn before changed - and
 * font_golden_k1449 holds for the whole font as the file has it now.
 *
 * Header-only and plain C, so the program and the host test share it.
 */
#ifndef GFXTEST_FONTS_H
#define GFXTEST_FONTS_H

#include <stdint.h>
#include <stddef.h>
#include "gfx/gfx.h"
#include "gfx/font.h"

struct font_golden {
    int style;                      /* enum gfx_font_style */
    int size;
    uint64_t content, drawn;
};

#ifndef FONT_GOLDEN_NO_TABLE
static const struct font_golden font_golden[] = {
    /* style, size, content, drawn */
    { 0, 11, 0x432fd89f9c72a290ull, 0x709a936866bbb128ull },
    { 0, 13, 0x23c0bda7e72e45d9ull, 0x75a33a94175d99c7ull },
    { 0, 16, 0x9f65345e3b270282ull, 0x3c8a0a3a83ca2b37ull },
    { 0, 20, 0x14983af159a144c2ull, 0xf95a3569e3ae529dull },
    { 0, 28, 0x22adcfc445659b68ull, 0x79fabca307e85782ull },
    { 1, 13, 0xecf15dac9931eb3cull, 0x36a6deae58132159ull },
    { 1, 16, 0x7d9aee3c1a3b14ceull, 0x387c03447e816b63ull },
    { 1, 20, 0xcd9c288516e5f059ull, 0x0f42f7b53dfe49ccull },
    { 1, 28, 0xebc65eddac4e54acull, 0x719cefe26803f218ull },
    { 2, 12, 0xc64ef387be4592e3ull, 0xee166bea8f62c58aull },
    { 2, 14, 0x546dc8093dff91eeull, 0xed087aa1b968c8f3ull },
    { 2, 16, 0x7f22ac855aeb84d4ull, 0x658c68a021bf509bull },
    { 2, 20, 0x83afc0232e13e76bull, 0x2465036c03dfc1deull },
    { 2, 24, 0x2d40fdddbf784538ull, 0x30176e66b8d7db58ull },
};
#define FONT_GOLDEN_COUNT (sizeof font_golden / sizeof font_golden[0])
/* The whole fonts since K1449 (font_test --print). */
static const struct font_golden font_golden_k1449[] = {
    /* style, size, content, drawn */
    { 0, 11, 0x56a2c3e7e0f39b8full, 0xcc8185cd13d61a65ull },
    { 0, 13, 0xc9607b5818aaf8a5ull, 0x6b0b742ee9e8f284ull },
    { 0, 16, 0x30fd67cb84bc2ac8ull, 0x36ce9e9aa87c77aaull },
    { 0, 20, 0xaa10c4cf5f74d264ull, 0x783ae1807c554e5bull },
    { 0, 28, 0x2b73f340f33e9399ull, 0xefd49e6f641e8fe2ull },
    { 1, 13, 0x00e55eb11640942aull, 0xedfb6ea1f8244cbdull },
    { 1, 16, 0x4c98dee4447862c9ull, 0xbe3c0120376f23f3ull },
    { 1, 20, 0x36d0dc4c75b99624ull, 0x2de70f7b558d2269ull },
    { 1, 28, 0x46f29df9ec4b178full, 0x7cc6afce860fef6bull },
    { 2, 12, 0x009a35140529eff8ull, 0x5c1a255f120b6db0ull },
    { 2, 14, 0x1d4e91038be4f5ddull, 0x6baf01e0a9b4063bull },
    { 2, 16, 0x11775f1e189ce190ull, 0x183c95d7bab0e3d7ull },
    { 2, 20, 0x8b9c1a58413e3c77ull, 0xc1d8c9b4a242b617ull },
    { 2, 24, 0xd8202ad5b9eb6145ull, 0x7a4c1706cb9e00c9ull },
};
_Static_assert(sizeof font_golden_k1449 == sizeof font_golden, "one entry per font");

/* The Display file (/res/fonts/display.kfp, December 2026): the lock
 * screen's clock, Inter Display Regular 120, digits only. Kept apart from
 * fonts.kfp so older readers still accept that one (fontpack.h). */
static const struct font_golden font_golden_display =
    { 3, 120, 0x57f8ecb35e521764ull, 0x7b623f03ff8585faull };
/* The same file's lock and welcome screen faces (owner, 31 December 2026;
 * user/programs/login/face.c), reached only by exact size (gfx_font_find):
 * Inter Display Light 180 and 112 (digits and ':'), Inter Display Medium
 * 168 and 80 (the capitals A-Z). */
static const struct font_golden font_golden_faces[] = {
    { 3, 180, 0x836811e423a63651ull, 0x63b9140cb26a290bull },
    { 3, 112, 0xf00bdea7d28796faull, 0x275f5ceb5e94ff61ull },
    { 3, 168, 0x32f3c53dcbea87ffull, 0x21273e7e1443b364ull },
    { 3,  80, 0x22e3b16faef90501ull, 0x931699077d2003b8ull },
};
#define FONT_GOLDEN_FACES (sizeof font_golden_faces / sizeof font_golden_faces[0])
#endif

/* Was `cp` added by K1449? Latin Extended-A but the seven the fonts had
 * before (Œ œ Š š Ÿ Ž ž), and ș ț Ș Ț. */
static inline bool font_added_by_k1449(uint32_t cp)
{
    if (cp == 0x0152 || cp == 0x0153 || cp == 0x0160 || cp == 0x0161 || cp == 0x0178 ||
        cp == 0x017D || cp == 0x017E)
        return false;
    return (cp >= 0x0100 && cp <= 0x017F) || (cp >= 0x0218 && cp <= 0x021B);
}

/* `f` without the characters K1449 added, in *out (its glyph table in
 * `table`, `max` entries): the font as it was before, if K1449 kept every
 * glyph (the bitmaps are shared; the added ones come after the old ones in
 * them, and every index below U+0100 - the Latin-1 table, '?' - is as it
 * was, since every added character sorts after U+00FF). False if the
 * table is too small. */
static inline bool font_before_k1449(const struct gfx_font *f, struct gfx_glyph *table,
                                     size_t max, struct gfx_font *out)
{
    size_t n = 0;
    uint16_t fallback = f->fallback;
    for (uint32_t i = 0; i < f->glyph_count; i++) {
        if (font_added_by_k1449(f->glyphs[i].codepoint))
            continue;
        if (n == max)
            return false;
        if (i == f->fallback)
            fallback = (uint16_t)n;
        table[n++] = f->glyphs[i];
    }
    *out = *f;
    out->glyphs = table;
    out->glyph_count = (uint16_t)n;
    out->fallback = fallback;
    return true;
}

#define FONT_DRAW_W 640
#define FONT_DRAW_H 400

static uint64_t font_hash_bytes(uint64_t h, const void *data, size_t n)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static uint64_t font_hash_u32(uint64_t h, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return font_hash_bytes(h, b, 4);
}

static uint64_t font_golden_content(const struct gfx_font *f)
{
    uint64_t h = 0xcbf29ce484222325ull;
    h = font_hash_u32(h, (uint32_t)f->size);
    h = font_hash_u32(h, (uint32_t)f->ascent);
    h = font_hash_u32(h, (uint32_t)f->descent);
    h = font_hash_u32(h, (uint32_t)f->line_height);
    h = font_hash_u32(h, f->monospace);
    h = font_hash_u32(h, f->glyph_count);
    h = font_hash_u32(h, f->fallback);
    for (uint32_t i = 0; i < f->glyph_count; i++) {
        const struct gfx_glyph *g = &f->glyphs[i];
        h = font_hash_u32(h, g->codepoint);
        h = font_hash_u32(h, g->advance);
        h = font_hash_u32(h, (uint32_t)(int32_t)g->left);
        h = font_hash_u32(h, (uint32_t)(int32_t)g->top);
        h = font_hash_u32(h, g->width);
        h = font_hash_u32(h, g->height);
        size_t bytes = ((size_t)g->width * g->height + 1) / 2;
        if (g->offset <= f->bitmaps_size && bytes <= f->bitmaps_size - g->offset)
            h = font_hash_bytes(h, f->bitmaps + g->offset, bytes);
        else
            h = font_hash_u32(h, 0xBAD);
    }
    for (int c = 0; c < 256; c++)
        h = font_hash_u32(h, f->latin1[c]);
    return h;
}

static uint64_t font_hash_surface(uint64_t h, const struct gfx_surface *s)
{
    for (int32_t y = 0; y < s->height; y++)
        h = font_hash_bytes(h, s->pixels + (size_t)y * s->stride, (size_t)s->width * 4);
    return h;
}

static void font_fill(struct gfx_surface *s, uint32_t value)
{
    for (int32_t y = 0; y < s->height; y++)
        for (int32_t x = 0; x < s->width; x++)
            s->pixels[(size_t)y * s->stride + x] = value;
}

/* `pixels`: FONT_DRAW_W * FONT_DRAW_H of them. */
static uint64_t font_golden_drawn(const struct gfx_font *f, uint32_t *pixels)
{
    struct gfx_surface s;
    gfx_surface_init(&s, pixels, FONT_DRAW_W, FONT_DRAW_H, FONT_DRAW_W);
    uint64_t h = 0xcbf29ce484222325ull;
    /* Every glyph on its own, 16 to a row in 40-pixel cells. */
    font_fill(&s, 0xFF101820);
    int32_t cell = 40, n = 0;
    for (uint32_t i = 0; i < f->glyph_count; i++) {
        char text[5] = { 0 };
        if (gfx_utf8_encode(f->glyphs[i].codepoint, text) == 0)
            continue;
        int32_t x = (n % 16) * cell + 4, y = (n / 16) * cell + 2;
        gfx_draw_text(&s, f, x, y, text, 0xFFFFFFFF);
        if (++n == 16 * (FONT_DRAW_H / cell)) {
            h = font_hash_surface(h, &s);
            font_fill(&s, 0xFF101820);
            n = 0;
        }
    }
    h = font_hash_surface(h, &s);

    /* Lines of text: fractional advances add up along a line. */
    static const char *const lines[] = {
        "The quick brown fox jumps over the lazy dog. 0123456789",
        "SPHINX OF BLACK QUARTZ, JUDGE MY VOW! (a+b)*c={x} [y] <z> ~|@#$%^&",
        "\xc3\x84rger \xc3\xbc" "ber \xc3\x9f, \xc3\xa9t\xc3\xa9, \xc5\x92uvre, "
        "\xe2\x80\x9cquotes\xe2\x80\x9d \xe2\x80\x94 50 \xe2\x82\xac \xe2\x86\x92 "
        "\xe2\x9c\x93 \xe2\x9c\x95 \xe2\x80\xa6",
        "\xe2\x94\x8c\xe2\x94\x80\xe2\x94\x90\xe2\x94\x82\xe2\x96\x88\xe2\x96\x91 "
        "tabs\tand \xf0\x9f\x98\x80 missing \xff broken",
    };
    font_fill(&s, 0xFF000000);
    int32_t y = 0;
    for (size_t i = 0; i < sizeof lines / sizeof lines[0]; i++) {
        gfx_draw_text(&s, f, 3, y, lines[i], 0xFFFFFFFF);
        y += f->line_height;
        gfx_draw_text(&s, f, 1, y, lines[i], 0x80FF8040);
        y += f->line_height;
        gfx_draw_text_fit(&s, f, 2, y, lines[i], 150, 0xFF40C0FF);
        y += f->line_height;
    }
    gfx_draw_text_wrapped(&s, f, gfx_rect_make(5, y, 210, FONT_DRAW_H - y), lines[0],
                          GFX_ALIGN_CENTER, 0xFFFFFF00);
    h = font_hash_surface(h, &s);
    return h;
}

#endif
