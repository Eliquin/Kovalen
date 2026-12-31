/*
 * fontpack.h - the font file: Kovalen's pre-drawn fonts, read at run time.
 *
 * The desktop's fonts are pictures drawn ahead of time (tools/make_font.py
 * draws every character with FreeType at each size). They used to be
 * compiled into every program as C arrays - about 420 KB in each program
 * that drew text, 540 KB in Notepad. Now they are ONE file on the boot
 * image, /res/fonts/fonts.kfp (res/fonts/ in the tree, committed like the
 * other pictures in res/), which the library maps the first time a
 * program asks for a font (gfx/fonts.c). The file's pages are the page
 * cache's, so every program shares the same RAM for them.
 *
 * THE FORMAT, version 1. Little-endian; every offset is from the start of
 * the file.
 *
 *   header, 32 bytes
 *     0  magic          8 bytes "KVFONTS\0"
 *     8  version        u16 = 1 (a reader refuses any other)
 *    10  header_size    u16 = 32
 *    12  entry_size     u16 = 64
 *    14  font_count     u16, 1..GFX_FONT_PACK_MAX
 *    16  file_size      u32 = the file's size
 *    20  directory      u32 = 32: where the font entries start
 *    24  data           u32 = 32 + 64 * font_count: where the data starts
 *    28  reserved       u32 = 0
 *
 *   one entry per font, 64 bytes
 *     0  family         24 bytes: printable ASCII, '\0'-ended and padded
 *    24  style          u8: 0 Sans, 1 Sans Bold, 2 Mono, 3 Display (enum
 *                       gfx_font_style)
 *    25  flags          u8: bit 0 = monospace; bit 1 = wide tops
 *                       (GFX_FONT_PACK_WIDE_TOP, below); the others 0
 *    26  size           u16, 1..1024: nominal size in pixels
 *    28  ascent         i16, 0..1024: top of the line to the baseline
 *    30  descent        i16, 0..1024: baseline to the bottom of the line
 *    32  line_height    i16 = ascent + descent, at least 1
 *    34  glyph_count    u16, 1..GFX_FONT_PACK_MAX_GLYPHS
 *    36  fallback       u16 < glyph_count: the glyph drawn for a character
 *                       the font doesn't have ('?')
 *    38  reserved       u16 = 0
 *    40  glyphs         u32, a multiple of 4: glyph_count glyph records
 *    44  latin1         u32, a multiple of 2: 256 u16, the glyph of each
 *                       of U+0000-U+00FF, or 0xFFFF for none
 *    48  bitmaps        u32: where the coverage bitmaps start
 *    52  bitmaps_size   u32: their length
 *    56  reserved       8 bytes = 0
 *
 *   a glyph record, 16 bytes (exactly struct gfx_glyph, so the table is
 *   used where it lies in the mapped file)
 *     0  codepoint      u32, at most U+10FFFF; strictly increasing
 *     4  advance        u16: pen movement after it, in 1/16 pixels
 *     6  left, top      i8, i8: where the bitmap goes from the pen
 *     8  width, height  u8, u8: the bitmap's size in pixels
 *    10  wide top       i16: 0; in a font with wide tops, the glyph's top
 *                       (-1024..1024), and `top` above is it clamped to
 *                       -128..127
 *    12  offset         u32: where its bitmap starts in the font's bitmaps
 *
 *   WIDE TOPS (31 December 2026). `top` is a byte, so a glyph that starts
 *   more than 127 pixels below the top of its line - any glyph low in a
 *   line of very large type, a '.' at 180 pixels - can't be stored in it.
 *   A font with such a glyph sets flag bit 1 and gives every glyph's top
 *   in the record's two spare bytes as well (gfx_glyph_top reads it).
 *   make_font.py sets the flag only for a font that needs it, so a file
 *   without such a font stays what every reader from before accepts (a
 *   reader that doesn't know the flag refuses the whole file).
 *
 *   a bitmap: width x height coverage values, 4 bits each (0 background,
 *   15 fully covered), two per byte, the first in the high nibble, rows one
 *   after the other: (width * height + 1) / 2 bytes.
 *
 * There is no kerning: the fonts are drawn glyph by glyph (as before). A
 * later version that adds a kerning table bumps `version`.
 *
 * WHAT A READER CHECKS (gfx_font_pack_parse; the file is input - damaged,
 * or written by someone hostile - so nothing in it is trusted before it
 * is checked, and a refusal says why):
 *   - the header as above, the file exactly file_size bytes long;
 *   - each entry's numbers in their ranges, its reserved bytes 0, no two
 *     fonts of the same style and size;
 *   - each table inside the file, after the directory, aligned;
 *   - every glyph's bitmap inside its font's bitmaps (64-bit sums, so no
 *     sum wraps), code points strictly increasing, reserved fields 0 (in
 *     a font with wide tops: each wide top in range, its byte `top` the
 *     same top clamped);
 *   - the latin1 table and the glyphs agreeing both ways: an entry names
 *     a glyph with that very code point, and every glyph below U+0100 is
 *     in the table.
 * What passes can be drawn without another check: every index the
 * drawing code takes from the font is below a count copied out of the
 * file, every bitmap lies inside the file.
 */
