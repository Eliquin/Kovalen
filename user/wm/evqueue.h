/*
 * evqueue.h - which event a full wm event queue gives up (evqueue.c; the
 * library's own, used by wm.c's push_event; audit 15).
 *
 * The library keeps WM_EVENT queue entries (wm.c EVENT_QUEUE) for the
 * program. When a program falls that far behind, something must go. What
 * goes is chosen by rank, the least worth keeping first and the oldest of
 * a rank first:
 *
 *   0 PASSING   a pointer move, a key repeat, a frame callback, a drag
 *               moving: the next one says as much;
 *   1 ORDINARY  a key press, a click, a wheel, a tray click, a window-list
 *               change (a lost one is told: WM_CHANGE_LIST_AGAIN), the
 *               settings, a menu bar change...;
 *   2 STATE     what comes once and changes the program's state for good:
 *               the person's close, a key's or a button's release, focus,
 *               shown or minimized, a resize, the desktop gone, a drop, a
 *               drag's end, a snip, an island's event - losing one leaves a
 *               close unheard, a key held, a drop undone;
 *   3 ANSWER    the file chooser's answers (they may carry a handle and
 *               come once): never given up.
 *
 * Pure: the host check (tests/host/wm_queue_test.c) runs it.
 */
#ifndef WM_EVQUEUE_H
#define WM_EVQUEUE_H

#include <stdint.h>

#include "wm/wm.h"

enum { WM_RANK_PASSING, WM_RANK_ORDINARY, WM_RANK_STATE, WM_RANK_ANSWER };

/* The rank of one event (above). */
int wm_event_rank(const struct wm_event *e);

/*
 * The queue is full (`count` ranks, oldest first) and an event of rank
 * `incoming` arrives: the index of the queued event to give up, or -1 to
 * give up the incoming one (nothing queued ranks below it, or every
 * queued one is an answer). The oldest of the lowest rank goes, as long
 * as it ranks no higher than the incoming one; an answer never goes.
 */
int wm_event_drop_pick(const uint8_t *ranks, unsigned count, int incoming);

#endif
