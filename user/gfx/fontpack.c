/*
 * fontpack.c - checking a font file and describing its fonts. The format
 * and every rule are in fontpack.h.
 *
 * Nothing here calls the system: it runs the same in a program and in
 * the host fuzzer (tools/fuzz/net/fuzz_fonts.c). Every number is read
 * byte by byte (no unaligned or out-of-range loads), every sum is done in
 * 64 bits, and every table's place is checked before any of it is read.
 */
#include "gfx/fontpack.h"

_Static_assert(sizeof(struct gfx_glyph) == GFX_FONT_PACK_GLYPH_SIZE, "glyph record layout");
_Static_assert(offsetof(struct gfx_glyph, advance) == 4, "glyph record layout");
_Static_assert(offsetof(struct gfx_glyph, left) == 6, "glyph record layout");
_Static_assert(offsetof(struct gfx_glyph, top) == 7, "glyph record layout");
_Static_assert(offsetof(struct gfx_glyph, width) == 8, "glyph record layout");
_Static_assert(offsetof(struct gfx_glyph, height) == 9, "glyph record layout");
_Static_assert(offsetof(struct gfx_glyph, offset) == 12, "glyph record layout");

#define LATIN1_BYTES (256u * 2u)

static uint16_t u16_at(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static int16_t i16_at(const uint8_t *p)
{
    return (int16_t)u16_at(p);
}

static uint32_t u32_at(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool refuse(struct gfx_font_pack_problem *problem, const char *what, int32_t font,
                   int32_t glyph)
{
    problem->what = what;
    problem->font = font;
    problem->glyph = glyph;
    return false;
}

/* Is [offset, offset + length) inside [data_start, size)? */
static bool inside(uint64_t offset, uint64_t length, uint64_t data_start, uint64_t size)
{
    return offset >= data_start && offset <= size && length <= size - offset;
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0)
            return false;
    return true;
}

/* One font's entry and tables. On success out is filled in. */
static bool parse_font(const uint8_t *file, size_t size, uint32_t data_start, int32_t index,
                       struct gfx_font_pack_font *out, struct gfx_font_pack_problem *problem)
{
    const uint8_t *e = file + GFX_FONT_PACK_HEADER_SIZE + (size_t)index * GFX_FONT_PACK_ENTRY_SIZE;

    /* The family name: printable ASCII, ended by '\0', then only '\0'. */
    size_t n = 0;
    while (n < GFX_FONT_PACK_FAMILY_MAX && e[n] != 0) {
        if (e[n] < 0x20 || e[n] > 0x7E)
            return refuse(problem, "a family name has a character that is not printable",
                          index, -1);
        n++;
    }
    if (n == 0)
        return refuse(problem, "a font has no family name", index, -1);
    if (n == GFX_FONT_PACK_FAMILY_MAX)
        return refuse(problem, "a family name is not ended", index, -1);
    if (!all_zero(e + n, GFX_FONT_PACK_FAMILY_MAX - n))
        return refuse(problem, "bytes after a family name are not zero", index, -1);

    uint8_t style = e[24], flags = e[25];
    uint16_t font_size = u16_at(e + 26);
    int16_t ascent = i16_at(e + 28), descent = i16_at(e + 30), line_height = i16_at(e + 32);
    uint16_t glyph_count = u16_at(e + 34), fallback = u16_at(e + 36);
    uint32_t glyphs_at = u32_at(e + 40), latin1_at = u32_at(e + 44);
    uint32_t bitmaps_at = u32_at(e + 48), bitmaps_size = u32_at(e + 52);

    if (style > GFX_FONT_DISPLAY)
        return refuse(problem, "a font has an unknown style", index, -1);
    if (flags & ~(GFX_FONT_PACK_MONOSPACE | GFX_FONT_PACK_WIDE_TOP))
        return refuse(problem, "a font has unknown flags", index, -1);
    bool wide = (flags & GFX_FONT_PACK_WIDE_TOP) != 0;
    if (font_size < 1 || font_size > 1024)
        return refuse(problem, "a font's size is out of range", index, -1);
    if (ascent < 0 || ascent > 1024 || descent < 0 || descent > 1024)
        return refuse(problem, "a font's ascent or descent is out of range", index, -1);
    if (line_height != ascent + descent || line_height < 1)
        return refuse(problem, "a font's line height is not its ascent plus descent", index, -1);
    if (glyph_count < 1 || glyph_count > GFX_FONT_PACK_MAX_GLYPHS)
        return refuse(problem, "a font's glyph count is out of range", index, -1);
    if (fallback >= glyph_count)
        return refuse(problem, "a font's fallback glyph is not one of its glyphs", index, -1);
    if (u16_at(e + 38) != 0 || !all_zero(e + 56, 8))
        return refuse(problem, "a font's reserved bytes are not zero", index, -1);
    if ((glyphs_at & 3) != 0 || (latin1_at & 1) != 0)
        return refuse(problem, "a font's tables are not aligned", index, -1);
    if (!inside(glyphs_at, (uint64_t)glyph_count * GFX_FONT_PACK_GLYPH_SIZE, data_start, size))
        return refuse(problem, "a font's glyph table is outside the file", index, -1);
    if (!inside(latin1_at, LATIN1_BYTES, data_start, size))
        return refuse(problem, "a font's Latin-1 table is outside the file", index, -1);
    if (!inside(bitmaps_at, bitmaps_size, data_start, size))
        return refuse(problem, "a font's bitmaps are outside the file", index, -1);

    /* The glyphs: sorted, inside the bitmaps, reserved fields zero. */
    const uint8_t *g = file + glyphs_at;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < glyph_count; i++, g += GFX_FONT_PACK_GLYPH_SIZE) {
        uint32_t codepoint = u32_at(g);
        uint8_t width = g[8], height = g[9];
        uint32_t offset = u32_at(g + 12);
        if (codepoint > 0x10FFFF)
            return refuse(problem, "a glyph's code point is beyond Unicode", index, (int32_t)i);
        if (i > 0 && codepoint <= previous)
            return refuse(problem, "the glyphs are not in code point order", index, (int32_t)i);
        if (!wide && u16_at(g + 10) != 0)
            return refuse(problem, "a glyph's reserved bytes are not zero", index, (int32_t)i);
        if (wide) {
            /* The wide top in range, and the byte agreeing with it, so a
             * reader of either sees the same glyph. */
            int32_t top = i16_at(g + 10), narrow = (int8_t)g[7];
            int32_t clamped = top < -128 ? -128 : top > 127 ? 127 : top;
            if (top < -GFX_FONT_PACK_TOP_MAX || top > GFX_FONT_PACK_TOP_MAX)
                return refuse(problem, "a glyph's wide top is out of range", index, (int32_t)i);
            if (narrow != clamped)
                return refuse(problem, "a glyph's top and wide top disagree", index, (int32_t)i);
        }
        uint64_t bytes = ((uint64_t)width * height + 1) / 2;
        if ((uint64_t)offset > bitmaps_size || bytes > (uint64_t)bitmaps_size - offset)
            return refuse(problem, "a glyph's bitmap is outside the font's bitmaps", index,
                          (int32_t)i);
        previous = codepoint;
    }

    /* Latin-1 and the glyphs agree, both ways. */
    const uint8_t *l = file + latin1_at;
    for (uint32_t c = 0; c < 256; c++) {
        uint16_t entry = u16_at(l + 2 * c);
        if (entry == NONE)
            continue;
        if (entry >= glyph_count || u32_at(file + glyphs_at + (size_t)entry * 16) != c)
            return refuse(problem, "the Latin-1 table names the wrong glyph", index, entry);
    }
    g = file + glyphs_at;
    for (uint32_t i = 0; i < glyph_count && u32_at(g + (size_t)i * 16) < 256; i++)
        if (u16_at(l + 2 * u32_at(g + (size_t)i * 16)) != i)
            return refuse(problem, "a Latin-1 glyph is missing from the Latin-1 table", index,
                          (int32_t)i);

    for (size_t i = 0; i <= n; i++)
        out->family[i] = (char)e[i];
    out->style = (enum gfx_font_style)style;
    out->font = (struct gfx_font){
        .family = out->family,
        .size = (int16_t)font_size,
        .ascent = ascent,
        .descent = descent,
        .line_height = line_height,
        .monospace = (flags & GFX_FONT_PACK_MONOSPACE) != 0,
        .glyph_count = glyph_count,
        .glyphs = (const struct gfx_glyph *)(const void *)(file + glyphs_at),
        .latin1 = (const uint16_t *)(const void *)(file + latin1_at),
        .bitmaps = file + bitmaps_at,
        .bitmaps_size = bitmaps_size,
        .fallback = fallback,
        .wide_top = wide,
    };
    return true;
}

