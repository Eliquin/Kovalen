/*
 * font_test.c - the font file and its reader, on the build machine
 * (make host-tests; with AddressSanitizer and UBSan).
 *
 *   build/host/font_test res/fonts/fonts.kfp          check
 *   build/host/font_test res/fonts/fonts.kfp --print  the golden table
 *
 * Checked:
 *   1. the committed font file is read (gfx_font_pack_parse) and every
 *      font in it is exactly the font that was compiled into the programs
 *      before (user/programs/gfxtest_fonts.h: the hash of its content and
 *      of what the drawing code draws with it - so text looks the same,
 *      pixel for pixel);
 *   2. the two built-in fonts (user/gfx/fonts/) are the same as the
 *      file's Sans 13 and Mono 14;
 *   3. each kind of damage is refused, with its reason;
 *   4. thousands of random changes to the file never make the reader read
 *      outside it, and whatever it accepts draws without a fault.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx/fontpack.h"
#include "programs/gfxtest_fonts.h"

extern const struct gfx_font gfx_font_sans_13, gfx_font_mono_14;

static int failures;

#define CHECK(c)                                                                 \
    do {                                                                         \
        if (!(c)) {                                                              \
            fprintf(stderr, "font_test: FAILED line %d: %s\n", __LINE__, #c);   \
            failures++;                                                          \
        }                                                                        \
    } while (0)

static uint8_t *file;
static size_t file_size;
static struct gfx_font_pack_font fonts[GFX_FONT_PACK_MAX];
static uint32_t *pixels;

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Font i's entry, and its tables, in buffer b. */
static uint8_t *entry(uint8_t *b, int i) { return b + 32 + 64 * i; }
static uint8_t *glyph(uint8_t *b, int font, int i) { return b + get32(entry(b, font) + 40) + 16 * i; }
static uint8_t *latin1(uint8_t *b, int font) { return b + get32(entry(b, font) + 44); }

/* Use a font the reader accepted as the programs do: look up characters,
 * measure, read every bitmap, draw a line. */
static void use(const struct gfx_font *font)
{
    unsigned sum = 0;
    for (uint32_t c = 0; c < 0x2700; c += (c < 0x300 ? 1 : 7)) {
        const struct gfx_glyph *g = gfx_font_glyph(font, c);
        sum += g->advance + gfx_font_has(font, c);
    }
    for (uint32_t i = 0; i < font->glyph_count; i++) {
        const struct gfx_glyph *g = &font->glyphs[i];
        size_t bytes = ((size_t)g->width * g->height + 1) / 2;
        for (size_t k = 0; k < bytes; k++)
            sum += font->bitmaps[g->offset + k];
    }
    struct gfx_surface s;
    gfx_surface_init(&s, pixels, 200, 40, 200);
    gfx_draw_text(&s, font, -3, -2, "Abg\xc3\xa9\xe2\x82\xac\xe2\x94\x80?", 0xFFFFFFFF);
    sum += (unsigned)gfx_text_width(font, "Hello \xe2\x9c\x93");
    if (sum == 0xFFFFFFFFu)
        printf(" ");                    /* keep the reads */
}

/* Parse `size` bytes of `b` (copied to an exact-size block, so ASan sees
 * any read past the end). */
static bool parse(const uint8_t *b, size_t size, size_t *count, struct gfx_font_pack_problem *p)
{
    void *copy = malloc(size ? size : 1);       /* 16-byte aligned */
    memcpy(copy, b, size);
    static struct gfx_font_pack_font out[GFX_FONT_PACK_MAX];
    bool ok = gfx_font_pack_parse(copy, size, out, GFX_FONT_PACK_MAX, count, p);
    if (ok)
        for (size_t i = 0; i < *count; i++)
            use(&out[i].font);
    free(copy);
    return ok;
}

/* Damage a copy with `change`, expect a refusal saying `why`. */
static int damage_kinds;

static void expect_refused(const char *name, void (*change)(uint8_t *b, size_t *size),
                           const char *why)
{
    damage_kinds++;
    uint8_t *b = malloc(file_size + 64);
    memcpy(b, file, file_size);
    size_t size = file_size;
    change(b, &size);
    size_t count = 99;
    struct gfx_font_pack_problem p = { 0 };
    bool ok = parse(b, size, &count, &p);
    if (ok || count != 0 || p.what == NULL || strstr(p.what, why) == NULL) {
        fprintf(stderr, "font_test: FAILED: %s: %s (expected \"%s\", got \"%s\")\n", name,
                ok ? "accepted" : "refused", why, p.what ? p.what : "(nothing)");
        failures++;
    }
    free(b);
}

