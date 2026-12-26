/*
 * panel_items.c - the Pantheon panel's items and their arrangement
 * (panel_items.h has the format and the rules).
 *
 * Pure: no system calls, no memory allocated, so the desktop, Settings
 * and the host test (tests/host/panel_items_test.c) run the same code.
 */
#include <string.h>
#ifdef PANEL_ITEMS_HOST
#include <errno.h>
#else
#include "kovalen.h"
#endif
#include "panel_items.h"

static const struct panel_item_info items[PANEL_ITEM_COUNT] = {
    [PANEL_ITEM_APPS]     = { "apps", "Applications", "Opens the apps, search and your account",
                              PANEL_START, false },
    [PANEL_ITEM_WINDOWS]  = { "windows", "Open apps", "The open windows, to switch between them",
                              PANEL_START, true },
    [PANEL_ITEM_CLOCK]    = { "clock", "Clock", "The date and time; opens the calendar",
                              PANEL_CENTRE, true },
    [PANEL_ITEM_TRAY]     = { "tray", "Background apps", "Apps that run without a window",
                              PANEL_END, true },
    [PANEL_ITEM_KEYBOARD] = { "keyboard", "Keyboard layout", "The layout in use; opens its settings",
                              PANEL_END, true },
    [PANEL_ITEM_POWER]    = { "power", "Power menu", "Brightness, lock, log off, restart, shut down",
                              PANEL_END, true },
    [PANEL_ITEM_BATTERY]  = { "battery", "Battery", "The charge and the power mode (when there is one)",
                              PANEL_END, true },
    [PANEL_ITEM_NETWORK]  = { "network", "Network", "Wi-Fi and Ethernet",
                              PANEL_END, true },
    [PANEL_ITEM_VOLUME]   = { "volume", "Sound", "The volume, and each app's",
                              PANEL_END, true },
    [PANEL_ITEM_BELL]     = { "bell", "Notifications", "The notifications you missed",
                              PANEL_END, true },
    [PANEL_ITEM_DESKTOP]  = { "desktop", "Show desktop", "The thin strip at the far end",
                              PANEL_END, true },
    [PANEL_ITEM_TRANSFERS] = { "transfers", "Transfers",
                               "Copies, moves and deletes while they run; opens their window",
                               PANEL_END, true },
};

/* The default order (left to right) of each zone. */
static const uint8_t default_start[] = { PANEL_ITEM_APPS, PANEL_ITEM_WINDOWS };
static const uint8_t default_centre[] = { PANEL_ITEM_CLOCK };
static const uint8_t default_end[] = {
    PANEL_ITEM_TRAY, PANEL_ITEM_KEYBOARD, PANEL_ITEM_POWER, PANEL_ITEM_BATTERY,
    PANEL_ITEM_NETWORK, PANEL_ITEM_VOLUME, PANEL_ITEM_TRANSFERS, PANEL_ITEM_BELL,
    PANEL_ITEM_DESKTOP,
};
_Static_assert(sizeof default_start + sizeof default_centre + sizeof default_end ==
               PANEL_ITEM_COUNT, "every item in a default zone");

const struct panel_item_info *panel_item_info(int item)
{
    return item >= 0 && item < PANEL_ITEM_COUNT ? &items[item] : NULL;
}

int panel_item_find(const char *name, size_t len)
{
    for (int i = 0; i < PANEL_ITEM_COUNT; i++)
        if (strlen(items[i].name) == len && memcmp(items[i].name, name, len) == 0)
            return i;
    return -1;
}

const char *panel_zone_name(enum panel_zone zone)
{
    static const char *const names[PANEL_ZONES] = { "start", "centre", "end" };
    return (unsigned)zone < PANEL_ZONES ? names[zone] : "?";
}

static bool is_space(char c)
{
    return c == ' ' || c == ',' || c == '\t';
}