#ifndef GFX_FONTPACK_H
#define GFX_FONTPACK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "gfx/font.h"

#define GFX_FONT_PACK_MAGIC        "KVFONTS"       /* + its '\0': 8 bytes */
#define GFX_FONT_PACK_VERSION      1
#define GFX_FONT_PACK_HEADER_SIZE  32
#define GFX_FONT_PACK_ENTRY_SIZE   64
#define GFX_FONT_PACK_GLYPH_SIZE   16
#define GFX_FONT_PACK_MAX          32              /* fonts in one file    */
#define GFX_FONT_PACK_MAX_GLYPHS   4096            /* glyphs in one font   */
#define GFX_FONT_PACK_MAX_BYTES    (16u * 1024 * 1024)
#define GFX_FONT_PACK_FAMILY_MAX   24
#define GFX_FONT_PACK_MONOSPACE    1u              /* entry flags          */
#define GFX_FONT_PACK_WIDE_TOP     2u
#define GFX_FONT_PACK_TOP_MAX      1024            /* a wide top's range   */

/* The file the library loads its fonts from. */
#define GFX_FONT_PACK_PATH "/res/fonts/fonts.kfp"
/* The Display style (big clock digits) lives in a file of its own, so
 * fonts.kfp stays what every older reader accepts: a program built with
 * an SDK from before the Display style refuses a whole file with a style
 * it doesn't know (Legion, 15 December 2026: the video app fell back to
 * the built-in fonts). Only a program asking for Display opens this. */
#define GFX_FONT_DISPLAY_PACK_PATH "/res/fonts/display.kfp"
#define GFX_FONT_DISPLAY_MAX 8                     /* fonts read from it   */

/* One font read from a pack: a struct gfx_font whose tables point into
 * the file's bytes, and what the file says about it. */
struct gfx_font_pack_font {
    struct gfx_font font;           /* font.family points at family[]    */
    enum gfx_font_style style;
    char family[GFX_FONT_PACK_FAMILY_MAX];
};

/* Why a pack was refused: a fixed text, and where (-1: not one font). */
struct gfx_font_pack_problem {
    const char *what;
    int32_t font;                   /* entry number, or -1               */
    int32_t glyph;                  /* glyph number in it, or -1         */
};

/*
 * Check the `size` bytes at `data` (4-byte aligned: a mapping or a malloc
 * block) and describe its fonts in out[0..*count) (`capacity` entries).
 * Returns true if the whole file is good; false, with *problem filled in
 * and *count 0, if anything in it is wrong - a file with one bad font is
 * damaged, and none of it is used. Reads only inside [data, data + size),
 * whatever the bytes are. The fonts point into `data`, which must stay
 * mapped, and unchanged, while they are used.
 */
bool gfx_font_pack_parse(const void *data, size_t size, struct gfx_font_pack_font *out,
                         size_t capacity, size_t *count, struct gfx_font_pack_problem *problem);

/* ------------------------------------------------- the loader (fonts.c) -- */

/* Where this program's fonts came from. */
struct gfx_font_status {
    bool loaded;                    /* the pack was read and is in use    */
    bool tried;                     /* a font was asked for: it was tried */
    uint32_t fonts;                 /* fonts the pack has                 */
    uint32_t fallbacks;             /* sizes asked for that the pack
                                     * didn't have (the built-in was used) */
    size_t bytes;                   /* the file's size                    */
    char why[96];                   /* not loaded: why ("" if loaded)     */
};

void gfx_font_status(struct gfx_font_status *out);

/* For tests (gfxtest): forget the fonts loaded so far and load them from
 * `path` (NULL: the usual file) at the next request. Not for programs:
 * the fonts come from the boot image, whose files the boot checked. */
void gfx_font_use_path(const char *path);

/*
 * For tests: read a pack from `path` with the loader's own code (open,
 * map read-only, parse) into out[] without touching this program's fonts.
 * Returns the number of fonts, or 0 with `why` set. On success *mapping
 * and *mapping_size are the mapping, for gfx_font_pack_unmap.
 */
size_t gfx_font_pack_open(const char *path, struct gfx_font_pack_font *out, size_t capacity,
                          void **mapping, size_t *mapping_size, char *why, size_t why_size);
void gfx_font_pack_unmap(void *mapping, size_t mapping_size);

/* The built-in fonts used when the pack can't be (see fonts.c). */
const struct gfx_font *gfx_font_builtin(enum gfx_font_style style);

#endif
