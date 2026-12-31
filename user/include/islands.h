/*
 * islands.h - where the notification islands go, and how they move
 * (K1310; docs/NOTIFICATIONS.md). Pure arithmetic, no drawing and no
 * system calls, so the host test (tests/host/islands_test.c) can check
 * every edge, corner and distance; the desktop (desktop/notify.c,
 * desktop/micpill.c) draws what it says.
 *
 *              panel (the anchor edge)
 *     ===========================================
 *                    | distance (0-48 px, the setting)
 *           +-------------------------+
 *           |  island 0 (nearest)     |   the privacy island, if up,
 *           +-------------------------+   else the newest notification
 *                    | ISLAND_GAP
 *           +-------------------------+
 *           |  island 1               |
 *           +-------------------------+
 *
 * An island sits `distance` from its anchor edge (the work area's: the
 * panel's or the taskbar's inner edge, or the screen's edge where there
 * is no panel), the next one ISLAND_GAP further from the edge, and so
 * on. Along the edge it is at the start, the centre or the end; a corner
 * keeps ISLAND_MARGIN from the other screen edge. A side edge (a left or
 * right panel) stacks downwards from the top (START), ISLAND_MARGIN under
 * the work area's top: the islands' order then reads top to bottom as it
 * does under a top panel, and a stack that grows never moves the ones
 * already up (a centred stack would jump at every arrival).
 */
#ifndef KOVALEN_ISLANDS_H
#define KOVALEN_ISLANDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "desktop_prefs.h"

#define ISLANDS_SHOWN   3       /* the owner: at most 3 up, the privacy one too */
#define ISLAND_GAP      8       /* px between two islands                       */
#define ISLAND_MARGIN   12      /* px from the screen side, for a corner        */

enum island_edge { ISLAND_EDGE_TOP, ISLAND_EDGE_BOTTOM, ISLAND_EDGE_LEFT, ISLAND_EDGE_RIGHT };
enum island_align { ISLAND_ALIGN_START, ISLAND_ALIGN_CENTER, ISLAND_ALIGN_END };

struct island_spot {
    enum island_edge  edge;     /* the anchor edge the islands come from      */
    enum island_align align;    /* along it: left/top, centre, right/bottom   */
};

struct island_box {
    int32_t x, y, w, h;
};

/* The spot for a position setting; `follow` is the edge the panel or the
 * taskbar is on (used by PREFS_POPUP_FOLLOW only): top or bottom -> its
 * centre, left or right -> its top (START). */
struct island_spot island_spot_for(enum prefs_popup_position position, enum island_edge follow);

/* Lay out `n` islands (n <= ISLANDS_SHOWN; [0] nearest the edge) of
 * sizes w[i] x h[i] in the work area `work` at `spot`, `distance` px from
 * the edge (pulled into 0..PREFS_POPUP_DISTANCE_MAX). Widths are cut to
 * the work area less two margins (at least 1); heights are kept. Returns
 * n, or 0 (nothing laid out) for n out of range or an empty work area. */
int island_layout(struct island_box work, struct island_spot spot, int32_t distance,
                  const int32_t *w, const int32_t *h, int n, struct island_box *out);

/* Where an arriving island starts its slide: `to` moved towards the
 * anchor edge by its own size and the distance, so it comes out from
 * under the panel (the desktop clips islands to the work area). */
struct island_box island_entry(struct island_box to, enum island_edge edge, int32_t distance);

/* The box at `elapsed` ms of a `motion` ms move from `from` to `to`
 * (eased out: fast, then settling). motion 0 (reduce motion, or a theme
 * without motion) or elapsed >= motion: `to`. */
struct island_box island_moving(struct island_box from, struct island_box to, uint64_t elapsed,
                                uint32_t motion);

/* A live progress island's line (K1310 step 2): "64% · 3 min left",
 * "Working… · 40 s left", then " · " and `body` when it has one
 * (progress per mille 0..1000, or 0xFFFE busy; seconds_left 0xFFFFFFFF
 * for unknown, else "N s left" under a minute, "N min left" (rounded up)
 * under an hour, "N h M min left" after). Always '\0'-ended in `size`
 * (> 0), cut on a whole letter. */
void island_progress_line(uint16_t progress, uint32_t seconds_left, const char *body, char *out,
                          size_t size);

/* The ring's sweep for progress per mille: 0..1000 of a full turn
 * (busy: the turning quarter is the desktop's). */
static inline uint32_t island_ring_sweep(uint16_t progress)
{
    return progress > 1000 ? 1000 : progress;
}

/* ---------------------------------------- the media island (step 3) -- */

/* Where a session is now: `position` (ms) as its program last said it,
 * moved on by `since` ms while it plays, never past a known `length`
 * (0: unknown, a stream - only the cap of a week). */
uint32_t island_media_position(uint32_t position, uint32_t length, bool playing, uint64_t since);

/* A time as a player shows it: "0:07", "3:34", "1:02:03" (hours past 59
 * minutes). Always '\0'-ended in `size` (> 0). */
void island_media_time(uint32_t ms, char *out, size_t size);

/* Is the media island wanted for a session in `state` (1 playing, 2
 * paused, 3 stopped; protocol.h WM_MEDIA_*) that stopped playing
 * `paused_for` ms ago, `keep` ms the paused grace: playing always, paused
 * only within the grace, stopped never. (The X, the switch and a full
 * screen are the desktop's own, beside this.) */
bool island_media_wanted(uint8_t state, uint64_t paused_for, uint64_t keep);

/* Where a press at x on a progress line from x0 that is w wide puts a
 * track of `length` ms (clamped to the line's ends; 0 for an unknown
 * length or an empty line). */
uint32_t island_media_seek_at(int32_t x, int32_t x0, int32_t w, uint32_t length);

#endif
