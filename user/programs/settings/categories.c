/*
 * categories.c - the one table of Settings' pages: the sidebar's tree,
 * in order, and the keys that open each page.
 *
 * WHY ONE TABLE
 * Settings grows with the system. A new page is one line here (its place
 * and its parent) and a file of its own; the sidebar, the search (which
 * covers sub-pages too), `settings KEY`, the remembered page and agents
 * all read this table, so nothing else changes. (Owner, 23 December 2026:
 * "plan the future in the now".)
 *
 * THE TREE (decided with the owner, 23 December 2026). Sub-pages only
 * where a category really has parts of its own - none for the sake of
 * it. Places kept for what comes later are named in the comments.
 *
 *   Network            status, connection test, DNS
 *     Wi-Fi, Ethernet                         (later: VPN, Proxy)
 *   Devices            what is connected
 *     Keyboard, Mouse & Touchpad              (later: Bluetooth, Printers)
 *   Display, Sound, Notifications (which apps may send them)
 *   Clipboard          what is on it, its history
 *   Personalisation    theme, accent, size, layout
 *     Wallpaper, Panel   the panel's items: where, shown or hidden
 *   Apps               installed apps
 *     Startup apps, Default apps
 *   Accounts
 *     Sign-in & Lock
 *   Time & Language
 *     Region
 *   Accessibility
 *   Privacy & Security trusted places, randomness
 *     Firewall, AI and agents, Microphone, Camera   (later: Location)
 *   Power & Battery
 *   Storage            volumes, copying, the disks
 *     Trash            what it holds, auto-delete, Empty Trash
 *   About              the summary of both
 *     Software, Hardware
 *
 * KEYS are stable paths ("network/wifi"): `settings network/wifi` opens
 * that page, the remembered page is saved by key, and an agent names the
 * page it means. The keys of before the tree ("wifi", "users", "lock",
 * "datetime", "appearance", "security") are the pages' aliases and keep
 * working, so nothing written before breaks.
 */
#include "settingsapp.h"

const struct category categories[] = {
    { &page_network, -1 },          /*  0 */
    { &page_wifi, 0 },
    { &page_ethernet, 0 },
    { &page_devices, -1 },          /*  3 */
    { &page_keyboard, 3 },
    { &page_mouse, 3 },
    { &page_display, -1 },          /*  6 */
    { &page_sound, -1 },
    { &page_notifications, -1 },
    { &page_clipboard, -1 },
    { &page_appearance, -1 },       /* 10: Personalisation */
    { &page_wallpaper, 10 },
    { &page_panel, 10 },
    { &page_apps, -1 },             /* 13 */
    { &page_startup, 13 },
    { &page_defaults, 13 },
    { &page_users, -1 },            /* 16: Accounts */
    { &page_lock, 16 },
    { &page_datetime, -1 },         /* 18: Time & Language */
    { &page_region, 18 },
    { &page_accessibility, -1 },    /* 20 */
    { &page_security, -1 },         /* 21: Privacy & Security */
    { &page_firewall, 21 },
    { &page_agents, 21 },
    { &page_microphone, 21 },
    { &page_camera, 21 },
    { &page_power, -1 },            /* 26 */
    { &page_storage, -1 },          /* 27 */
    { &page_trash, 27 },
    { &page_about, -1 },            /* 29 */
    { &page_software, 29 },
    { &page_hardware, 29 },
};
const int category_count = (int)(sizeof categories / sizeof categories[0]);

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* The first n bytes of a and b equal, ignoring case (b has at least n). */
static bool same_n(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (lower(a[i]) != lower(b[i]) || a[i] == '\0')
            return false;
    return true;
}

static bool same(const char *a, const char *b)
{
    size_t n = strlen(b);
    return strlen(a) == n && same_n(a, b, n);
}

/* Does `key` equal one of the '|'-separated names in `list`? */
static bool listed(const char *list, const char *key)
{
    if (list == NULL)
        return false;
    size_t n = strlen(key);
    for (const char *p = list; *p != '\0';) {
        const char *end = strchr(p, '|');
        size_t len = end != NULL ? (size_t)(end - p) : strlen(p);
        if (len == n && same_n(p, key, n))
            return true;
        if (end == NULL)
            break;
        p = end + 1;
    }
    return false;
}

int category_find(const char *key)
{
    if (key == NULL || key[0] == '\0')
        return -1;
    for (int i = 0; i < category_count; i++)
        if (same(categories[i].page->key, key))
            return i;
    for (int i = 0; i < category_count; i++)
        if (listed(categories[i].page->aliases, key))
            return i;
    return -1;
}

bool category_has_children(int i)
{
    return i >= 0 && i + 1 < category_count && categories[i + 1].parent == i;
}
