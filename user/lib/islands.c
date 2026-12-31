/*
 * islands.c - the notification islands' places and moves (islands.h has
 * the rules and the picture). Pure: the host test checks it with
 * -Wall -Wextra -Werror and ASan/UBSan (make islands-host-test).
 */
#include "islands.h"

struct island_spot island_spot_for(enum prefs_popup_position position, enum island_edge follow)
{
    switch (position) {
    case PREFS_POPUP_TOP_CENTER:    return (struct island_spot){ ISLAND_EDGE_TOP, ISLAND_ALIGN_CENTER };
    case PREFS_POPUP_TOP_LEFT:      return (struct island_spot){ ISLAND_EDGE_TOP, ISLAND_ALIGN_START };
    case PREFS_POPUP_TOP_RIGHT:     return (struct island_spot){ ISLAND_EDGE_TOP, ISLAND_ALIGN_END };
    case PREFS_POPUP_BOTTOM_CENTER: return (struct island_spot){ ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_CENTER };
    case PREFS_POPUP_BOTTOM_LEFT:   return (struct island_spot){ ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_START };
    case PREFS_POPUP_BOTTOM_RIGHT:  return (struct island_spot){ ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_END };
    case PREFS_POPUP_FOLLOW:
    case PREFS_POPUP_POSITIONS:
        break;
    }
    switch (follow) {
    case ISLAND_EDGE_BOTTOM: return (struct island_spot){ ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_CENTER };
    case ISLAND_EDGE_LEFT:   return (struct island_spot){ ISLAND_EDGE_LEFT, ISLAND_ALIGN_START };
    case ISLAND_EDGE_RIGHT:  return (struct island_spot){ ISLAND_EDGE_RIGHT, ISLAND_ALIGN_START };
    case ISLAND_EDGE_TOP:    break;
    }
    return (struct island_spot){ ISLAND_EDGE_TOP, ISLAND_ALIGN_CENTER };
}

/* Where something `size` long goes along a stretch [start, start+room)
 * for `align`, ISLAND_MARGIN from the ends it is pushed against. */
static int32_t along(int32_t start, int32_t room, int32_t size, enum island_align align)
{
    switch (align) {
    case ISLAND_ALIGN_START: return start + ISLAND_MARGIN;
    case ISLAND_ALIGN_END:   return start + room - ISLAND_MARGIN - size;
    case ISLAND_ALIGN_CENTER: break;
    }
    return start + (room - size) / 2;
}

int island_layout(struct island_box work, struct island_spot spot, int32_t distance,
                  const int32_t *w, const int32_t *h, int n, struct island_box *out)
{
    if (n <= 0 || n > ISLANDS_SHOWN || work.w <= 0 || work.h <= 0)
        return 0;
    if (distance < 0)
        distance = 0;
    if (distance > (int32_t)PREFS_POPUP_DISTANCE_MAX)
        distance = (int32_t)PREFS_POPUP_DISTANCE_MAX;
    int32_t widest = work.w - 2 * ISLAND_MARGIN;
    if (widest < 1)
        widest = 1;
    /* a side stack as a whole: its height, for CENTER and END */
    int32_t total = 0;
    for (int i = 0; i < n; i++)
        total += (h[i] > 0 ? h[i] : 0) + (i > 0 ? ISLAND_GAP : 0);
    int32_t run = 0;                    /* how far from the first's place */
    for (int i = 0; i < n; i++) {
        int32_t bw = w[i] < 1 ? 1 : w[i] > widest ? widest : w[i];
        int32_t bh = h[i] < 0 ? 0 : h[i];
        struct island_box b = { 0, 0, bw, bh };
        switch (spot.edge) {
        case ISLAND_EDGE_TOP:
            b.x = along(work.x, work.w, bw, spot.align);
            b.y = work.y + distance + run;
            break;
        case ISLAND_EDGE_BOTTOM:
            b.x = along(work.x, work.w, bw, spot.align);
            b.y = work.y + work.h - distance - run - bh;
            break;
        case ISLAND_EDGE_LEFT:
        case ISLAND_EDGE_RIGHT:
            b.x = spot.edge == ISLAND_EDGE_LEFT ? work.x + distance
                                                : work.x + work.w - distance - bw;
            b.y = along(work.y, work.h, total, spot.align) + run;
            break;
        }
        run += bh + ISLAND_GAP;
        out[i] = b;
    }
    return n;
}

struct island_box island_entry(struct island_box to, enum island_edge edge, int32_t distance)
{
    if (distance < 0)
        distance = 0;
    switch (edge) {
    case ISLAND_EDGE_TOP:    to.y -= to.h + distance; break;
    case ISLAND_EDGE_BOTTOM: to.y += to.h + distance; break;
    case ISLAND_EDGE_LEFT:   to.x -= to.w + distance; break;
    case ISLAND_EDGE_RIGHT:  to.x += to.w + distance; break;
    }
    return to;
}

/* a + (b - a) * f / 1024, rounded towards b's side evenly */
static int32_t step(int32_t a, int32_t b, int64_t f)
{
    int64_t d = (int64_t)b - a;
    return (int32_t)(a + (d * f + (d >= 0 ? 512 : -512)) / 1024);
}

struct island_box island_moving(struct island_box from, struct island_box to, uint64_t elapsed,
                                uint32_t motion)
{
    if (motion == 0 || elapsed >= motion)
        return to;
    /* ease-out cubic: 1 - (1 - t)^3, in 1/1024ths (integers: no float in
     * the desktop's hot path, and the same answer on the host) */
    int64_t t = (int64_t)(elapsed * 1024u / motion);
    int64_t u = 1024 - t;
    int64_t f = 1024 - u * u / 1024 * u / 1024;
    struct island_box b = {
        step(from.x, to.x, f), step(from.y, to.y, f), step(from.w, to.w, f), step(from.h, to.h, f),
    };
    return b;
}