bool gfx_font_pack_parse(const void *data, size_t size, struct gfx_font_pack_font *out,
                         size_t capacity, size_t *count, struct gfx_font_pack_problem *problem)
{
    const uint8_t *file = data;
    *count = 0;
    if (data == NULL || ((uintptr_t)data & 3) != 0)
        return refuse(problem, "the file is not where it can be read", -1, -1);
    if (size < GFX_FONT_PACK_HEADER_SIZE)
        return refuse(problem, "the file is too short for its header", -1, -1);
    if (size > GFX_FONT_PACK_MAX_BYTES)
        return refuse(problem, "the file is too big", -1, -1);
    for (size_t i = 0; i < 8; i++)
        if (file[i] != (uint8_t)GFX_FONT_PACK_MAGIC[i])     /* with its '\0' */
            return refuse(problem, "the file is not a font file (wrong magic)", -1, -1);
    if (u16_at(file + 8) != GFX_FONT_PACK_VERSION)
        return refuse(problem, "the file is of a version this reader doesn't know", -1, -1);
    if (u16_at(file + 10) != GFX_FONT_PACK_HEADER_SIZE ||
        u16_at(file + 12) != GFX_FONT_PACK_ENTRY_SIZE)
        return refuse(problem, "the header or entry size is wrong", -1, -1);
    uint16_t fonts = u16_at(file + 14);
    if (fonts < 1 || fonts > GFX_FONT_PACK_MAX)
        return refuse(problem, "the font count is out of range", -1, -1);
    if (u32_at(file + 16) != size)
        return refuse(problem, "the file's size is not the size it says", -1, -1);
    uint32_t data_start = GFX_FONT_PACK_HEADER_SIZE + (uint32_t)fonts * GFX_FONT_PACK_ENTRY_SIZE;
    if (u32_at(file + 20) != GFX_FONT_PACK_HEADER_SIZE || u32_at(file + 24) != data_start)
        return refuse(problem, "the directory is not where it must be", -1, -1);
    if (u32_at(file + 28) != 0)
        return refuse(problem, "the header's reserved bytes are not zero", -1, -1);
    if (data_start > size)
        return refuse(problem, "the directory is outside the file", -1, -1);
    if (fonts > capacity)
        return refuse(problem, "the file has more fonts than the reader takes", -1, -1);

    for (int32_t i = 0; i < fonts; i++) {
        if (!parse_font(file, size, data_start, i, &out[i], problem))
            return false;
        for (int32_t j = 0; j < i; j++)
            if (out[j].style == out[i].style && out[j].font.size == out[i].font.size)
                return refuse(problem, "two fonts have the same style and size", i, -1);
    }
    *count = fonts;
    return true;
}