/* Each name in `list`, in order, into `zone` unless already placed. */
static void take(struct panel_items *p, bool *placed, enum panel_zone zone, const char *list)
{
    for (const char *s = list; *s != '\0';) {
        while (is_space(*s))
            s++;
        const char *start = s;
        while (*s != '\0' && !is_space(*s))
            s++;
        int item = panel_item_find(start, (size_t)(s - start));
        if (item >= 0 && !placed[item]) {
            placed[item] = true;
            p->order[zone][p->count[zone]++] = (uint8_t)item;
        }
    }
}

static const struct { const uint8_t *list; size_t n; } defaults[PANEL_ZONES] = {
    { default_start, sizeof default_start }, { default_centre, sizeof default_centre },
    { default_end, sizeof default_end },
};

/* An item the saved lists don't name (a new one, TR3's "transfers"): in
 * its own zone, before the first item that follows it there by default
 * (the bell, for transfers) - or at the zone's end if none does. */
static void place_new(struct panel_items *p, int item)
{
    enum panel_zone z = items[item].zone;
    const uint8_t *list = defaults[z].list;
    size_t n = defaults[z].n, at = n;
    for (size_t i = 0; i < n; i++)
        if (list[i] == item)
            at = i;
    int before = p->count[z];
    for (size_t i = at + 1; i < n && before == p->count[z]; i++)
        for (int k = 0; k < p->count[z]; k++)
            if (p->order[z][k] == list[i]) {
                before = k;
                break;
            }
    memmove(&p->order[z][before + 1], &p->order[z][before],
            (size_t)(p->count[z] - before));
    p->order[z][before] = (uint8_t)item;
    p->count[z]++;
}

static void take_default(struct panel_items *p, bool *placed, enum panel_zone zone)
{
    const typeof(defaults[0]) *d = defaults;
    for (size_t i = 0; i < d[zone].n; i++) {
        uint8_t item = d[zone].list[i];
        if (!placed[item]) {
            placed[item] = true;
            p->order[zone][p->count[zone]++] = item;
        }
    }
}

void panel_items_read(struct panel_items *p, const char *start, const char *centre,
                      const char *end, const char *hidden)
{
    memset(p, 0, sizeof *p);
    bool placed[PANEL_ITEM_COUNT] = { false };
    const char *lists[PANEL_ZONES] = { start, centre, end };
    for (int z = 0; z < PANEL_ZONES; z++) {
        if (lists[z] != NULL)
            take(p, placed, (enum panel_zone)z, lists[z]);
        else
            take_default(p, placed, (enum panel_zone)z);
    }
    /* Anything still nowhere: the end of its own zone. */
    for (int i = 0; i < PANEL_ITEM_COUNT; i++)
        if (!placed[i]) {
            place_new(p, i);
            placed[i] = true;
        }
    if (hidden != NULL) {
        for (const char *s = hidden; *s != '\0';) {
            while (is_space(*s))
                s++;
            const char *w = s;
            while (*s != '\0' && !is_space(*s))
                s++;
            int item = panel_item_find(w, (size_t)(s - w));
            if (item >= 0 && items[item].can_hide)
                p->hidden[item] = true;
        }
    }
}

void panel_items_default(struct panel_items *p)
{
    panel_items_read(p, NULL, NULL, NULL, NULL);
}

int panel_items_format(const struct panel_items *p, int zone, char *out, size_t size)
{
    if (size == 0)
        return -E2BIG;
    out[0] = '\0';
    size_t used = 0;
    int n = zone == PANEL_ZONES ? PANEL_ITEM_COUNT : zone >= 0 && zone < PANEL_ZONES
                                                         ? p->count[zone] : 0;
    for (int i = 0; i < n; i++) {
        int item = zone == PANEL_ZONES ? i : p->order[zone][i];
        if (zone == PANEL_ZONES && !p->hidden[item])
            continue;
        const char *name = items[item].name;
        size_t len = strlen(name) + (used > 0 ? 1 : 0);
        if (used + len + 1 > size) {
            out[0] = '\0';
            return -E2BIG;
        }
        if (used > 0)
            out[used++] = ' ';
        memcpy(out + used, name, strlen(name));
        used += strlen(name);
        out[used] = '\0';
    }
    return 0;
}

