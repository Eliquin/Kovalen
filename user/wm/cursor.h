/*
 * cursor.h - the mouse pointer shapes.
 *
 * Small pixel-art pictures, drawn crisply (no smoothing) with a black
 * outline and white inside, like the classic Windows pointers - readable
 * on any background. Used by the desktop, and by the window library when
 * a program runs full screen without the desktop.
 */
#ifndef WM_CURSOR_H
#define WM_CURSOR_H

#include "gfx/gfx.h"

enum wm_cursor {
    WM_CURSOR_ARROW,
    WM_CURSOR_RESIZE_LR,        /* <->  left/right edge                  */
    WM_CURSOR_RESIZE_UD,        /* up/down edge                          */
    WM_CURSOR_RESIZE_NWSE,      /* top-left / bottom-right corner        */
    WM_CURSOR_RESIZE_NESW,      /* top-right / bottom-left corner        */
    WM_CURSOR_TEXT,             /* I-beam, over a text box               */
    WM_CURSOR_NONE,             /* no pointer: a film in full screen (K343) */
    WM_CURSOR_COUNT
};

/* The rectangle the pointer covers when its hot spot (the exact pixel it
 * points at) is at (x, y). */
struct gfx_rect wm_cursor_rect(enum wm_cursor cursor, int32_t x, int32_t y);

/* Draw it with its hot spot at (x, y) (clipped like any drawing). */
void wm_cursor_draw(struct gfx_surface *s, enum wm_cursor cursor, int32_t x, int32_t y);

#endif
