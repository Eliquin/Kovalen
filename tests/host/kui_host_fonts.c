/*
 * kui_host_fonts.c - fonts for Kovalen UI's host tests and fuzzer, read
 * from res/fonts/fonts.kfp without the system's font loader (user/gfx/
 * fonts.c maps the file through Kovalen's system calls). The rule for
 * picking a size is fonts.c's: the nearest size of that style.
 */
#include <stdio.h>
#include <stdlib.h>
#include "gfx/font.h"
#include "gfx/fontpack.h"

static struct gfx_font_pack_font pack[GFX_FONT_PACK_MAX];
static size_t pack_count;

const struct gfx_font *gfx_font_get(enum gfx_font_style style, int32_t size)
{
    const struct gfx_font *best = NULL;
    int32_t best_gap = 1 << 30;
    for (size_t i = 0; i < pack_count; i++) {
        if (pack[i].style != style)
            continue;
        int32_t gap = abs(pack[i].font.size - size);
        if (gap < best_gap) {
            best_gap = gap;
            best = &pack[i].font;
        }
    }
    if (best == NULL) {
        fprintf(stderr, "kui host fonts: no font of style %d (call kui_host_fonts first)\n",
                (int)style);
        abort();
    }
    return best;
}

const struct gfx_font *gfx_font_exact(enum gfx_font_style style, int32_t size)
{
    return gfx_font_get(style, size);
}

/* A test's switch: the Display faces as if /res/fonts/display.kfp were
 * missing (the login screens' fallback is checked with it). */
static bool forget_display;

void kui_host_fonts_forget_display(bool forget)
{
    forget_display = forget;
}

/* fonts.c's exact lookup: that style and size, or NULL. */
const struct gfx_font *gfx_font_find(enum gfx_font_style style, int32_t size)
{
    if (forget_display && style == GFX_FONT_DISPLAY)
        return NULL;
    for (size_t i = 0; i < pack_count; i++)
        if (pack[i].style == style && pack[i].font.size == size)
            return &pack[i].font;
    return NULL;
}

/* Read the font file; false with a message if it can't be used. A
 * second call adds that file's fonts to the first's (the login test reads
 * fonts.kfp, then display.kfp). */
bool kui_host_fonts(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        perror(path);
        return false;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long size = ftell(f);
    if (size <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
    void *data = malloc((size_t)size);       /* kept: the fonts point into it */
    if (data == NULL || fread(data, 1, (size_t)size, f) != (size_t)size) {
        fprintf(stderr, "kui host fonts: can't read %s\n", path);
        fclose(f);
        free(data);
        return false;
    }
    fclose(f);
    struct gfx_font_pack_problem p = { 0 };
    size_t got = 0;
    if (!gfx_font_pack_parse(data, (size_t)size, pack + pack_count, GFX_FONT_PACK_MAX - pack_count,
                             &got, &p)) {
        fprintf(stderr, "kui host fonts: %s refused: %s\n", path, p.what);
        free(data);
        return false;
    }
    pack_count += got;
    return true;
}
