/*
 * summon.c - Ctrl+Space: Search, from anywhere on the desktop.
 *
 *   Search running (a window, minimized or not, or only its tray icon):
 *       its window is raised and focused, and it gets WM_EV_SUMMON - it
 *       opens its window if it was in the tray, and selects the search
 *       box, so the person can type at once.
 *   Not running: it is started (it opens with the box ready).
 *   [shortcut] ctrl_space = false in the person's search.conf: the key
 *       goes to the active window as any other.
 *
 * The rules - which key, what to do when - are search_prefs.h's, shared
 * with Search, whose self-test checks them. Only the desktop sees the
 * key, and only while it has the keyboard: at the login screen there is
 * no desktop, and while the screen is locked the secure screen has every
 * key (src/session) - the desktop gets none. lock_requested() covers the
 * moment between asking for the lock and the cover coming up.
 *
 * Only a Search of the person this desktop is for counts: a client of
 * another account (a `su` in a terminal) is never sent anything.
 */
#include "desktop.h"
#include "search_prefs.h"

static uint64_t launched_at;            /* uptime; 0: never */

static bool shortcut_enabled(void)
{
    /* Read at each press: Search's Settings window changes it, and the
     * desktop doesn't keep Search's settings open. */
    struct settings *s = settings_open(SEARCH_PREFS_DOMAIN);
    bool on = settings_get_bool(s, "shortcut", "ctrl_space", true);
    settings_close(s);
    return on;
}

static struct client *running_search(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (c->used && c->uid == desktop.uid && strcmp(c->program, "search") == 0)
            return c;
    }
    return NULL;
}

static int search_app(void)
{
    for (int i = 0; i < app_count; i++)
        if (apps[i].program != NULL && strcmp(apps[i].program, "search") == 0)
            return i;
    return -1;
}

bool summon_key(const struct input_event *e)
{
    if (e->type != INPUT_EVENT_KEY ||
        !search_prefs_is_hotkey(e->key, e->modifiers, e->action))
        return false;
    bool enabled = shortcut_enabled();
    struct client *c = running_search();
    uint64_t since = launched_at == 0 ? UINT64_MAX : desktop.now - launched_at;
    switch (search_prefs_summon(enabled, lock_requested(), c != NULL, since)) {
    case SEARCH_SUMMON_SHOW: {
        popup_close();
        /* Its topmost window, if it has one. */
        for (int i = stack_count - 1; i >= 0; i--)
            if (stack[i]->client == c) {
                window_activate(stack[i]);
                break;
            }
        struct wm_ev_summon m;
        memset(&m, 0, sizeof m);
        m.header.type = WM_EV_SUMMON;
        m.reason = WM_SUMMON_SHORTCUT;
        client_send(c, &m, sizeof m, -1);
        return true;
    }
    case SEARCH_SUMMON_LAUNCH: {
        int app = search_app();
        if (app < 0)
            return false;
        popup_close();
        launched_at = desktop.now != 0 ? desktop.now : 1;
        app_launch(app, NULL);
        return true;
    }
    default:
        /* Off: the key is the window's. Locked or starting: swallowed. */
        return enabled;
    }
}
