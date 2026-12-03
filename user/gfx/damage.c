/*
 * damage.c - the dirty-rectangle list. See damage.h.
 *
 * The list keeps one promise: its rectangles never overlap. A new
 * rectangle that overlaps (or nearly touches) one already in the list is
 * merged with it, and the merged one is checked again against the rest,
 * until nothing overlaps. So presenting the list never copies a pixel
 * twice, and "area" is simply the sum.
 */
#include "gfx/damage.h"

/* Rectangles closer than this are merged: presenting two rectangles a few
 * pixels apart costs more (two calls, two loops) than the strip between. */
#define MERGE_GAP 8

void gfx_damage_init(struct gfx_damage *d, struct gfx_rect bounds)
{
    d->bounds = bounds;
    d->count = 0;
}

void gfx_damage_clear(struct gfx_damage *d)
{
    d->count = 0;
}

void gfx_damage_all(struct gfx_damage *d)
{
    d->count = 0;
    if (!gfx_rect_empty(d->bounds))
        d->rects[d->count++] = d->bounds;
}

/* True if a and b overlap or are within MERGE_GAP of each other. */
static bool near(struct gfx_rect a, struct gfx_rect b)
{
    return gfx_rect_overlaps(gfx_rect_inset(a, MERGE_GAP), b);
}

static void remove_at(struct gfx_damage *d, uint32_t i)
{
    d->rects[i] = d->rects[--d->count];
}

/* Join the two rectangles whose union adds the least extra area. */
static void merge_cheapest(struct gfx_damage *d)
{
    uint32_t best_i = 0, best_j = 1;
    uint64_t best = UINT64_MAX;
    for (uint32_t i = 0; i < d->count; i++) {
        for (uint32_t j = i + 1; j < d->count; j++) {
            struct gfx_rect u = gfx_rect_union(d->rects[i], d->rects[j]);
            uint64_t waste = gfx_rect_area(u) - gfx_rect_area(d->rects[i]) -
                             gfx_rect_area(d->rects[j]);
            /* (The two never overlap, so this can't underflow.) */
            if (waste < best) {
                best = waste;
                best_i = i;
                best_j = j;
            }
        }
    }
    struct gfx_rect u = gfx_rect_union(d->rects[best_i], d->rects[best_j]);
    remove_at(d, best_j);           /* j > i: removing j keeps i's place */
    remove_at(d, best_i);
    gfx_damage_add(d, u);           /* may swallow others; never overflows */
}

void gfx_damage_add(struct gfx_damage *d, struct gfx_rect r)
{
    r = gfx_rect_intersect(r, d->bounds);
    if (gfx_rect_empty(r))
        return;
    /* Merge with everything near it, repeating since the grown rectangle
     * may now reach rectangles it didn't before. */
    bool merged = true;
    while (merged) {
        merged = false;
        for (uint32_t i = 0; i < d->count; i++) {
            if (near(d->rects[i], r)) {
                r = gfx_rect_union(r, d->rects[i]);
                remove_at(d, i);
                merged = true;
                break;
            }
        }
    }
    d->rects[d->count++] = r;
    if (d->count == GFX_DAMAGE_MAX)
        merge_cheapest(d);
}

uint64_t gfx_damage_area(const struct gfx_damage *d)
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < d->count; i++)
        total += gfx_rect_area(d->rects[i]);
    return total;
}
