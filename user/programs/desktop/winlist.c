/*
 * winlist.c - the window list: one place that says which windows there
 * are, in which order, and what state each is in.
 *
 * WHO READS IT
 *   - the panel's open-apps drop-down and the Classic taskbar: every
 *     window, oldest first (winlist_by_age);
 *   - Alt+Tab: most recently used first, minimized windows last
 *     (winlist_by_use);
 *   - other programs, through the window protocol (wm/protocol.h):
 *     WM_LIST_WINDOWS answers with exactly the by-age list, cut to the
 *     windows the asker may see; WM_WATCH_WINDOWS sends a change event
 *     for each window created, closed, retitled, activated, minimized,
 *     restored, maximized; WM_WINDOW_ACTION activates, minimizes,
 *     restores or politely closes a window of another program.
 * So a task manager or a dock sees what the panel shows, in the same
 * order, with the same states.
 *
 * THE PERMISSION RULE
 * A program may see and act on a window when it runs as the same user as
 * the window's program, or as root (the system's own services). The
 * desktop's own windows (Run, About, messages) belong to the desktop's
 * user. Who a program is comes from the kernel (the sender pid of every
 * message, its user looked up once at WM_HELLO with SYS_STATS - main.c),
 * never from the message. Windows a program may not see are simply left
 * out of its list and its change events; acting on one is -EPERM.
 * A polite close is all the protocol can do to another program: the
 * program is asked (WM_EV_CLOSE, as if its X was clicked) and may refuse.
 *
 * Changes are reported by windows.c (winlist_changed), at the one place
 * each state changes - so no code path can forget to tell the watchers.
 * A watcher too busy to read them, whose backlog is full, loses some:
 * main.c counts them here (winlist_lost) and, as soon as the backlog has
 * room, queues one WM_EV_WINDOW_LIST_OVERFLOW for all of them, after
 * what was already waiting and before any newer message - the watcher
 * lists the windows again there (K123).
 */
#include "desktop.h"

/* ----------------------------------------------------------- orders -- */

int winlist_by_age(struct window **out, int max)
{
    int n = 0;
    for (int i = 0; i < stack_count && n < max; i++)
        out[n++] = stack[i];
    /* Window ids grow as windows are made: sorting by id is by age. */
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && out[j - 1]->id > out[j]->id; j--) {
            struct window *t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

int winlist_by_use(struct window **out, int max)
{
    /* The stack's top is the window used last; minimized ones after
     * every visible one, like Windows. */
    int n = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int i = stack_count - 1; i >= 0 && n < max; i--)
            if (stack[i]->minimized == (pass == 1))
                out[n++] = stack[i];
    return n;
}

/* ------------------------------------------------------------ entries -- */

static uint32_t owner_uid(const struct window *w)
{
    return w->client != NULL ? w->client->uid : desktop.uid;
}

bool winlist_may_control(const struct client *c, const struct window *w)
{
    return c != NULL && w != NULL && (c->uid == 0 || c->uid == owner_uid(w));
}

void winlist_entry(const struct window *w, struct wm_window_entry *out)
{
    memset(out, 0, sizeof *out);
    out->id = w->id;
    if (w == window_active())
        out->state |= WM_STATE_ACTIVE;
    if (w->minimized)
        out->state |= WM_STATE_MINIMIZED;
    if (w->maximized)
        out->state |= WM_STATE_MAXIMIZED;
    if (w->fullscreen)
        out->state |= WM_STATE_FULLSCREEN;
    if (w->flags & WM_FLAG_RESIZABLE)
        out->state |= WM_STATE_RESIZABLE;
    if (w->client == NULL)
        out->state |= WM_STATE_DESKTOP;
    if (!window_visible(w))
        out->state |= WM_STATE_HIDDEN;
    out->pid = w->client != NULL ? w->client->pid : desktop.pid;
    out->uid = owner_uid(w);
    out->workspace = 0;
    strlcpy(out->title, w->title, sizeof out->title);
    strlcpy(out->program, w->client != NULL ? w->client->program : "desktop",
            sizeof out->program);
    if (w->app >= 0 && w->app < app_count)
        strlcpy(out->app, apps[w->app].name, sizeof out->app);
    if (w->icon != NULL)
        strlcpy(out->icon, w->icon->name, sizeof out->icon);
}

