/*
 * tray.c - Search in the panel's tray (app.h).
 *
 * Minimizing Search (with [window] tray on, the default) closes its
 * window and leaves an icon in the tray instead of a taskbar button: the
 * program keeps running - its index, the search typed, the results - and
 * keeps refreshing the index on schedule. A left click on the icon, or
 * Ctrl+Space anywhere, opens the window again as it was. A right click
 * shows the menu below, which the desktop draws (WM_TRAY_MENU):
 *
 *   Show Search             (bold: what a left click does)
 *   Index now               (greyed while it is indexing)
 *   Indexed 2 hours ago     (greyed: the status, kept up to date)
 *   ---
 *   Settings
 *   Quit
 */
#include "app.h"

#define TRAY_ID 0

static bool shown;

void tray_menu_items(struct wm_tray_menu_item *items, bool indexing, const char *status)
{
    memset(items, 0, sizeof *items * TRAY_ITEM_COUNT);
    strlcpy(items[TRAY_SHOW].label, "Show Search", sizeof items[0].label);
    items[TRAY_SHOW].flags = WM_TRAY_ITEM_BOLD;
    strlcpy(items[TRAY_INDEX_NOW].label, indexing ? "Indexing..." : "Index now",
            sizeof items[0].label);
    items[TRAY_INDEX_NOW].flags = indexing ? WM_TRAY_ITEM_DISABLED : 0;
    strlcpy(items[TRAY_STATUS].label, status, sizeof items[0].label);
    items[TRAY_STATUS].flags = WM_TRAY_ITEM_DISABLED;
    items[TRAY_SEPARATOR].flags = WM_TRAY_ITEM_SEPARATOR;
    strlcpy(items[TRAY_SETTINGS].label, "Settings", sizeof items[0].label);
    strlcpy(items[TRAY_QUIT].label, "Quit", sizeof items[0].label);
}

int tray_show(const char *tooltip, bool indexing, const char *status)
{
    int err = wm_tray_set(TRAY_ID, "search", tooltip);
    if (err < 0)
        return err;
    shown = true;
    struct wm_tray_menu_item items[TRAY_ITEM_COUNT];
    tray_menu_items(items, indexing, status);
    return wm_tray_menu(TRAY_ID, items, TRAY_ITEM_COUNT);
}

void tray_hide(void)
{
    if (shown)
        wm_tray_remove(TRAY_ID);
    shown = false;
}

bool tray_shown(void)
{
    return shown;
}

bool tray_available(void)
{
    if (wm_standalone())
        return false;
    struct settings *s = settings_open("desktop");
    bool pantheon = strcmp(settings_get_string(s, "layout", "style", "pantheon"), "pantheon") == 0;
    settings_close(s);
    return pantheon;
}