#define DAMAGE(name, body) static void name(uint8_t *b, size_t *size) { (void)b; (void)size; body; }
DAMAGE(cut_one, *size -= 1)
DAMAGE(cut_header, *size = 20)
DAMAGE(empty, *size = 0)
DAMAGE(magic, b[0] = 'X')
DAMAGE(version, put16(b + 8, 2))
DAMAGE(entry_size, put16(b + 12, 48))
DAMAGE(no_fonts, put16(b + 14, 0))
DAMAGE(many_fonts, put16(b + 14, 33))
/* One font more than the file has (counted, so adding a font keeps it so). */
DAMAGE(more_fonts, uint16_t n = (uint16_t)(b[14] | b[15] << 8) + 1; put16(b + 14, n);
       put32(b + 24, 32 + 64u * n))
DAMAGE(directory, put32(b + 20, 64))
DAMAGE(data_start, put32(b + 24, 32))
DAMAGE(header_reserved, b[28] = 1)
DAMAGE(family_unended, memset(entry(b, 0), 'A', 24))
DAMAGE(family_empty, entry(b, 0)[0] = 0)
DAMAGE(family_control, entry(b, 0)[1] = '\n')
DAMAGE(family_tail, entry(b, 0)[20] = 'x')
DAMAGE(style, entry(b, 2)[24] = 4)
DAMAGE(flags, entry(b, 2)[25] = 4)
DAMAGE(size0, put16(entry(b, 1) + 26, 0))
DAMAGE(ascent, put16(entry(b, 1) + 28, 0x8000))
DAMAGE(line_height, put16(entry(b, 1) + 32, 99))
DAMAGE(glyphs0, put16(entry(b, 3) + 34, 0))
DAMAGE(glyphs_many, put16(entry(b, 3) + 34, 5000))
DAMAGE(glyphs_past, put32(entry(b, 13) + 40, ((uint32_t)*size - 1600) & ~3u))
DAMAGE(fallback, put16(entry(b, 3) + 36, 4000); put16(entry(b, 3) + 34, 227))
DAMAGE(entry_reserved, entry(b, 4)[60] = 1)
DAMAGE(glyphs_align, put32(entry(b, 4) + 40, get32(entry(b, 4) + 40) + 2))
DAMAGE(glyphs_out, put32(entry(b, 4) + 40, 0xFFFFFFF0u))
DAMAGE(glyphs_in_header, put32(entry(b, 4) + 40, 16))
DAMAGE(latin1_out, put32(entry(b, 4) + 44, (uint32_t)*size - 100))
DAMAGE(bitmaps_out, put32(entry(b, 4) + 52, 0xFFFFFFFFu))
DAMAGE(bitmaps_past, put32(entry(b, 4) + 48, (uint32_t)*size); put32(entry(b, 4) + 52, 1))
DAMAGE(beyond_unicode, put32(glyph(b, 5, 226), 0x110000))
DAMAGE(order, put32(glyph(b, 5, 10), get32(glyph(b, 5, 9))))
DAMAGE(glyph_reserved, glyph(b, 5, 7)[10] = 1)
DAMAGE(bitmap_offset, put32(glyph(b, 6, 7) + 12, 0x7FFFFFFFu))
DAMAGE(bitmap_size, glyph(b, 0, 226)[8] = 255; glyph(b, 0, 226)[9] = 255)
DAMAGE(latin1_wrong, put16(latin1(b, 7) + 2 * 'A', (uint16_t)(get32(entry(b, 7) + 34) & 0xFFFF) - 1))
DAMAGE(latin1_index, put16(latin1(b, 7) + 2 * 'B', 4000))
DAMAGE(latin1_missing, put16(latin1(b, 8) + 2 * 'C', 0xFFFF))
DAMAGE(same_font, memcpy(entry(b, 1) + 24, entry(b, 0) + 24, 4))

