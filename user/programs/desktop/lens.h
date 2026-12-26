/*
 * lens.h - the Magnifier's lens, the pure part (lens.c): where the lens
 * and the area it magnifies are for a pointer, and the drawing of the
 * magnified picture, its outline and its zoom label.
 *
 * Pure on purpose: no desktop state, no system calls, only rectangles and
 * pixels - so the host check (tests/host/lens_test.c) runs it with the
 * sanitizers over every size, zoom and pointer position, and the desktop
 * (magnify.c) only decides when to call it.
 */
#ifndef DESKTOP_LENS_H
#define DESKTOP_LENS_H

#include <stdbool.h>
#include <stdint.h>

#include "gfx/gfx.h"
#include "gfx/font.h"

/* The outline around the magnified picture, in pixels (the owner chose a
 * 2 px outline with a zoom label, 25 December 2026). */
#define LENS_LINE 2

/* Where the lens is for one pointer position. */
struct lens_place {
    struct gfx_rect frame;      /* the lens with its outline: all it covers */
    struct gfx_rect view;       /* the magnified picture inside the outline */
    struct gfx_rect source;     /* the part of the screen it magnifies      */
};

/* Place a lens of view size w x h (pixels; held inside the screen) with
 * zoom `zoom_pct` (100 = 1x .. 3200 = 32x) around pointer (px, py) on a
 * screen_w x screen_h screen. The lens is centred on the pointer and kept
 * on the screen; the source is centred on the pointer and kept on the
 * screen too. False (and nothing set) for a screen too small for any
 * lens or a zoom out of range. */
bool lens_place(int32_t screen_w, int32_t screen_h, int32_t px, int32_t py,
                int32_t w, int32_t h, uint32_t zoom_pct, struct lens_place *out);

/* The pixels lens_draw's source copy needs for a view of w x h at
 * zoom_pct (the largest source lens_place can choose for them). */
uint64_t lens_source_pixels(int32_t w, int32_t h, uint32_t zoom_pct);

/* "4x", "1.5x", "1.25x": the label for zoom_pct, into out (>= 8 bytes). */
void lens_zoom_text(uint32_t zoom_pct, char *out, uint32_t size);

/*
 * Draw the lens into `s` at p: the source - `src`, a copy of p->source's
 * pixels (p->source.w x p->source.h, row after row), taken from the
 * screen before the lens covered it - magnified into p->view (nearest
 * pixel: what a magnifier is for is seeing the pixels as they are), the
 * outline in `accent` and, when `font` is not NULL, the zoom label at the
 * view's bottom right in `on_accent` on `accent`. Drawing is clipped to
 * s's clip, as all of gfx.
 */
void lens_draw(struct gfx_surface *s, const struct lens_place *p, uint32_t zoom_pct,
               const uint32_t *src, uint32_t accent, uint32_t on_accent,
               const struct gfx_font *font);

#endif