/* ------------------------------------------------------------- changes -- */

void winlist_changed(struct window *w, uint32_t change)
{
    struct wm_ev_window m;
    bool filled = false;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (!c->used || !c->watching || !winlist_may_control(c, w))
            continue;
        if (!filled) {
            memset(&m, 0, sizeof m);
            m.header.type = WM_EV_WINDOW_CHANGED;
            m.header.window = w->id;
            m.change = change;
            winlist_entry(w, &m.entry);
            filled = true;
        }
        client_send(c, &m, sizeof m, -1);
    }
}

/* ------------------------------------------------------------ requests -- */

void winlist_list(struct client *c, const struct wm_list_windows *m)
{
    struct window *list[MAX_WINDOWS];
    int n = winlist_by_age(list, MAX_WINDOWS);
    uint32_t sent = 0, more = 0;
    for (int i = 0; i < n; i++) {
        struct window *w = list[i];
        if (w->id <= m->after || !winlist_may_control(c, w))
            continue;
        if (sent == WM_LIST_PAGE) {
            more = 1;
            break;
        }
        struct wm_ev_window e;
        memset(&e, 0, sizeof e);
        e.header.type = WM_EV_WINDOW;
        e.header.window = w->id;
        e.request = m->request;
        winlist_entry(w, &e.entry);
        client_send(c, &e, sizeof e, -1);
        sent++;
    }
    struct wm_ev_window_list_end end;
    memset(&end, 0, sizeof end);
    end.header.type = WM_EV_WINDOW_LIST_END;
    end.request = m->request;
    end.count = sent;
    end.more = more;
    client_send(c, &end, sizeof end, -1);
}

void winlist_watch(struct client *c, const struct wm_watch_windows *m)
{
    c->watching = m->on != 0;
    c->list_lost = 0;                   /* off: nothing to tell; on: it lists */
}

void winlist_lost(struct client *c)
{
    if (c->watching && c->list_lost < UINT32_MAX)
        c->list_lost++;
}

void winlist_action(struct client *c, const struct wm_window_action *m)
{
    struct window *w = window_find(m->header.window);
    int error = 0;
    if (w == NULL) {
        error = -ENOENT;
    } else if (!winlist_may_control(c, w) || w == portal_root_window()) {
        /* The root dialog answers to the person's own keys and clicks
         * only: no program closes, hides or moves it for them (security
         * review of TK5c, finding 5). */
        error = -EPERM;
    } else if ((w->system || w->client == NULL) && m->action != WM_ACTION_ACTIVATE &&
               m->action != WM_ACTION_RESTORE) {
        /* The system's own windows - the file chooser, the agents' and
         * the microphone's and camera's questions (portal windows), the
         * desktop's own dialogs - are the person's to answer: a program
         * may bring one forward, never close it (that cancels or denies
         * for the person) or hide it (audit 15). */
        error = -EPERM;
    } else {
        switch (m->action) {
        case WM_ACTION_ACTIVATE:
            window_activate(w);
            break;
        case WM_ACTION_MINIMIZE:
            /* The desktop's own dialogs have no minimize button. */
            if (w->ops != NULL)
                error = -EINVAL;
            else
                window_minimize(w);
            break;
        case WM_ACTION_RESTORE:
            window_restore(w);
            break;
        case WM_ACTION_CLOSE:
            window_request_close(w);
            break;
        default:
            error = -EINVAL;
            break;
        }
    }
    struct wm_ev_action_done done;
    memset(&done, 0, sizeof done);
    done.header.type = WM_EV_ACTION_DONE;
    done.header.window = m->header.window;
    done.request = m->request;
    done.error = error;
    client_send(c, &done, sizeof done, -1);
}
