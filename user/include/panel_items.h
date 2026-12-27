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
    PANEL_ITEM_TRANSFERS,               /* TR3: shown while jobs are active */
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

/* ----------------------------------------------------- the panel's shape --
 * (shell stage 3) Where the panel is and how big, in [panel]:
 *
 *   position = top        top, bottom, left or right
 *   height   = 28         its thickness along the top or bottom, px
 *   width    = 56         its width at the left or right, px
 *   locked   = true       a locked panel can't be resized by dragging
 *                         its inner edge (Settings changes it either way)
 *   autohide = false      it hides at its edge; touching the edge brings it
 *   gap      = 4          px between the panel and what opens from it
 *                         (its drop-downs); 0 = touching
 *   kovalen_look = false  (K570) a maximized app's menu bar and window
 *                         buttons move into the panel, its title bar goes;
 *                         only with the panel at the top (kept, but not
 *                         used, at another edge). Read by the caller.
 *
 * Out-of-range numbers are pulled into range, an unknown position is
 * the top: never an error, as the items above. */
enum panel_edge { PANEL_EDGE_TOP, PANEL_EDGE_BOTTOM, PANEL_EDGE_LEFT, PANEL_EDGE_RIGHT,
                  PANEL_EDGES };
#define PANEL_SIZE_MAX       500        /* the owner's limit, both ways      */
#define PANEL_HEIGHT_MIN     28         /* one line of text                  */
#define PANEL_HEIGHT_DEFAULT 28
#define PANEL_WIDTH_MIN      48         /* one icon and room round it        */
#define PANEL_WIDTH_DEFAULT  56
#define PANEL_WIDTH_LABELS   160        /* from here, labels beside the icons */
#define PANEL_GAP_MAX        32
#define PANEL_GAP_DEFAULT    4

struct panel_shape {
    enum panel_edge edge;
    int32_t         height, width;      /* each in its own range             */
    bool            locked, autohide;
    int32_t         gap;
    bool            kovalen_look;       /* the setting; see panel_shape_look */
};

void panel_shape_read(struct panel_shape *s, const char *position, int64_t height,
                      int64_t width, bool locked, bool autohide, int64_t gap);
const char *panel_edge_name(enum panel_edge edge);   /* "top" ... */
static inline bool panel_edge_vertical(enum panel_edge edge)
{
    return edge == PANEL_EDGE_LEFT || edge == PANEL_EDGE_RIGHT;
}
/* Its thickness now: the height along the top or bottom, else the width. */
static inline int32_t panel_shape_thickness(const struct panel_shape *s)
{
    return panel_edge_vertical(s->edge) ? s->width : s->height;
}
/* Kovalen Look is in use: on, and the panel at the top. */
static inline bool panel_shape_look(const struct panel_shape *s)
{
    return s->kovalen_look && s->edge == PANEL_EDGE_TOP;
}
/* A size dragged to `px`, pulled into the edge's range. */
int32_t panel_size_clamp(enum panel_edge edge, int64_t px);

#endif
