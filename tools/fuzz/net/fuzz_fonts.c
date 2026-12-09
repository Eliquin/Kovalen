/*
 * fuzz_fonts.c - the font file, /res/fonts/fonts.kfp (tools/fuzz/net; the
 * format is user/gfx/fontpack.h, the reader user/gfx/fontpack.c).
 *
 * The file comes from the boot image and its hash is checked at boot, but
 * the reader must not depend on that: every program that draws text
 * maps the file and parses it, then draws with what it found - offsets
 * into the bitmaps, glyph indexes from the Latin-1 table, counts - with
 * no further checks. So gfx_font_pack_parse must refuse anything that
 * would make drawing go wrong, and never crash itself.
 *
 * Input: the bytes of a font file. Checked:
 *   - gfx_font_pack_parse never reads outside the input or crashes,
 *     whatever the input (AddressSanitizer);
 *   - a refusal says why, and describes no fonts;
 *   - what it accepts is safe to use: every font's characters are looked
 *     up (Latin-1, the rest by binary search, missing ones), measured,
 *     every glyph's bitmap is read, and text is drawn (user/gfx/font.c's
 *     own code), clipped at every edge of a small surface.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "gfx/fontpack.h"

const char *fuzz_target_name = "fonts";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fonts: broken promise: %s\n", #c); \
                                  abort(); } } while (0)

static uint32_t pixels[96 * 48];

static void use(const struct gfx_font *font)
{
    CHECK(font->glyph_count >= 1 && font->fallback < font->glyph_count);
    CHECK(font->line_height == font->ascent + font->descent);
    unsigned sum = 0;
    for (uint32_t c = 0; c < 0x2700; c += (c < 0x300 ? 1 : 5)) {
        const struct gfx_glyph *g = gfx_font_glyph(font, c);
        CHECK(g >= font->glyphs && g < font->glyphs + font->glyph_count);
        sum += g->advance + gfx_font_has(font, c);
    }
    sum += gfx_font_glyph(font, 0xFFFD)->advance + gfx_font_glyph(font, 0x10FFFF)->width;
    for (uint32_t i = 0; i < font->glyph_count; i++) {
        const struct gfx_glyph *g = &font->glyphs[i];
        size_t bytes = ((size_t)g->width * g->height + 1) / 2;
        CHECK(g->offset <= font->bitmaps_size && bytes <= font->bitmaps_size - g->offset);
        for (size_t k = 0; k < bytes; k++)
            sum += font->bitmaps[g->offset + k];
    }
    struct gfx_surface s;
    gfx_surface_init(&s, pixels, 96, 48, 96);
    static const char text[] = "Ag?\xc3\xa9\xe2\x82\xac\xe2\x94\x80\xf0\x9f\x98\x80\tx";
    gfx_draw_text(&s, font, -5, -3, text, 0xFFFFFFFF);
    gfx_draw_text(&s, font, 60, 30, text, 0x80FF8040);
    gfx_draw_text_fit(&s, font, 2, 10, text, 40, 0xFF40C0FF);
    sum += (unsigned)gfx_draw_text_wrapped(&s, font, gfx_rect_make(0, 0, 30, 48), text,
                                           GFX_ALIGN_RIGHT, 0xFFFFFF00);
    sum += (unsigned)gfx_text_width(font, text);
    if (sum == 0x12345678u)
        fprintf(stderr, " ");               /* keep the reads */
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* The library maps the file: page-aligned; malloc gives 16 bytes. */
    void *buffer = malloc(size ? size : 1);
    if (buffer == NULL)
        abort();
    memcpy(buffer, data, size);
    static struct gfx_font_pack_font fonts[GFX_FONT_PACK_MAX];
    size_t count = 99;
    struct gfx_font_pack_problem problem = { 0 };
    if (!gfx_font_pack_parse(buffer, size, fonts, GFX_FONT_PACK_MAX, &count, &problem)) {
        CHECK(count == 0 && problem.what != NULL && problem.what[0] != '\0');
        free(buffer);
        return 0;
    }
    CHECK(count >= 1 && count <= GFX_FONT_PACK_MAX);
    for (size_t i = 0; i < count; i++) {
        CHECK(fonts[i].font.family == fonts[i].family && fonts[i].family[0] != '\0');
        use(&fonts[i].font);
    }
    free(buffer);
    return 0;
}
