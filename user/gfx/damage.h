/*
 * damage.h - remembering which parts of the screen changed.
 *
 * Copying a whole 1920x1080 frame to the screen is 8 MB of memory traffic
 * - wasteful when only a button changed. So programs note every rectangle
 * they redraw ("damage") and present only those (display_present takes a
 * list of rectangles). This is the "dirty rectangles" technique.
 *
 * The list is short on purpose (GFX_DAMAGE_MAX rectangles): rectangles
 * that overlap or nearly touch are merged as they come in, and if the list
 * still overflows, the two rectangles whose merge wastes the least area
 * are joined. So adding is cheap, the list never runs out, and the area
 * presented is never much more than what really changed.
 */
#ifndef GFX_DAMAGE_H
#define GFX_DAMAGE_H

#include "gfx/gfx.h"

#define GFX_DAMAGE_MAX 32

struct gfx_damage {
    struct gfx_rect bounds;                 /* everything is inside this   */
    struct gfx_rect rects[GFX_DAMAGE_MAX];
    uint32_t count;
};

/* Start empty; damage is limited to `bounds` (normally the whole screen). */
void gfx_damage_init(struct gfx_damage *d, struct gfx_rect bounds);

/* Forget everything (after presenting). */
void gfx_damage_clear(struct gfx_damage *d);

/* Note that r changed (cut to the bounds; empty rectangles are ignored). */
void gfx_damage_add(struct gfx_damage *d, struct gfx_rect r);

/* Everything changed. */
void gfx_damage_all(struct gfx_damage *d);

static inline bool gfx_damage_empty(const struct gfx_damage *d)
{
    return d->count == 0;
}

/* The total area of the list (overlaps can't occur: see damage.c). */
uint64_t gfx_damage_area(const struct gfx_damage *d);

#endif
