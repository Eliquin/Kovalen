/*
 * tray.c - Search in the desktop's tray (app.h).
 *
 * Minimizing Search (with [window] tray on, the default) hides its
 * window (kui_app_show) and leaves an icon in the tray instead of a
 * taskbar button: the program keeps running - its index, the search
 * typed, the results - and keeps refreshing the index on schedule. A
 * left click on the icon, or Ctrl+Space anywhere, opens the window again
 * as it was. A right click shows the menu below, which the desktop draws:
 *
 *   Show Search             (bold: what a left click does)
 *   Index now               (greyed while it is indexing)
 *   Indexed 2 hours ago     (greyed: the status, kept up to date)
 *   ---
 *   Settings
 *   Quit
 *
 * kui keeps the icon and its menu (kui_tray_set, kui_tray_menu) and
 * kui_run shows them; the clicks come back as MSG_TRAY.
 */
#include "app.h"

#define TRAY_ID 0

void tray_menu_items(struct tray_line *items, bool indexing, const char *status)
{
    memset(items, 0, sizeof *items * TRAY_ITEM_COUNT);
    strlcpy(items[TRAY_SHOW].label, "Show Search", sizeof items[0].label);
    items[TRAY_SHOW].flags = KUI_TRAY_ITEM_BOLD;
    strlcpy(items[TRAY_INDEX_NOW].label, indexing ? "Indexing..." : "Index now",
            sizeof items[0].label);
    items[TRAY_INDEX_NOW].flags = indexing ? KUI_TRAY_ITEM_DISABLED : 0;
    /* a long status is cut at a whole character */
    size_t n = strlen(status);
    if (n >= sizeof items[0].label) {
        n = sizeof items[0].label - 1;
        while (n > 0 && ((unsigned char)status[n] & 0xC0) == 0x80)
            n--;
    }
    memcpy(items[TRAY_STATUS].label, status, n);
    items[TRAY_STATUS].label[n] = '\0';
    items[TRAY_STATUS].flags = KUI_TRAY_ITEM_DISABLED;
    items[TRAY_SEPARATOR].flags = KUI_TRAY_ITEM_SEPARATOR;
    strlcpy(items[TRAY_SETTINGS].label, "Settings", sizeof items[0].label);
    strlcpy(items[TRAY_QUIT].label, "Quit", sizeof items[0].label);
}

int tray_show(kui_app *app, const char *tooltip, bool indexing, const char *status)
{
    int err = kui_tray_set(app, TRAY_ID, "search", tooltip, MSG_TRAY);
    if (err < 0)
        return err;
    struct tray_line lines[TRAY_ITEM_COUNT];
    tray_menu_items(lines, indexing, status);
    struct kui_tray_item items[TRAY_ITEM_COUNT];
    for (int i = 0; i < TRAY_ITEM_COUNT; i++)
        items[i] = (struct kui_tray_item){ .size = sizeof items[i], .flags = lines[i].flags,
                                           .label = lines[i].label };
    return kui_tray_menu(app, TRAY_ID, items, TRAY_ITEM_COUNT);
}

void tray_hide(kui_app *app)
{
    (void)kui_tray_remove(app, TRAY_ID);
}

/* Both layouts have a tray (the panel's chevron, the taskbar's next to
 * the clock); without the desktop (wm_standalone) there is none. */
bool tray_available(void)
{
    return !wm_standalone();
}