static void check_damage(void)
{
    expect_refused("cut by one byte", cut_one, "size is not the size it says");
    expect_refused("cut in the header", cut_header, "too short");
    expect_refused("empty", empty, "too short");
    expect_refused("wrong magic", magic, "wrong magic");
    expect_refused("version 2", version, "version");
    expect_refused("entry size", entry_size, "entry size");
    expect_refused("no fonts", no_fonts, "font count");
    expect_refused("33 fonts", many_fonts, "font count");
    expect_refused("one font more than there is", more_fonts, "");
    expect_refused("directory elsewhere", directory, "directory");
    expect_refused("data start", data_start, "directory");
    expect_refused("header reserved", header_reserved, "reserved");
    expect_refused("family not ended", family_unended, "not ended");
    expect_refused("family empty", family_empty, "no family name");
    expect_refused("family control character", family_control, "printable");
    expect_refused("bytes after the family", family_tail, "after a family name");
    expect_refused("unknown style", style, "style");
    expect_refused("unknown flag", flags, "flags");
    expect_refused("size 0", size0, "size is out of range");
    expect_refused("negative ascent", ascent, "ascent");
    expect_refused("line height", line_height, "line height");
    expect_refused("no glyphs", glyphs0, "glyph count");
    expect_refused("too many glyphs", glyphs_many, "glyph count");
    expect_refused("glyph table past the end", glyphs_past, "glyph table is outside");
    expect_refused("fallback not a glyph", fallback, "fallback");
    expect_refused("entry reserved", entry_reserved, "reserved");
    expect_refused("glyph table not aligned", glyphs_align, "aligned");
    expect_refused("glyph table far away", glyphs_out, "outside");
    expect_refused("glyph table in the header", glyphs_in_header, "outside");
    expect_refused("Latin-1 table past the end", latin1_out, "Latin-1 table is outside");
    expect_refused("bitmaps too long", bitmaps_out, "bitmaps are outside");
    expect_refused("bitmaps past the end", bitmaps_past, "bitmaps are outside");
    expect_refused("code point beyond Unicode", beyond_unicode, "beyond Unicode");
    expect_refused("glyphs out of order", order, "order");
    expect_refused("glyph reserved", glyph_reserved, "reserved");
    expect_refused("bitmap offset", bitmap_offset, "bitmap is outside");
    expect_refused("bitmap too big", bitmap_size, "bitmap is outside");
    expect_refused("Latin-1 names the wrong glyph", latin1_wrong, "wrong glyph");
    expect_refused("Latin-1 names no glyph", latin1_index, "wrong glyph");
    expect_refused("Latin-1 misses a glyph", latin1_missing, "missing from the Latin-1");
    expect_refused("two fonts the same", same_font, "same style and size");
}

/* WIDE TOPS (fontpack.h, 31 December 2026): font `f` of a copy made wide
 * - flag bit 1, every glyph's top also in bytes 10-11. */
static void make_wide(uint8_t *b, int f)
{
    entry(b, f)[25] |= GFX_FONT_PACK_WIDE_TOP;
    uint32_t n = (uint32_t)(entry(b, f)[34] | entry(b, f)[35] << 8);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *g = glyph(b, f, (int)i);
        put16(g + 10, (uint16_t)(int16_t)(int8_t)g[7]);
    }
}

static void check_wide_tops(void)
{
    uint8_t *b = malloc(file_size);
    static struct gfx_font_pack_font out[GFX_FONT_PACK_MAX];
    size_t count = 0;
    struct gfx_font_pack_problem p = { 0 };
    /* The same tops, wide: the same font, drawn the same. */
    memcpy(b, file, file_size);
    make_wide(b, 1);
    CHECK(gfx_font_pack_parse(b, file_size, out, GFX_FONT_PACK_MAX, &count, &p));
    if (count > 1) {
        CHECK(out[1].font.wide_top && !out[0].font.wide_top);
        CHECK(font_golden_content(&out[1].font) == font_golden_content(&fonts[1].font));
        CHECK(font_golden_drawn(&out[1].font, pixels) == font_golden_drawn(&fonts[1].font, pixels));
        for (uint32_t i = 0; i < out[1].font.glyph_count; i++)
            CHECK(gfx_glyph_top(&out[1].font, &out[1].font.glyphs[i]) ==
                  fonts[1].font.glyphs[i].top);
    }
    /* A top past a byte (200): kept whole, the byte clamped; the glyph is
     * drawn 200 rows down, where the byte alone would put it at 127. */
    memcpy(b, file, file_size);
    make_wide(b, 1);
    uint8_t *a = glyph(b, 1, 'A' - 0x20);           /* Sans 13's glyphs start at ' ' */
    CHECK(get32(a) == 'A');
    put16(a + 10, 200);
    a[7] = 127;
    CHECK(gfx_font_pack_parse(b, file_size, out, GFX_FONT_PACK_MAX, &count, &p));
    if (count > 1) {
        const struct gfx_font *f = &out[1].font;
        const struct gfx_glyph *g = gfx_font_glyph(f, 'A');
        CHECK(gfx_glyph_top(f, g) == 200 && g->top == 127);
        struct gfx_surface s;
        gfx_surface_init(&s, pixels, 64, 260, 64);
        for (int i = 0; i < 64 * 260; i++)
            pixels[i] = 0;
        gfx_draw_text(&s, f, 4, 0, "A", 0xFFFFFFFF);
        int first = -1;
        for (int y = 0; y < 260 && first < 0; y++)
            for (int x = 0; x < 64; x++)
                if (pixels[y * 64 + x] != 0) {
                    first = y;
                    break;
                }
        CHECK(first == 200);
    }
    /* Out of range, disagreeing, and a wide top in a narrow font: refused. */
    memcpy(b, file, file_size);
    make_wide(b, 1);
    put16(glyph(b, 1, 3) + 10, 2000);
    CHECK(!gfx_font_pack_parse(b, file_size, out, GFX_FONT_PACK_MAX, &count, &p) &&
          strstr(p.what, "wide top is out of range") != NULL);
    memcpy(b, file, file_size);
    make_wide(b, 1);
    glyph(b, 1, 3)[7] ^= 1;
    CHECK(!gfx_font_pack_parse(b, file_size, out, GFX_FONT_PACK_MAX, &count, &p) &&
          strstr(p.what, "disagree") != NULL);
    memcpy(b, file, file_size);
    put16(glyph(b, 1, 3) + 10, 5);
    CHECK(!gfx_font_pack_parse(b, file_size, out, GFX_FONT_PACK_MAX, &count, &p) &&
          strstr(p.what, "reserved") != NULL);
    free(b);
}

