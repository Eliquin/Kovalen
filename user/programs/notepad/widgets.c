/*
 * widgets.c - the document font at each zoom step.
 *
 * The controls Notepad draws - the menus, the buttons, the slim scroll
 * bars, the one-line fields of its dialogs and find bar - come from the
 * shared library look/look.h, the desktop's dark, flat Pantheon look, so
 * Notepad matches the other apps and the window frame around it; what
 * the keys do in a field is look/edit.h's (it began here).
 */
#include "notepad.h"

struct fonts fonts;

/* ------------------------------------------------------------- the zoom -- */

/*
 * The document font comes in these sizes, all JetBrains Mono from the
 * font file (/res/fonts/fonts.kfp): 14 and 16 are the sizes every program
 * gets from gfx_font_get, 12, 20 and 24 are there for Notepad's zoom
 * (gfx_font_exact). Real sizes, not scaled pictures: the letters stay
 * sharp at every zoom step. Without the font file every step is the
 * built-in Mono 14 (the zoom then changes nothing, but text stays
 * readable).
 */
const int32_t zoom_sizes[ZOOM_STEPS] = { 12, 14, 16, 20, 24 };

int32_t fonts_set_text_size(int32_t size)
{
    int best = 0;
    for (int i = 1; i < ZOOM_STEPS; i++) {
        int32_t d = zoom_sizes[i] - size, d_best = zoom_sizes[best] - size;
        if ((d < 0 ? -d : d) < (d_best < 0 ? -d_best : d_best))
            best = i;
    }
    size = zoom_sizes[best];
    fonts.text = gfx_font_exact(GFX_FONT_MONO, size);
    /* One cell = the advance of a space (fonts measure in 1/16 pixels),
     * rounded up so neighbouring letters never touch. */
    fonts.cell = (gfx_font_glyph(fonts.text, ' ')->advance + 15) / 16;
    if (fonts.cell < 1)
        fonts.cell = 1;
    fonts.line = fonts.text->line_height + LINE_GAP;
    return size;
}
