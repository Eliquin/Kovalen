/*
 * fetch_island.h - `fetch`'s download island (K1322): the progress of the
 * person's own download as a live island on the desktop, the same
 * progress island Transfers uses (wm.h LIVE ISLANDS; docs/NOTIFICATIONS.md
 * section 9): "Downloading NAME", the ring, how much of how much at what
 * rate, the time left, and Stop.
 *
 * Only the person's own fetches show one: not an agent's (the person
 * watches an agent through its records and the agents page, not through
 * pop-ups it can make by downloading), and not with -q. A download over
 * within FETCH_ISLAND_AFTER_MS pops nothing, as a quick copy doesn't.
 *
 * The decisions and the words are here, pure (no system call), so the
 * host check (tests/host/fetch_island_test.c) tests them and builds the
 * very message fetch sends with wm_island_build, checked by the desktop's
 * own rules (wm_island_check).
 */
#ifndef FETCH_ISLAND_H
#define FETCH_ISLAND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "wm/wm.h"

#define FETCH_ISLAND_ID       0u        /* fetch keeps one island           */
#define FETCH_ISLAND_AFTER_MS 1000u     /* a download over in a moment: none */
#define FETCH_ISLAND_EVERY_MS 500u      /* sent at most twice a second       */
#define FETCH_ISLAND_SLICE_MS 1000u     /* with an island, a read waits at
                                         * most this long before fetch looks
                                         * for the person's Stop again      */
#define FETCH_ISLAND_STOP     0u        /* the Stop button's index           */

/* May this run show an island at all? The person's own (`agent` false:
 * AGENT_SELF said the caller is no agent) and not quiet. */
bool fetch_island_allowed(bool quiet, bool agent);

/* Is it time to send the island (again)? Not before AFTER_MS of the
 * download; then at most every EVERY_MS (`sent_ms` 0: never sent). */
bool fetch_island_due(uint64_t started_ms, uint64_t sent_ms, uint64_t now_ms);

/* The island for `name` (the file's name; a path: its last part), with
 * `bytes` of `expected` (0: unknown) after `elapsed_ms`. The texts live in
 * *out, the island points at them. Always passes wm_island_check: a
 * name's controls and broken bytes become '?', a long name is cut at a
 * letter's start and ends with "...". */
struct fetch_island {
    struct wm_island island;
    char title[WM_ISLAND_TITLE_MAX];
    char body[WM_ISLAND_BODY_MAX];
};
void fetch_island_make(struct fetch_island *out, const char *name, uint64_t bytes,
                       uint64_t expected, uint64_t elapsed_ms);

/* "812 KB", "4.5 MB", "1.2 GB" (1024-based, one decimal from MB up). */
void fetch_island_size(char *out, size_t size, uint64_t bytes);

/* Did the person press Stop on our island? */
bool fetch_island_stop_pressed(const struct wm_island_event *e);

#endif