void panel_items_where(const struct panel_items *p, int item, enum panel_zone *zone, int *index)
{
    for (int z = 0; z < PANEL_ZONES; z++)
        for (int i = 0; i < p->count[z]; i++)
            if (p->order[z][i] == item) {
                *zone = (enum panel_zone)z;
                *index = i;
                return;
            }
    *zone = PANEL_ZONES;                /* not there: only for a broken one */
    *index = -1;
}

int panel_items_move(struct panel_items *p, int item, enum panel_zone zone, int index)
{
    if (item < 0 || item >= PANEL_ITEM_COUNT || (unsigned)zone >= PANEL_ZONES)
        return -EINVAL;
    enum panel_zone from;
    int at;
    panel_items_where(p, item, &from, &at);
    if (from == PANEL_ZONES)
        return -EINVAL;
    memmove(&p->order[from][at], &p->order[from][at + 1], (size_t)(p->count[from] - at - 1));
    p->count[from]--;
    if (index < 0 || index > p->count[zone])
        index = p->count[zone];
    memmove(&p->order[zone][index + 1], &p->order[zone][index], (size_t)(p->count[zone] - index));
    p->order[zone][index] = (uint8_t)item;
    p->count[zone]++;
    return 0;
}

int panel_items_set_hidden(struct panel_items *p, int item, bool hidden)
{
    if (item < 0 || item >= PANEL_ITEM_COUNT)
        return -EINVAL;
    if (hidden && !items[item].can_hide)
        return -EPERM;
    p->hidden[item] = hidden;
    return 0;
}

bool panel_items_shown(const struct panel_items *p, int item)
{
    return item >= 0 && item < PANEL_ITEM_COUNT && (!p->hidden[item] || !items[item].can_hide);
}

bool panel_items_valid(const struct panel_items *p)
{
    int seen[PANEL_ITEM_COUNT] = { 0 };
    int total = 0;
    for (int z = 0; z < PANEL_ZONES; z++) {
        if (p->count[z] > PANEL_ITEM_COUNT)
            return false;
        for (int i = 0; i < p->count[z]; i++) {
            if (p->order[z][i] >= PANEL_ITEM_COUNT || seen[p->order[z][i]]++)
                return false;
            total++;
        }
    }
    for (int i = 0; i < PANEL_ITEM_COUNT; i++)
        if (p->hidden[i] && !items[i].can_hide)
            return false;
    return total == PANEL_ITEM_COUNT;
}

/* ------------------------------------------------------- the shape -- */

static const char *const edge_names[PANEL_EDGES] = { "top", "bottom", "left", "right" };

const char *panel_edge_name(enum panel_edge edge)
{
    return (unsigned)edge < PANEL_EDGES ? edge_names[edge] : "top";
}

int32_t panel_size_clamp(enum panel_edge edge, int64_t px)
{
    int64_t min = panel_edge_vertical(edge) ? PANEL_WIDTH_MIN : PANEL_HEIGHT_MIN;
    if (px < min)
        return (int32_t)min;
    if (px > PANEL_SIZE_MAX)
        return PANEL_SIZE_MAX;
    return (int32_t)px;
}

void panel_shape_read(struct panel_shape *s, const char *position, int64_t height,
                      int64_t width, bool locked, bool autohide, int64_t gap)
{
    s->edge = PANEL_EDGE_TOP;
    for (int e = 0; position != NULL && e < PANEL_EDGES; e++)
        if (strcmp(position, edge_names[e]) == 0)
            s->edge = (enum panel_edge)e;
    s->height = panel_size_clamp(PANEL_EDGE_TOP, height);
    s->width = panel_size_clamp(PANEL_EDGE_LEFT, width);
    s->locked = locked;
    s->autohide = autohide;
    s->gap = gap < 0 ? 0 : gap > PANEL_GAP_MAX ? PANEL_GAP_MAX : (int32_t)gap;
    s->kovalen_look = false;            /* the caller reads it (one key) */
}