/* Random damage: one to eight bytes changed, or the file cut. */
static void check_random(void)
{
    uint8_t *b = malloc(file_size);
    uint64_t seed = 12345;
    int accepted = 0;
    for (int round = 0; round < 3000; round++) {
        memcpy(b, file, file_size);
        size_t size = file_size;
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        int changes = 1 + (int)(seed >> 60) % 8;
        for (int c = 0; c < changes; c++) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            /* Mostly the header, directory and tables: where the numbers are. */
            size_t at = (seed >> 33) % ((seed & 1) ? file_size : 32 + 64 * 14 + 4096);
            b[at] = (uint8_t)(seed >> 20);
        }
        if (round % 10 == 0)
            size = (seed >> 25) % file_size;
        size_t count;
        struct gfx_font_pack_problem p;
        if (parse(b, size, &count, &p))
            accepted++;
        else
            CHECK(count == 0 && p.what != NULL);
    }
    printf("    random damage: %d of 3000 still well-formed (bitmap bytes changed)\n", accepted);
    free(b);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: font_test FILE.kfp [--print]\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (f == NULL) {
        perror(argv[1]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    file_size = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    file = malloc(file_size);
    if (fread(file, 1, file_size, f) != file_size) {
        perror(argv[1]);
        return 2;
    }
    fclose(f);
    pixels = malloc(FONT_DRAW_W * FONT_DRAW_H * sizeof *pixels);

    size_t count = 0;
    struct gfx_font_pack_problem p = { 0 };
    if (!gfx_font_pack_parse(file, file_size, fonts, GFX_FONT_PACK_MAX, &count, &p)) {
        fprintf(stderr, "font_test: %s refused: %s (font %d, glyph %d)\n", argv[1], p.what,
                (int)p.font, (int)p.glyph);
        return 1;
    }
    if (argc > 2 && strcmp(argv[2], "--print") == 0) {
        for (size_t i = 0; i < count; i++)
            printf("    { %d, %2d, 0x%016llxull, 0x%016llxull },\n", (int)fonts[i].style,
                   fonts[i].font.size,
                   (unsigned long long)font_golden_content(&fonts[i].font),
                   (unsigned long long)font_golden_drawn(&fonts[i].font, pixels));
        return 0;
    }

    if (argc > 2 && strcmp(argv[2], "--display") == 0) {
        /* The Display file: the clock of December 2026, byte for byte as
         * drawn then, and the lock and welcome screens' faces (31 December
         * 2026), each as drawn, each with the characters it is used for.
         * Every font Display (an older reader knows the style) and none
         * with wide tops (an older reader would refuse the whole file). */
        CHECK(count == 1 + FONT_GOLDEN_FACES);
        for (size_t i = 0; i < count; i++) {
            CHECK(fonts[i].style == GFX_FONT_DISPLAY && !fonts[i].font.wide_top);
            const struct font_golden *g = fonts[i].font.size == font_golden_display.size
                                              ? &font_golden_display : NULL;
            for (size_t k = 0; g == NULL && k < FONT_GOLDEN_FACES; k++)
                if (font_golden_faces[k].size == fonts[i].font.size)
                    g = &font_golden_faces[k];
            CHECK(g != NULL);
            if (g == NULL)
                continue;
            if (font_golden_content(&fonts[i].font) != g->content ||
                font_golden_drawn(&fonts[i].font, pixels) != g->drawn) {
                fprintf(stderr, "font_test: FAILED: Display %d is not as drawn\n", g->size);
                failures++;
            }
            /* Capitals (the day word) or digits (the clocks), whole. */
            bool caps = strcmp(fonts[i].font.family, "Display Medium") == 0;
            const char *need = caps ? "ABCDEFGHIJKLMNOPQRSTUVWXYZ ?" : "0123456789: ?";
            for (const char *c = need; *c != '\0'; c++)
                CHECK(gfx_font_has(&fonts[i].font, (uint8_t)*c));
        }
        if (failures == 0)
            printf("    the Display file: %zu fonts, %zu bytes, as drawn\n", count, file_size);
        return failures != 0;
    }

    /* 1. The same fonts as when they were compiled in - and no style an
     * older reader refuses (fontpack.h: Display has a file of its own,
     * because a program built before it refused the whole file). */
    for (size_t i = 0; i < count; i++)
        CHECK(fonts[i].style <= GFX_FONT_MONO);
    CHECK(count == FONT_GOLDEN_COUNT);
    for (size_t g = 0; g < FONT_GOLDEN_COUNT; g++) {
        const struct gfx_font *font = NULL;
        for (size_t i = 0; i < count; i++)
            if ((int)fonts[i].style == font_golden[g].style &&
                fonts[i].font.size == font_golden[g].size)
                font = &fonts[i].font;
        if (font == NULL) {
            fprintf(stderr, "font_test: FAILED: no font %d/%d\n", font_golden[g].style,
                    font_golden[g].size);
            failures++;
            continue;
        }
        /* Without K1449's characters: December's font, glyph for glyph. */
        static struct gfx_glyph table[GFX_FONT_PACK_MAX_GLYPHS];
        struct gfx_font before;
        uint64_t content = 0, drawn = 0;
        if (font_before_k1449(font, table, GFX_FONT_PACK_MAX_GLYPHS, &before)) {
            content = font_golden_content(&before);
            drawn = font_golden_drawn(&before, pixels);
        }
        if (content != font_golden[g].content || drawn != font_golden[g].drawn) {
            fprintf(stderr, "font_test: FAILED: font %d/%d differs from the compiled-in one "
                    "(content %s, drawing %s)\n", font_golden[g].style, font_golden[g].size,
                    content == font_golden[g].content ? "same" : "DIFFERENT",
                    drawn == font_golden[g].drawn ? "same" : "DIFFERENT");
            failures++;
        }
        /* Whole: as K1449 made it (the added letters are there). */
        CHECK(font_golden_k1449[g].style == font_golden[g].style &&
              font_golden_k1449[g].size == font_golden[g].size);
        CHECK(font_golden_content(font) == font_golden_k1449[g].content);
        CHECK(font_golden_drawn(font, pixels) == font_golden_k1449[g].drawn);
        CHECK(gfx_font_glyph(font, 0x0105) != &font->glyphs[font->fallback]);   /* ą */
        CHECK(gfx_font_glyph(font, 0x021B) != &font->glyphs[font->fallback]);   /* ț */
    }

    /* 2. The built-in fonts are the file's Sans 13 and Mono 14. */
    for (size_t i = 0; i < count; i++) {
        if (fonts[i].style == GFX_FONT_SANS && fonts[i].font.size == 13)
            CHECK(font_golden_content(&fonts[i].font) == font_golden_content(&gfx_font_sans_13));
        if (fonts[i].style == GFX_FONT_MONO && fonts[i].font.size == 14)
            CHECK(font_golden_content(&fonts[i].font) == font_golden_content(&gfx_font_mono_14));
    }
    CHECK(strcmp(fonts[0].font.family, "Sans") == 0);

    /* 3, 4. */
    check_damage();
    check_wide_tops();
    check_random();

    if (failures == 0)
        printf("    %zu fonts, %zu bytes: same as the compiled-in fonts; %d kinds of damage "
               "refused\n", count, file_size, damage_kinds);
    return failures != 0;
}
