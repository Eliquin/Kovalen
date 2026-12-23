/*
 * panel_items.h - the Pantheon panel's items: which there are, where
 * each sits, and which the person has hidden (shell stage 2).
 *
 * The panel has three zones: the start (left), the centre and the end
 * (right). Each item - Applications, the open apps, the clock, the tray,
 * the keyboard layout, the power menu, the battery, the network, the
 * sound, the notifications bell, the show-desktop strip - belongs to one
 * zone at one place, and may be hidden. The person arranges them in
 * Settings > Personalization > Panel; the desktop draws what that says.
 * Both programs read and write it through these functions, so they
 * can't disagree on a name or on what a broken value means.
 *
 * THE KEYS ([panel] in the "desktop" settings domain, desktop.conf)
 *
 *   start  = "apps windows"        the items in each zone, in order from
 *   centre = "clock"               left to right, separated by spaces or
 *   end    = "tray keyboard power battery network volume bell desktop"
 *   hidden = ""                    items not shown
 *
 * READING IS FORGIVING, never failing: the values are outside data (the
 * person may edit the file by hand). An unknown name is skipped, so a
 * file written by a newer Kovalen with more items still loads; a name
 * given twice counts the first time; an item named nowhere - one added
 * in a later version, a widget - goes to the end of its own default
 * zone. An item that can't be hidden (Applications: without it a mouse
 * can't start anything) stays shown whatever "hidden" says.
 *
 * Room to grow: widgets, desktops and a timeline become new items here
 * (an id, a name, a default zone); nothing else in the format changes.
 */
#ifndef KOVALEN_PANEL_ITEMS_H
#define KOVALEN_PANEL_ITEMS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum panel_zone { PANEL_START, PANEL_CENTRE, PANEL_END, PANEL_ZONES };

enum panel_item {
    PANEL_ITEM_APPS, PANEL_ITEM_WINDOWS, PANEL_ITEM_CLOCK, PANEL_ITEM_TRAY,
    PANEL_ITEM_KEYBOARD, PANEL_ITEM_POWER, PANEL_ITEM_BATTERY, PANEL_ITEM_NETWORK,
    PANEL_ITEM_VOLUME, PANEL_ITEM_BELL, PANEL_ITEM_DESKTOP,
    PANEL_ITEM_COUNT                    /* add new items just before this */
};

struct panel_item_info {
    const char      *name;              /* in the file: "apps", "clock" ...  */
    const char      *title;             /* for people: "Applications"       */
    const char      *about;             /* one line: what it does           */
    enum panel_zone  zone;              /* where it goes by default         */
    bool             can_hide;
};

/* The item's facts; NULL for an id out of range. */
const struct panel_item_info *panel_item_info(int item);
/* The item named `name` (len bytes, not terminated), or -1. */
int panel_item_find(const char *name, size_t len);
const char *panel_zone_name(enum panel_zone zone);   /* "start" ... */

/* An arrangement: every item is in exactly one zone, once. */
struct panel_items {
    uint8_t count[PANEL_ZONES];
    uint8_t order[PANEL_ZONES][PANEL_ITEM_COUNT];
    bool    hidden[PANEL_ITEM_COUNT];
};

void panel_items_default(struct panel_items *p);
/* From the four keys' values (NULL = not set: that zone's default). */
void panel_items_read(struct panel_items *p, const char *start, const char *centre,
                      const char *end, const char *hidden);
/* A zone's value ("apps windows"), or with zone == PANEL_ZONES the
 * hidden list. 0, or -E2BIG if `size` is too small (out then empty). */
int panel_items_format(const struct panel_items *p, int zone, char *out, size_t size);
/* Where an item is: its zone and index there. */
void panel_items_where(const struct panel_items *p, int item, enum panel_zone *zone, int *index);
/* Move an item to `zone` at `index` (clamped; -1 = the end). 0, or
 * -EINVAL for an unknown item or zone. */
int panel_items_move(struct panel_items *p, int item, enum panel_zone zone, int index);
/* Show or hide. 0, -EINVAL (unknown), -EPERM (that item can't be hidden). */
int panel_items_set_hidden(struct panel_items *p, int item, bool hidden);
/* Shown: not hidden (or not hideable). */
bool panel_items_shown(const struct panel_items *p, int item);
/* Every item exactly once, counts in range: the invariant the functions
 * keep (for tests and assertions). */
bool panel_items_valid(const struct panel_items *p);

#endif
