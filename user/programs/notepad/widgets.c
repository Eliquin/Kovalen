/*
 * widgets.c - the document font at each zoom step and scale.
 *
 * Everything around the text - menus, find bar, status bar, dialogs - is
 * Kovalen UI's (ui.c), so it follows the person's theme, text size and
 * scale like every other app. The text itself is drawn by view.c in a
 * monospaced font, chosen here.
 */
#include "notepad.h"

struct fonts fonts = { .scale = 100 };

/* ------------------------------------------------------------- the zoom -- */

/*
 * The document font comes in these sizes, all JetBrains Mono from the
 * font file (/res/fonts/fonts.kfp): 14 and 16 are the sizes every program
 * gets from gfx_font_get, 12, 20 and 24 are there for Notepad's zoom
 * (gfx_font_exact). Real sizes, not scaled pictures: the letters stay
 * sharp at every zoom step. At a window scale other than 100 % the zoom
 * step is scaled and the nearest of these sizes is drawn (14 at 150 %
 * is 21: the 20 is used). Without the font file every step is the
 * built-in Mono 14 (the zoom then changes nothing, but text stays
 * readable).
 */
const int32_t zoom_sizes[ZOOM_STEPS] = { 12, 14, 16, 20, 24 };

static int nearest_step(int32_t size)
{
    int best = 0;
    for (int i = 1; i < ZOOM_STEPS; i++) {
        int32_t d = zoom_sizes[i] - size, d_best = zoom_sizes[best] - size;
        if ((d < 0 ? -d : d) < (d_best < 0 ? -d_best : d_best))
            best = i;
    }
    return best;
}

int32_t fonts_nearest_size(int32_t size)
{
    return zoom_sizes[nearest_step(size)];
}

int32_t np_px(int32_t points)
{
    return (int32_t)(((int64_t)points * fonts.scale + 50) / 100);
}

int32_t fonts_set_text_size(int32_t size, uint32_t scale)
{
    fonts.scale = scale >= 50 && scale <= 400 ? scale : 100;
    size = zoom_sizes[nearest_step(size)];
    int32_t pixels = zoom_sizes[nearest_step(np_px(size))];
    fonts.text = gfx_font_exact(GFX_FONT_MONO, pixels);
    /* One cell = the advance of a space (fonts measure in 1/16 pixels),
     * rounded up so neighbouring letters never touch. */
    fonts.cell = (gfx_font_glyph(fonts.text, ' ')->advance + 15) / 16;
    if (fonts.cell < 1)
        fonts.cell = 1;
    fonts.line = fonts.text->line_height + np_px(LINE_GAP);
    return size;
}
