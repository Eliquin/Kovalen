/*
 * main.c - the desktop's start-up, its main loop, the window protocol
 * (the server side of wm/protocol.h) and input routing.
 *
 * THE MAIN LOOP
 * The desktop sleeps in ONE system call, handle_wait, until something
 * happens anywhere:
 *
 *     the input device       a key or the mouse          -> route it
 *     our port               a program sent a request    -> handle it
 *     each program's port    the program died            -> drop it
 *     the display            the user took it back       -> quit
 *     a timeout              the clock, delayed things,  -> tick
 *                            locking an idle screen
 *
 * then does all the work that came in. When something is to be shown, the
 * frame clock (compose.c) says when: at once if this refresh slot has had
 * no frame yet, else at the start of the next slot. The wait is cut short
 * for that, and the last fraction of a millisecond is slept precisely
 * (an absolute SYS_CLOCK sleep), so frames start on time - however many
 * things changed, there is at most one repaint per refresh.
 *
 * TRUST
 * The desktop must survive any program. So:
 *   - every message's size and type is checked before it is read;
 *   - who sent it comes from the kernel (sender pid), never from the
 *     message; a window id is only accepted from its owner;
 *   - we never wait on a program: a program that doesn't read its
 *     messages fills its backlog, and is cut off if that fills too;
 *   - an attached handle we didn't ask for is closed at once, so a
 *     program can't fill our handle table.
 */
#include "clipboard.h"
#include "desktop.h"
#include "fileops/fileops.h"
#include "app_catalog.h"
#include "kui/kui.h"
#include "golden.h"
#include "desktop_prefs.h"
#include "startup.h"
#include "lib/time.h"
#include "gates.h"

struct desktop desktop;

struct client clients[MAX_CLIENTS];

#define INPUT_BATCH     64      /* input events read per pass             */
#define MESSAGE_BATCH   128     /* program messages handled per pass      */
#define RETRY_MS        10      /* a busy program's backlog: try again    */
#define REAP_MS         1000    /* look for finished children this often  */
#define SETTINGS_MS     2000    /* look for changed settings this often    */
#define WALLPAPER_START_WAIT_MS 2000 /* the first picture, before the first frame */
#define WALLPAPER_DEFAULT "/res/wallpaper.png"

/* ============================================================ clients == */

struct client *client_of(int64_t pid)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].used && clients[i].pid == pid)
            return &clients[i];
    return NULL;
}

/* The file chooser's answers (portal.c): never lost to a busy program's
 * full backlog - the program would wait for an answer forever - so they
 * may use the last BACKLOG_ANSWERS places, which nothing else may. A
 * program has at most WM_CHOOSE_OPEN_MAX requests open, each answered
 * with up to two path pieces and WM_EV_CHOSEN, then perhaps WM_EV_SAVED:
 * 8. (A program that sends bad requests gets more answers, and fills
 * only its own.) Before them, BACKLOG_EDGES places only for what changes
 * a program's state for good (gates.h, BACKLOG: a key's release, the
 * close, a new buffer; audit 15), and pointer moves and key repeats are
 * dropped at once when the program is busy. */
#define BACKLOG_ANSWERS (WM_CHOOSE_OPEN_MAX * 4)
_Static_assert(BACKLOG_ANSWERS + BACKLOG_EDGES < BACKLOG, "room for the rest");

/* Programs that broke the rules or can't keep up: dropped at the end of
 * the pass (not on the spot - we may be in the middle of walking the
 * window stack when we find out). */
static bool doomed[MAX_CLIENTS];

static void doom(struct client *c)
{
    doomed[c - clients] = true;
}

/* A window-list change event (WM_WATCH_WINDOWS)? */
static bool is_list_change(const void *message, size_t size)
{
    const struct wm_header *h = message;
    return size == sizeof(struct wm_ev_window) && h->type == WM_EV_WINDOW_CHANGED;
}

/* Window-list changes were dropped while c's backlog was full: once it
 * has room again, queue one marker for all of them (winlist.c, K123).
 * Queued like any message, it comes after what is already waiting and
 * before anything newer - exactly where the gap is. */
static void tell_list_lost(struct client *c)
{
    /* (Only where an ordinary message fits: it would be lost otherwise.) */
    if (c->list_lost == 0 ||
        c->backlog_count >= gates_backlog_limit(GATES_ORDINARY, BACKLOG, BACKLOG_ANSWERS,
                                                BACKLOG_EDGES) ||
        doomed[c - clients])
        return;
    struct wm_ev_window_list_overflow m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_WINDOW_LIST_OVERFLOW;
    m.lost = c->list_lost;
    c->list_lost = 0;                   /* first: client_send comes back here */
    client_send(c, &m, sizeof m, -1);
}

/* Send what waits in c's backlog, oldest first, until it is empty or
 * the program's queue is full again. */
static void flush_backlog(struct client *c)
{
    while (c->backlog_count > 0) {
        struct outgoing *o = &c->backlog[c->backlog_head];
        int err = port_send(c->port, o->data, o->size, o->handle,
                            o->handle >= 0 ? o->rights : 0);
        if (o->handle >= 0 && (err == -EPERM || err == -EBADF)) {
            /* As in client_send_rights: our handle couldn't go, which is
             * not the program's fault; the message goes without it. */
            handle_close(o->handle);
            o->handle = -1;
            err = port_send(c->port, o->data, o->size, -1, 0);
        }
        if (err == -EAGAIN)
            break;
        if (o->handle >= 0)
            handle_close(o->handle);
        o->handle = -1;
        c->backlog_head = (c->backlog_head + 1) % BACKLOG;
        c->backlog_count--;
        /* It is reading again: the stall clock restarts. */
        c->stalled_since = c->backlog_count > 0 ? desktop.now : 0;
        if (err < 0) {
            doom(c);                    /* -EPIPE: it's gone */
            return;
        }
    }
    tell_list_lost(c);
    /* Buffers lost to the full backlog: asked again now there is room
     * (windows.c makes each window a new one, sent as any resize). */
    if (c->resize_owed && c->backlog_count < gates_backlog_limit(GATES_ORDINARY, BACKLOG,
                                                                  BACKLOG_ANSWERS, BACKLOG_EDGES)) {
        c->resize_owed = false;
        windows_resize_owed(c);
    }
}

void client_send(struct client *c, const void *message, size_t size, int handle)
{
    client_send_rights(c, message, size, handle, RIGHT_READ | RIGHT_WRITE);
}

void client_send_rights(struct client *c, const void *message, size_t size, int handle,
                        uint32_t rights)
{
    if (c == NULL || !c->used || doomed[c - clients] || size > PORT_MESSAGE_MAX) {
        if (handle >= 0)
            handle_close(handle);
        return;
    }
    /* Lost changes are told before anything newer goes out. */
    tell_list_lost(c);
    /* Keep the order: nothing jumps ahead of what is already waiting. */
    if (c->backlog_count == 0) {
        int err = port_send(c->port, message, size, handle, handle >= 0 ? rights : 0);
        if (handle >= 0 && (err == -EPERM || err == -EBADF)) {
            /* Our handle couldn't go (not ours to pass on: a portal
             * that sent it without RIGHT_TRANSFER). Not the program's
             * fault: it gets the message without one (a chooser's
             * answer then reads -EPROTO, wm.c). */
            program_log(LOG_PROBLEM, "desktop: a handle for %s couldn't be passed on: %s",
                        c->program, error_name(err));
            handle_close(handle);
            handle = -1;
            err = port_send(c->port, message, size, -1, 0);
        }
        if (err != -EAGAIN) {
            /* Sent (the program got its own copy of the handle), or the
             * program is gone. Either way our handle is done. */
            if (handle >= 0)
                handle_close(handle);
            if (err < 0)
                doom(c);
            return;
        }
    }
    enum gates_tier tier = gates_backlog_tier(message, size, handle >= 0);
    if (tier == GATES_DROPPABLE) {
        c->dropped++;                   /* busy: it'll get the next one */
        return;
    }
    if (c->backlog_count >= gates_backlog_limit(tier, BACKLOG, BACKLOG_ANSWERS, BACKLOG_EDGES)) {
        /*
         * Backlog full. A program that has read nothing for a long time
         * is hung (or hostile): cut it off, its windows go away. One that
         * is merely busy - loading a big file, a long computation - must
         * NOT lose its windows (and the user's work) for that; it loses
         * this message instead, as a full input queue does on any system.
         */
        if (handle >= 0)
            handle_close(handle);
        if (desktop.now - c->stalled_since >= CLIENT_HUNG_MS) {
            doom(c);
        } else {
            c->dropped++;
            if (is_list_change(message, size))
                winlist_lost(c);        /* told once there is room again */
            /* A new buffer lost with its message: the window would stay at
             * its old size until the next resize. Asked again once the
             * backlog drains (flush_backlog). */
            const struct wm_header *h = message;
            if (size == sizeof(struct wm_ev_resize) && h->type == WM_EV_RESIZE &&
                windows_resize_lost(c, h->window, ((const struct wm_ev_resize *)message)->serial))
                c->resize_owed = true;
        }
        return;
    }
    if (c->backlog_count == 0)
        c->stalled_since = desktop.now;
    struct outgoing *o = &c->backlog[(c->backlog_head + c->backlog_count) % BACKLOG];
    memcpy(o->data, message, size);
    o->size = (uint32_t)size;
    o->handle = handle;
    o->rights = rights;
    c->backlog_count++;
}

static void client_remove(struct client *c)
{
    /* Its windows first (top to bottom, since destroying shifts the
     * stack). */
    for (int i = stack_count - 1; i >= 0; i--)
        if (i < stack_count && stack[i]->client == c)
            window_destroy(stack[i]);
    while (c->backlog_count > 0) {
        struct outgoing *o = &c->backlog[c->backlog_head];
        if (o->handle >= 0)
            handle_close(o->handle);
        c->backlog_head = (c->backlog_head + 1) % BACKLOG;
        c->backlog_count--;
    }
    tray_client_gone(c);
    notify_client_gone(c);          /* its live islands (K1310 step 2) */
    media_client_gone(c);           /* its media session (K1310 step 3) */
    dnd_client_gone(c);
    vkeys_client_gone(c);
    magnify_client_gone(c);         /* the lens goes with its program */
    snip_client_gone(c);            /* and a capture it asked for */
    portal_client_gone(c->pid);
    handle_close(c->port);
    doomed[c - clients] = false;
    memset(c, 0, sizeof *c);
    apps_reap();                        /* a crash shows its message now */
}

static void remove_doomed(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (doomed[i] && clients[i].used)
            client_remove(&clients[i]);
}

/* ==================================================== protocol requests == */

static void send_failed(struct client *c, uint32_t request, int error)
{
    struct wm_ev_failed m = { { WM_EV_FAILED, 0 }, request, error };
    client_send(c, &m, sizeof m, -1);
}

/* Is c's connection dead already: doomed, or its event port gone? */
static bool client_dead(struct client *c)
{
    if (doomed[c - clients])
        return true;
    struct handle_wait item = { .handle = c->port, .wanted = 0 };
    return handle_wait(&item, 1, 0) > 0 && (item.ready & (HANDLE_HUNG_UP | HANDLE_INVALID));
}

/* Programs whose refused hello is in the log already: once each while
 * the desktop runs, so a program retrying can't fill the log. A ring: past
 * HELLO_TOLD different programs, the oldest may be logged again. */
#define HELLO_TOLD 16
static char hello_told[HELLO_TOLD][PROCESS_DETAIL_TEXT_MAX];
static unsigned hello_told_next;

static void hello_refused(int handle, const char *path, int error, const char *rule)
{
    /* Said on its port (protocol.h, WM_HELLO: WM_EV_FAILED with request
     * 0), so its wm library reports the reason at once instead of a
     * time-out; then closed. */
    struct wm_ev_failed f = { { WM_EV_FAILED, 0 }, 0, error };
    (void)port_send(handle, &f, sizeof f, NO_HANDLE, 0);
    handle_close(handle);
    for (unsigned i = 0; i < HELLO_TOLD; i++)
        if (strcmp(hello_told[i], path) == 0)
            return;
    strlcpy(hello_told[hello_told_next], path, sizeof hello_told[0]);
    hello_told_next = (hello_told_next + 1) % HELLO_TOLD;
    program_log(LOG_PROBLEM, "desktop: %s can't connect: %s (%s)", path, rule,
                error_name(error));
}

static void on_hello(int64_t pid, const struct wm_hello *m, int handle)
{
    if (handle < 0)
        return;                         /* nothing to answer to */
    /* A program that closed its last window (the library disconnects)
     * and opens another at once says hello again before this loop has
     * seen its old event port hang up: that connection is over, so it
     * goes now, and the new one is welcome. */
    struct client *old = client_of(pid);
    if (old != NULL && client_dead(old))
        client_remove(old);
    if (m->version != WM_PROTOCOL_VERSION || client_of(pid) != NULL) {
        /* Wrong protocol, or a second hello: the program gets nothing
         * (its wm library times out and reports it). */
        handle_close(handle);
        return;
    }
    /* Who it is, from the kernel: the window list's permission rule
     * needs its user (protocol.h), the list shows its program's name, the
     * table's places go by its program file. A program we can't look up
     * (gone already) gets no connection. */
    struct process_details details;
    if (process_details(pid, &details) < 0) {
        handle_close(handle);
        return;
    }
    /* The table (audit 15): the last CLIENTS_RESERVED places only for the
     * system's own programs this desktop started (the kernel's system
     * flag, its parent, its path: never the name a program claims), and
     * CLIENTS_PER_PROGRAM per program file. */
    bool reserved = (details.flags & PROCESS_DETAIL_SYSTEM) && details.parent_pid == desktop.pid &&
                    !(details.flags & PROCESS_DETAIL_AGENT) && gates_reserved_program(details.path);
    unsigned used = 0, same = 0;
    struct client *c = NULL;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].used || doomed[i]) {
            used++;
            if (clients[i].used && strcmp(clients[i].path, details.path) == 0)
                same++;
        } else if (c == NULL) {
            c = &clients[i];
        }
    }
    int admit = gates_client_admit(used, MAX_CLIENTS, CLIENTS_RESERVED, reserved, same,
                                   CLIENTS_PER_PROGRAM);
    if (admit < 0 || c == NULL) {
        hello_refused(handle, details.path, admit < 0 ? admit : -ENFILE,
                      admit == -EMFILE ? "that program has as many connections as one may"
                                       : "the desktop's table is full (its last places are "
                                         "kept for the system's own windows)");
        return;
    }
    memset(c, 0, sizeof *c);
    c->used = true;
    c->pid = pid;
    c->port = handle;
    c->uid = details.uid;
    c->system = (details.flags & PROCESS_DETAIL_SYSTEM) != 0;
    strlcpy(c->path, details.path, sizeof c->path);
    const char *name = details.path;
    for (const char *p = details.path; *p != '\0'; p++)
        if (*p == '/')
            name = p + 1;
    strlcpy(c->program, name, sizeof c->program);
    for (int i = 0; i < BACKLOG; i++)
        c->backlog[i].handle = -1;
    struct wm_ev_welcome w = { { WM_EV_WELCOME, 0 }, WM_PROTOCOL_VERSION, desktop.width,
                               desktop.height, desktop.work.h, desktop.refresh_mhz };
    client_send(c, &w, sizeof w, -1);
    struct wm_ev_settings choices = { { WM_EV_SETTINGS, 0 }, desktop.choices };
    client_send(c, &choices, sizeof choices, -1);
}

/*
 * THE PERSON'S SYSTEM-WIDE CHOICES (K481). The desktop is the one place
 * that reads them for running programs: it settles "automatic" into dark
 * or light by the local hour, and sends every connected program the
 * result once per change (WM_EV_SETTINGS), so a hundred windows don't
 * each read a file every two seconds. A new program gets them in its
 * welcome. The file is read again only when the settings library says
 * it changed; the hour is looked at on each pass (every SETTINGS_MS).
 */
/* The clipboard's history ([clipboard] in the system domain; Settings >
 * Clipboard) is the kernel's, switched off at every log-out: the desktop
 * hands it the person's choice at login and whenever the file changes,
 * so nothing is recorded before the person's session starts or after
 * they turn it off. A refusal is logged once per change, not per pass. */
static void clipboard_history_apply(const struct system_prefs *p)
{
    struct clipboard_history_config want = {
        .enabled = p->clip_history, .max_items = p->clip_history_size,
        .clear_at_logout = p->clip_clear_at_logout,
    }, now;
    if (clipboard_history_config(&now) == 0 && memcmp(&now, &want, sizeof now) == 0)
        return;
    int err = clipboard_history_configure(&want);
    /* -EPERM: this desktop's account is not the session's person (a
     * test's desktop as root): the clipboard isn't ours to set */
    if (err < 0 && err != -EPERM)
        program_log(LOG_PROBLEM, "desktop: the clipboard's history can't be set: %s",
                    error_name(err));
}

void system_choices_refresh(bool file_changed)
{
    if (file_changed) {
        system_prefs_read(desktop.system, &desktop.system_prefs);
        clipboard_history_apply(&desktop.system_prefs);
    }
    int64_t now = 0;
    unsigned hour = 12;
    if (unix_time(&now) == 0) {
        struct date_time dt;
        time_from_unix(now, &dt);
        hour = dt.hour;
    }
    struct system_choices next = { .serial = desktop.choices.serial };
    system_prefs_resolve(&desktop.system_prefs, hour, &next);
    if (system_choices_same(&next, &desktop.choices))
        return;
    next.serial = desktop.choices.serial + 1;
    desktop.choices = next;
    /* the desktop's own readers: the panel's date, the calendar */
    calendar_choices_changed();
    shell_look_refresh();               /* the panel's and frames' colours */
    dialogs_choices_changed();          /* the open dialogs' theme */
    damage_all();
    struct wm_ev_settings m = { { WM_EV_SETTINGS, 0 }, next };
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].used)
            client_send(&clients[i], &m, sizeof m, -1);
}

/* A string field from a program: make sure it ends inside the field. */
static void terminate(char *field, size_t size)
{
    field[size - 1] = '\0';
}

/* A program asked for more window pixels than its budget allows: said
 * in the log once per program (a program that keeps asking can't fill
 * the log), with how much it holds. */
/* Accounts whose budget's refusal is in the log already: once per
 * account while the desktop runs. A ring: past ACCOUNTS_TOLD different
 * accounts refused, the oldest may be logged again (bounded either way). */
#define ACCOUNTS_TOLD 32
static uint32_t accounts_told[ACCOUNTS_TOLD];
static unsigned accounts_told_count, accounts_told_next;

static bool account_told(uint32_t uid)
{
    for (unsigned i = 0; i < accounts_told_count; i++)
        if (accounts_told[i] == uid)
            return true;
    accounts_told[accounts_told_next] = uid;
    accounts_told_next = (accounts_told_next + 1) % ACCOUNTS_TOLD;
    if (accounts_told_count < ACCOUNTS_TOLD)
        accounts_told_count++;
    return false;
}

/* A program's ask refused by a budget (windows.c): logged once per
 * program for its own, once per account for its account's. */
static void budget_refused(struct client *c, const char *what, enum window_budget verdict)
{
    if (verdict == BUDGET_ACCOUNT) {
        if (account_told(c->uid))
            return;
        program_log(LOG_PROBLEM, "desktop: %s of %s (pid %ld) refused: the windows of account "
                    "%u hold %llu of %llu pixels (%d screens; wm/protocol.h WM_ACCOUNT_SCREENS)",
                    what, c->program, (long)c->pid, (unsigned)c->uid,
                    (unsigned long long)account_window_pixels(c->uid),
                    (unsigned long long)account_budget_pixels(), WM_ACCOUNT_SCREENS);
        return;
    }
    if (c->budget_told)
        return;
    c->budget_told = true;
    program_log(LOG_PROBLEM, "desktop: %s of %s (pid %ld) refused: its windows hold %llu of "
                "%llu pixels (%d screens; wm/protocol.h WM_PROGRAM_SCREENS)",
                what, c->program, (long)c->pid,
                (unsigned long long)client_window_pixels(c),
                (unsigned long long)window_budget_pixels(), WM_PROGRAM_SCREENS);
}

static void on_create(struct client *c, struct wm_create *m)
{
    terminate(m->title, sizeof m->title);
    terminate(m->icon, sizeof m->icon);
    if (m->width < WM_WINDOW_MIN_SIDE || m->height < WM_WINDOW_MIN_SIDE ||
        m->width > WM_WINDOW_MAX_SIDE || m->height > WM_WINDOW_MAX_SIDE ||
        (m->flags & ~WM_FLAGS_ALL) != 0) {
        send_failed(c, m->request, -EINVAL);
        return;
    }
    /* A window that takes clicks without the focus is only the system's
     * on-screen keyboard's (wm/protocol.h WM_FLAG_NO_FOCUS): a fake one
     * could catch what the person types. */
    if ((m->flags & WM_FLAG_NO_FOCUS) && !vkeys_may_open_no_focus(c)) {
        send_failed(c, m->request, -EPERM);
        return;
    }
    if (c->windows >= WM_WINDOWS_PER_PROGRAM) {
        send_failed(c, m->request, -EMFILE);
        return;
    }
    /* Its windows' pixels together (windows.c, the budget). */
    enum window_budget verdict = window_budget_allows(c, NULL, m->width, m->height, m->flags,
                                                      false);
    if (verdict != BUDGET_FITS) {
        budget_refused(c, "a new window", verdict);
        send_failed(c, m->request, -EDQUOT);
        return;
    }
    if (!window_slot_free(c)) {
        send_failed(c, m->request, -ENFILE);    /* the session's table is full */
        return;
    }
    struct window *w = window_new(c, m->title, m->width, m->height, m->flags, m->icon);
    if (w == NULL) {
        send_failed(c, m->request, -ENOMEM);
        return;
    }
    if (portal_is_portal(c->pid)) {
        /* The system's file chooser: marked, and over its program. */
        w->system = true;
        portal_place(c->pid, &w->frame);
        w->restore = w->frame;
    } else if (w->flags & WM_FLAG_NO_FOCUS) {
        /* A no-focus window (the on-screen keyboard) starts at the bottom
         * of the work area, in the middle: out of the way of what one
         * types into. */
        w->frame.x = (desktop.work.w - w->frame.w) / 2 + desktop.work.x;
        w->frame.y = desktop.work.y + desktop.work.h - w->frame.h - 12;
        if (w->frame.x < 0)
            w->frame.x = 0;
        if (w->frame.y < desktop.work.y)
            w->frame.y = desktop.work.y;
        w->restore = w->frame;
    }
    int err = window_show_new(w, m->request);
    if (err < 0) {
        window_destroy(w);
        send_failed(c, m->request, err);
        return;
    }
    vkeys_window_created(w);
}

/* The window `id`, if it belongs to c. */
static struct window *owned(struct client *c, uint32_t id)
{
    struct window *w = window_find(id);
    return w != NULL && w->client == c ? w : NULL;
}

static void cursor_update(int32_t x, int32_t y);

/* Agents whose refusal is in the log already, with the request: once per
 * agent and request while the desktop runs (a ring, bounded). */
#define AGENTS_TOLD 32
static struct { uint32_t agent, type; } agents_told[AGENTS_TOLD];
static unsigned agents_told_next;

/* An agent's program asked for something only the person may (gates.h):
 * refused, said in the log once with the rule, and answered where the
 * request has an answer, so its library reports -EACCES at once. */
static void agent_refused(int64_t pid, const void *data, size_t size, const char *rule)
{
    const struct wm_header *h = data;
    uint32_t agent = desktop.sender_agent;
    bool told = false;
    for (unsigned i = 0; i < AGENTS_TOLD && !told; i++)
        told = agents_told[i].agent == agent && agents_told[i].type == h->type;
    if (!told) {
        agents_told[agents_told_next].agent = agent;
        agents_told[agents_told_next].type = h->type;
        agents_told_next = (agents_told_next + 1) % AGENTS_TOLD;
        program_log(LOG_PROBLEM, "desktop: agent %u's program (pid %ld) asked for request %u: "
                    "refused, %s (docs/AGENTS.md 2.5)", agent, (long)pid, h->type, rule);
    }
    struct client *c = client_of(pid);
    if (c == NULL || doomed[c - clients])
        return;
    if (h->type == WM_CREATE && size == sizeof(struct wm_create)) {
        send_failed(c, ((const struct wm_create *)data)->request, -EACCES);
    } else if (h->type == WM_WINDOW_ACTION && size == sizeof(struct wm_window_action)) {
        struct wm_ev_action_done done;
        memset(&done, 0, sizeof done);
        done.header.type = WM_EV_ACTION_DONE;
        done.header.window = h->window;
        done.request = ((const struct wm_window_action *)data)->request;
        done.error = -EACCES;
        client_send(c, &done, sizeof done, -1);
    } else if (h->type == WM_CHOOSE && size == sizeof(struct wm_choose)) {
        const struct wm_choose *m = data;
        struct wm_ev_chosen chosen;
        memset(&chosen, 0, sizeof chosen);
        chosen.header.type = WM_EV_CHOSEN;
        chosen.request = m->request;
        chosen.status = -EACCES;
        chosen.mode = m->mode;
        client_send(c, &chosen, sizeof chosen, -1);
    }
}

/* WM_LOCK from a program (gates.h, LOCK): the kernel's facts gathered,
 * the rule applied; a lock that goes ahead is in the log with who asked,
 * a refusal with the rule (once per program and rule is enough: a loop
 * asking is told once). */
static struct {
    bool     unlocked;
    uint64_t unlocked_at;               /* the cover last went away         */
    char     last_path[PROCESS_DETAIL_TEXT_MAX];    /* the last program locking */
    uint64_t last_at;
    char     refused_path[PROCESS_DETAIL_TEXT_MAX]; /* the last refusal told */
    const char *refused_rule;
} lock_asks;

void lock_unlocked(void)
{
    lock_asks.unlocked = true;
    lock_asks.unlocked_at = desktop.now;
}

static void lock_asked(int64_t pid)
{
    struct process_details d;
    bool known = process_details(pid, &d) == 0;
    struct client *c = client_of(pid);
    struct window *active = window_active();
    struct gates_lock_ask a = {
        .agent = desktop.sender_agent != 0 || (known && (d.flags & PROCESS_DETAIL_AGENT)),
        .uid = known ? d.uid : UINT32_MAX,
        .desktop_uid = desktop.uid,
        .connected = c != NULL && !doomed[c - clients],
        .active = c != NULL && active != NULL && active->client == c,
        .person_pressed = desktop.person_pressed,
        .now = desktop.now,
        .pressed_at = desktop.person_pressed_at,
        .unlocked = lock_asks.unlocked,
        .unlocked_at = lock_asks.unlocked_at,
    };
    const char *path = known ? d.path : "an ended program";
    if (known && lock_asks.last_path[0] != '\0' && strcmp(lock_asks.last_path, d.path) == 0) {
        a.asked_before = true;
        a.asked_at = lock_asks.last_at;
    }
    const char *no = known ? gates_lock_refusal(&a) : "the program can't be looked up";
    if (no != NULL) {
        if (lock_asks.refused_rule != no || strcmp(lock_asks.refused_path, path) != 0) {
            lock_asks.refused_rule = no;
            strlcpy(lock_asks.refused_path, path, sizeof lock_asks.refused_path);
            program_log(LOG_PROBLEM, "desktop: %s (pid %ld) asked to lock the screen: refused, "
                        "%s (wm/protocol.h WM_LOCK)", path, (long)pid, no);
        }
        return;
    }
    strlcpy(lock_asks.last_path, d.path, sizeof lock_asks.last_path);
    lock_asks.last_at = desktop.now;
    lock_asks.refused_rule = NULL;      /* a refusal after this is news */
    program_log(LOG_INFO, "desktop: locking the screen, asked by %s (pid %ld)", d.path,
                (long)pid);
    (void)lock_screen();
}

static void on_message(int64_t pid, void *data, size_t size, int handle)
{
    const struct wm_header *h = data;
    if (size < sizeof *h) {
        if (handle >= 0)
            handle_close(handle);
        return;
    }
    if (h->type == WM_HELLO) {
        if (size == sizeof(struct wm_hello))
            on_hello(pid, data, handle);
        else if (handle >= 0)
            handle_close(handle);
        return;
    }
    /* The file chooser's portal answers (portal.c checks who sent it). */
    if (portal_message(pid, data, size, handle))
        return;
    /* transferk's port, and programs asking for it (transfers.c). */
    if (transfers_message(pid, data, size, handle))
        return;
    /* An agent's program (the kernel's sender_agent): only what is
     * labelled or refused for agents further on (gates.h, AGENTS; docs/
     * AGENTS.md 2.5). It can't look the desktop up, but a person's program
     * may hand it the port. */
    if (desktop.sender_agent != 0) {
        const char *no = gates_agent_refusal(h->type);
        if (no != NULL) {
            if (handle >= 0)
                handle_close(handle);
            agent_refused(pid, data, size, no);
            return;
        }
    }
    /* Only hello, a big drag's start, a notification (its answer port)
     * and the portal's carry a handle. */
    int list = -1;
    if (handle >= 0 && (h->type == WM_DRAG_START_SHARED || h->type == WM_MEDIA_ART))
        list = handle;                  /* dnd_start_shared / media_message take it */
    else if (handle >= 0 && h->type != WM_NOTIFY)
        handle_close(handle);
    if (h->type == WM_NOTIFY) {
        /* From any program of the session, connected or not. Named
         * first, then told so on its port (protocol.h, WM_NOTIFY): it
         * waits for that before it may end. Never waited on: a port
         * that is full or gone loses the word, not the desktop's time. */
        struct wm_notify *m = data;
        if (size == sizeof *m) {
            terminate(m->title, sizeof m->title);
            terminate(m->body, sizeof m->body);
            terminate(m->icon, sizeof m->icon);
            notify_from(pid, m->title, m->body, m->icon);   /* the person's switch */
        }
        if (handle >= 0) {
            struct wm_header done = { .type = WM_NOTIFY, .window = 0 };
            (void)port_send(handle, &done, sizeof done, NO_HANDLE, 0);
            handle_close(handle);
        }
        return;
    }
    if (h->type == WM_KEYBOARD_START) {
        /* Settings' "Virtual keyboard", the Accessibility switch: start
         * the system's on-screen keyboard as our child (only such a one
         * may type: vkeys.c), or show the one running. Only the person's
         * own program, just used by the person (vkeys.c says which rule
         * refused, in the log); not answered. */
        const struct wm_keyboard_start *m = data;
        if (size == sizeof *m && m->reserved == 0)
            (void)vkeys_keyboard_start(pid, m->how);
        return;
    }
    if (h->type == WM_LOCK) {
        /* Settings' "Lock Now": like Super+L, but only as the kernel would
         * lock for a program itself (gates.h, LOCK; audit 15): the
         * person's program whose window they just used, not an agent, not
         * again at once - so no program in the background can lock the
         * person out of their screen as fast as they unlock it. */
        if (size == sizeof *h)
            lock_asked(pid);
        return;
    }
    struct client *c = client_of(pid);
    if (c == NULL || doomed[c - clients]) {
        if (list >= 0)
            handle_close(list);
        return;                         /* never said hello */
    }
    switch (h->type) {
    case WM_CREATE:
        if (size == sizeof(struct wm_create))
            on_create(c, data);
        break;
    case WM_DESTROY: {
        struct window *w = owned(c, h->window);
        if (size == sizeof *h && w != NULL)
            window_destroy(w);
        break;
    }
    case WM_PRESENT: {
        const struct wm_present *m = data;
        /* Variable length: the header part plus `count` rectangles. */
        size_t fixed = sizeof *m - sizeof m->rects;
        if (size < fixed || m->count > WM_PRESENT_RECTS ||
            size < fixed + m->count * sizeof m->rects[0])
            break;
        struct window *w = owned(c, h->window);
        if (w != NULL) {
            window_presented(w, m->serial, m->rects, m->count);
            bar_window_drawn(w);
        }
        break;
    }
    case WM_FLIP: {
        const struct wm_flip *m = data;
        struct window *w = owned(c, h->window);
        if (size == sizeof *m && w != NULL) {
            window_flipped(w, m->serial, m->frame);
            bar_window_drawn(w);
        }
        break;
    }
    case WM_FULLSCREEN: {
        const struct wm_fullscreen *m = data;
        struct window *w = owned(c, h->window);
        /* Not while the root dialog is up (K484): nothing covers it. */
        if (size != sizeof *m || w == NULL || (m->on != 0 && portal_root_window() != NULL))
            break;
        /* The whole screen is the program's ask: within its budget. */
        if (m->on != 0 && !w->fullscreen) {
            enum window_budget verdict = window_budget_allows(c, w, 0, 0, w->flags, true);
            if (verdict != BUDGET_FITS) {
                budget_refused(c, "full screen", verdict);
                break;
            }
        }
        window_set_fullscreen(w, m->on != 0);
        break;
    }
    case WM_CHOOSE_PATH:
        portal_choose_path(c, data, size);
        break;
    case WM_CHOOSE:
        portal_choose(c, data, size);
        break;
    case WM_SAVE_FINISH:
        portal_save_finish(c, data, size);
        break;
    case WM_SET_SIZE: {
        const struct wm_set_size *m = data;
        struct window *w = owned(c, h->window);
        if (size != sizeof *m || w == NULL)
            break;
        enum window_budget verdict = window_budget_allows(c, w, m->width, m->height, w->flags,
                                                          false);
        if (verdict != BUDGET_FITS) {
            budget_refused(c, "a bigger window", verdict);
            break;
        }
        window_set_content_size(w, m->width, m->height);
        break;
    }
    case WM_KEY_SEND:
        if (size == sizeof(struct wm_key_send))
            vkeys_key_send(c, data);
        break;
    case WM_DOCK:
        if (size == sizeof(struct wm_dock))
            vkeys_dock(c, data);
        break;
    case WM_MOVE_START: {
        /* K786: only its own window, only while the person's press in it
         * holds the button (windows.c checks). */
        struct window *w = owned(c, h->window);
        if (size == sizeof *h && w != NULL)
            (void)windows_move_start(w);
        break;
    }
    case WM_MAGNIFY:
        if (size == sizeof(struct wm_magnify))
            magnify_request(c, data);
        break;
    case WM_SNIP:
        if (size == sizeof(struct wm_snip))
            snip_request(c, data);
        break;
    case WM_MENUBAR: {
        /* Kovalen Look: kept per window, shown only while it is in the look */
        const struct wm_menubar *m = data;
        struct window *w = owned(c, h->window);
        if (size == sizeof *m && w != NULL && m->count <= WM_MENUBAR_MAX)
            klook_menubar(w, m);
        break;
    }
    case WM_SET_TITLE: {
        struct wm_set_title *m = data;
        struct window *w = owned(c, h->window);
        if (size == sizeof *m && w != NULL) {
            terminate(m->title, sizeof m->title);
            window_set_title(w, m->title);
        }
        break;
    }
    case WM_TRAY_SET: {
        struct wm_tray_set *m = data;
        if (size == sizeof *m) {
            terminate(m->icon, sizeof m->icon);
            terminate(m->tooltip, sizeof m->tooltip);
            tray_set(c, m);
        }
        break;
    }
    case WM_TRAY_MENU: {
        struct wm_tray_menu *m = data;
        if (size == sizeof *m) {
            for (int i = 0; i < WM_TRAY_MENU_ITEMS; i++)
                terminate(m->items[i].label, sizeof m->items[i].label);
            tray_set_menu(c, m);
        }
        break;
    }
    case WM_SET_CURSOR: {
        const struct wm_set_cursor *m = data;
        struct window *w = owned(c, h->window);
        if (size == sizeof *m && w != NULL) {
            w->cursor = m->cursor < WM_CURSOR_COUNT ? m->cursor : WM_CURSOR_ARROW;
            cursor_update(desktop.pointer_x, desktop.pointer_y);    /* at once */
        }
        break;
    }
    case WM_ISLAND_SET:
    case WM_ISLAND_CLEAR:
        /* Live islands (protocol.h, LIVE ISLANDS): checked, named and
         * refused or kept in notify.c; a refusal comes back on c's port. */
        notify_island_message(c, data, size);
        break;
    case WM_MEDIA_SET:
    case WM_MEDIA_CLEAR:
    case WM_MEDIA_ART:
        /* Media sessions (protocol.h, MEDIA SESSIONS): checked, named and
         * kept in media.c (an ART's memory with it); a refusal comes back
         * on c's port. */
        media_message(c, data, size, h->type == WM_MEDIA_ART ? list : -1);
        break;
    case WM_TRAY_REMOVE: {
        const struct wm_tray_remove *m = data;
        if (size == sizeof *m)
            tray_remove(c, m->id);
        break;
    }
    case WM_FRAME: {
        struct window *w = owned(c, h->window);
        if (size == sizeof *h && w != NULL)
            compose_frame_wanted(w);
        break;
    }
    case WM_LIST_WINDOWS:
        if (size == sizeof(struct wm_list_windows))
            winlist_list(c, data);
        break;
    case WM_WATCH_WINDOWS:
        if (size == sizeof(struct wm_watch_windows))
            winlist_watch(c, data);
        break;
    case WM_WINDOW_ACTION:
        if (size == sizeof(struct wm_window_action))
            winlist_action(c, data);
        break;
    case WM_DRAG_START:
        if (size == sizeof(struct wm_drag_start))
            dnd_start(c, data);
        break;
    case WM_DRAG_START_SHARED:
        if (size == sizeof(struct wm_drag_start))
            dnd_start_shared(c, data, list);
        else if (list >= 0)
            handle_close(list);
        break;
    case WM_DRAG_DATA:
        /* Variable length: the fixed part, then `length` bytes. */
        if (size >= sizeof(struct wm_drag_data) - WM_DRAG_PIECE_MAX &&
            size <= sizeof(struct wm_drag_data))
            dnd_data(c, data, size);
        break;
    case WM_DRAG_ANSWER:
        if (size == sizeof(struct wm_drag_answer))
            dnd_answer(c, data);
        break;
    case WM_DRAG_CANCEL:
        if (size == sizeof(struct wm_drag_cancel))
            dnd_cancel_request(c, data);
        break;
    case WM_GET_STATS: {
        const struct wm_get_stats *m = data;
        if (size == sizeof *m) {
            struct wm_ev_stats answer;
            compose_stats(&answer);
            answer.request = m->request;
            client_send(c, &answer, sizeof answer, -1);
        }
        break;
    }
    default:
        break;                          /* unknown: a newer program? ignore */
    }
}

static void read_messages(void)
{
    /* Messages are at most PORT_MESSAGE_MAX bytes; align for the structs. */
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    for (int n = 0; n < MESSAGE_BATCH; n++) {
        struct port_message_who info;
        long size = port_receive_who(desktop.port, data, sizeof data, &info, 0);
        if (size < 0)
            return;                     /* -ETIMEDOUT/-EAGAIN: no more */
        desktop.sender_agent = info.sender_agent;
        on_message(info.sender_pid, data, (size_t)size, info.handle);
        desktop.sender_agent = 0;
    }
}

/* ============================================================== input == */

static bool super_alone;                /* Win pressed, nothing else since */

static void set_cursor(enum wm_cursor cursor, int32_t x, int32_t y)
{
    if (cursor == desktop.cursor && x == desktop.pointer_x && y == desktop.pointer_y)
        return;
    damage(wm_cursor_rect(desktop.cursor, desktop.pointer_x, desktop.pointer_y));
    desktop.cursor = cursor;
    desktop.pointer_x = x;
    desktop.pointer_y = y;
    damage(wm_cursor_rect(cursor, x, y));
}

/* The menu of the empty desktop. Indexes into its items, below. */
/* The empty desktop's right-click menu (the owner's design, 25 December
 * 2026: the reference's order, our look): what `chosen` gets. Apps of the
 * Open > menu come as DM_APP + their index in apps[]. */
enum { DM_NONE, DM_ALIGN, DM_SHOW_DESKTOP, DM_SORT_NAME, DM_SORT_DATE, DM_SORT_TYPE,
       DM_SORT_SIZE, DM_REFRESH, DM_PASTE, DM_NEW_FOLDER, DM_NEW_TEXT, DM_SETTINGS,
       DM_TERMINAL, DM_ALL_APPS, DM_AUTO_ARRANGE, DM_ICON_SETTINGS,
       DM_SIZE = 900,                   /* + enum desk_icon_size (K1023) */
       DM_APP = 1000 };


static void desktop_menu_chosen(int id, void *context)
{
    (void)context;
    if (id >= DM_APP && id < DM_APP + app_count) {
        app_launch(id - DM_APP, NULL);
        return;
    }
    if (id >= DM_SIZE && id < DM_SIZE + DESK_ICON_SIZES) {
        icons_set_size((enum desk_icon_size)(id - DM_SIZE));
        return;
    }
    switch (id) {
    /* K1023: Windows' View switches (desk_icons.h; Settings > Desktop icons
     * has them too, with the margins and gaps) */
    case DM_AUTO_ARRANGE: icons_set_arrange(icons_prefs()->arrange != DESK_ARRANGE_AUTO); break;
    case DM_ALIGN:        icons_set_snap(!icons_prefs()->snap); break;
    case DM_ICON_SETTINGS: {
        const char *argv[] = { "settings", "personalisation/desktop-icons" };
        if (program_launch_argv("settings", argv, 2) < 0)
            message_box("Desktop", "Settings couldn't be opened.", "info");
        break;
    }
    case DM_SHOW_DESKTOP: windows_show_desktop(); break;
    case DM_SORT_NAME:    icons_sort(SORT_NAME); break;
    case DM_SORT_DATE:    icons_sort(SORT_DATE); break;
    case DM_SORT_TYPE:    icons_sort(SORT_TYPE); break;
    case DM_SORT_SIZE:    icons_sort(SORT_SIZE); break;
    case DM_REFRESH:      icons_init(); damage_all(); break;
    case DM_PASTE:        icons_paste(); break;
    case DM_NEW_FOLDER:   icons_new_item(true); break;
    case DM_NEW_TEXT:     icons_new_item(false); break;
    case DM_SETTINGS:     app_launch(app_index_of("settings"), NULL); break;
    case DM_TERMINAL: {
        /* The Terminal, in the desktop's folder (its own home without one). */
        const char *folder = icons_folder();
        app_launch(app_index_of("terminal"), folder);
        break;
    }
    case DM_ALL_APPS:     main_menu_toggle(); break;
    default:              break;
    }
}

/* The picture beside a category in Open >: one of its own apps' look. */
static const char *category_icon(enum app_category c)
{
    switch (c) {
    case APP_CATEGORY_SYSTEM:      return "taskmgr";
    case APP_CATEGORY_MEDIA:       return "music";
    case APP_CATEGORY_OFFICE:      return "notepad";
    case APP_CATEGORY_ACCESSORIES: return "snip";
    default:                       return NULL;     /* games: the apps mark */
    }
}

/* Open >: each category that has apps, with its apps in the catalogue's
 * order, then All apps... (the Start menu or the launcher). Fills `out`
 * (APP_CATEGORY_COUNT + 2 rows at most) from the static tables below. */
static int open_menu_items(struct menu_item *out)
{
    static struct menu_item per[APP_CATEGORY_COUNT][MENU_MAX];
    static const enum app_category order[] = { APP_CATEGORY_SYSTEM, APP_CATEGORY_MEDIA,
                                               APP_CATEGORY_OFFICE, APP_CATEGORY_ACCESSORIES,
                                               APP_CATEGORY_GAMES };
    int counts[APP_CATEGORY_COUNT] = { 0 };
    for (int i = 0; i < app_count; i++) {
        /* Run... and About Kovalen are the desktop's own, not apps */
        if (apps[i].program == NULL || apps[i].category >= APP_CATEGORY_COUNT)
            continue;
        int c = apps[i].category;
        if (counts[c] < MENU_MAX)
            per[c][counts[c]++] = (struct menu_item){ .label = apps[i].name,
                                                      .icon = apps[i].icon, .id = DM_APP + i };
    }
    int n = 0;
    for (size_t k = 0; k < sizeof order / sizeof order[0]; k++) {
        enum app_category c = order[k];
        if (counts[c] == 0)
            continue;
        out[n++] = (struct menu_item){ .label = app_category_title(c), .icon = category_icon(c),
                                       .mark = category_icon(c) == NULL ? KUI_MARK_APPS : 0,
                                       .sub = per[c], .sub_count = counts[c], .id = DM_NONE };
    }
    out[n++] = (struct menu_item){ .label = NULL };
    out[n++] = (struct menu_item){ .label = "All apps...", .id = DM_ALL_APPS };
    return n;
}

void desktop_menu_open(int32_t x, int32_t y)
{
    bool icons = icons_available();
    enum sort_key by = icons_sort_key();
    bool own_order = icons_order_custom();      /* K1028: no sort chosen */
    /* K1023: as Windows' View menu - the size, Auto arrange and Align to
     * grid (both check marks; Align is greyed while Auto arrange decides),
     * then the rest of the layout in Settings. */
    const struct desk_icon_prefs *ip = icons_prefs();
    bool automatic = ip->arrange == DESK_ARRANGE_AUTO;
    const struct menu_item view[] = {
        { .label = "Extra large icons", .chosen = ip->size == DESK_ICON_XLARGE,
          .disabled = !icons, .id = DM_SIZE + DESK_ICON_XLARGE },
        { .label = "Large icons", .chosen = ip->size == DESK_ICON_LARGE, .disabled = !icons,
          .id = DM_SIZE + DESK_ICON_LARGE },
        { .label = "Medium icons", .chosen = ip->size == DESK_ICON_MEDIUM, .disabled = !icons,
          .id = DM_SIZE + DESK_ICON_MEDIUM },
        { .label = "Small icons", .chosen = ip->size == DESK_ICON_SMALL, .disabled = !icons,
          .id = DM_SIZE + DESK_ICON_SMALL },
        { .label = NULL },
        { .label = "Auto arrange icons", .checked = automatic, .disabled = !icons,
          .id = DM_AUTO_ARRANGE },
        { .label = "Align icons to grid", .checked = automatic || ip->snap,
          .disabled = !icons || automatic, .id = DM_ALIGN },
        { .label = "Icon layout...", .mark = KUI_MARK_GEAR, .id = DM_ICON_SETTINGS },
        { .label = NULL },
        { .label = "Show desktop", .mark = KUI_MARK_DESKTOP, .keys = "Super+D",
          .id = DM_SHOW_DESKTOP },
    };
    const struct menu_item sort[] = {
        { .label = "Name", .chosen = !own_order && by == SORT_NAME, .disabled = !icons,
          .id = DM_SORT_NAME },
        { .label = "Date modified", .chosen = !own_order && by == SORT_DATE, .disabled = !icons,
          .id = DM_SORT_DATE },
        { .label = "Type", .chosen = !own_order && by == SORT_TYPE, .disabled = !icons,
          .id = DM_SORT_TYPE },
        { .label = "Size", .chosen = !own_order && by == SORT_SIZE, .disabled = !icons,
          .id = DM_SORT_SIZE },
    };
    const struct menu_item fresh[] = {
        { .label = "Folder", .mark = KUI_MARK_FOLDER, .keys = "Ctrl+Shift+N", .disabled = !icons,
          .id = DM_NEW_FOLDER },
        { .label = "Text file", .mark = KUI_MARK_FILE, .disabled = !icons, .id = DM_NEW_TEXT },
    };
    struct menu_item open[APP_CATEGORY_COUNT + 2];
    int open_count = open_menu_items(open);
    const struct menu_item items[] = {
        { .label = "View", .mark = KUI_MARK_GRID, .sub = view,
          .sub_count = (int)(sizeof view / sizeof view[0]) },
        { .label = "Sort by", .mark = KUI_MARK_SORT, .sub = sort, .sub_count = 4,
          .disabled = !icons },
        { .label = "Refresh", .mark = KUI_MARK_REFRESH, .keys = "F5", .disabled = !icons,
          .id = DM_REFRESH },
        { .label = NULL },
        { .label = "Paste", .mark = KUI_MARK_PASTE, .keys = "Ctrl+V",
          .disabled = !icons || !icons_can_paste(), .id = DM_PASTE },
        { .label = "New", .mark = KUI_MARK_NEW, .sub = fresh, .sub_count = 2,
          .disabled = !icons },
        { .label = NULL },
        { .label = "Open", .mark = KUI_MARK_APPS, .sub = open, .sub_count = open_count },
        { .label = "Settings", .mark = KUI_MARK_GEAR, .id = DM_SETTINGS },
        { .label = NULL },
        { .label = "Open in Terminal", .mark = KUI_MARK_TERMINAL, .id = DM_TERMINAL },
    };
    menu_open(x, y, false, items, (int)(sizeof items / sizeof items[0]), desktop_menu_chosen,
              NULL);
}

/* The pointer's shape at (x, y): arrows on the bar and pop-ups, else
 * what the window there says. */
static void cursor_update(int32_t x, int32_t y)
{
    if (menu_is_open()) {
        set_cursor(WM_CURSOR_ARROW, x, y);
        return;
    }
    bool over_popup = popup.kind != POPUP_NONE && gfx_rect_contains(popup.rect, x, y);
    bool over_taskbar = gfx_rect_contains(bar_rect(), x, y) && !windows_dragging() &&
                        !windows_bar_hidden();
    if (desktop.layout == LAYOUT_PANTHEON && (panel_resizing() || (over_taskbar && !over_popup))) {
        set_cursor(panel_cursor(x, y), x, y);    /* the resize arrows on its edge */
        return;
    }
    set_cursor(over_popup || over_taskbar ? WM_CURSOR_ARROW : windows_cursor(x, y), x, y);
}

void cursor_refresh(void)
{
    cursor_update(desktop.pointer_x, desktop.pointer_y);
}

static void on_pointer(const struct input_event *e)
{
    desktop.buttons = e->buttons;
    vkeys_pointer(e);                   /* the person's pointer on the keyboard? */
    bool pressed = (e->changed & e->buttons) != 0;
    if (pressed) {
        desktop.person_pressed = true;  /* WM_KEYBOARD_START's "the person asked" */
        desktop.person_pressed_at = desktop.now;
    }
    desktop.closed_by_press = POPUP_NONE;

    /* Super+wheel steps the Magnifier's zoom while its lens is on (K792):
     * that wheel reaches no window. */
    if (e->wheel != 0 && (desktop.modifiers & MOD_SUPER) && e->changed == 0 &&
        magnify_person_zoom(e->wheel > 0 ? +1 : -1)) {
        super_alone = false;            /* not a Start menu on its release */
        return;
    }

    /* Snip's capture screen takes all of the pointer until it ends - but
     * never while the root dialog is up (audit 15: it ends at once, before
     * any press of this pass can take a picture). */
    if (snip_capturing() && portal_root_window() != NULL)
        snip_screen_locked();
    if (snip_pointer(e)) {
        set_cursor(WM_CURSOR_ARROW, e->x, e->y);
        return;
    }
    /* A drag of files takes all of the pointer until it ends (dnd.c). */
    if (dnd_active()) {
        dnd_pointer(e);
        set_cursor(WM_CURSOR_ARROW, e->x, e->y);
        return;
    }
    /* The root dialog up (K484): presses outside it do nothing (no
     * taskbar, no other window, no wallpaper); the pointer still moves. */
    struct window *root = portal_root_window();
    if (root != NULL && !windows_dragging() && !window_contains(root, e->x, e->y)) {
        windows_pointer_away(e);
        set_cursor(WM_CURSOR_ARROW, e->x, e->y);
        return;
    }
    if (dnd_collecting())
        dnd_check_press();
    if (desktop.layout == LAYOUT_PANTHEON)
        panel_autohide_pointer(e->x, e->y);  /* the edge brings a hidden panel out */
    if (menu_layer_pointer(e)) {
        set_cursor(WM_CURSOR_ARROW, e->x, e->y);
        return;
    }
    if (panel_resizing()) {
        panel_resize_pointer(e);        /* its edge held: all of the pointer */
        goto cursor;
    } else if (icons_grabbing()) {
        icons_pointer(e);               /* a press on the wallpaper: all of it */
    } else if (windows_dragging()) {
        windows_pointer(e);
    } else if (popup.kind != POPUP_NONE &&
               (popup.grabbed || gfx_rect_contains(popup.rect, e->x, e->y))) {
        windows_pointer_away(e);
        if (popup.pointer != NULL)
            popup.pointer(e);
    } else {
        bool on_taskbar = gfx_rect_contains(bar_rect(), e->x, e->y) && !windows_bar_hidden();
        if (popup.kind != POPUP_NONE && pressed) {
            /* A click outside the pop-up closes it. On the taskbar the
             * click is used up, or clicking the Start button to close
             * the menu would open it again. */
            desktop.closed_by_press = popup.kind;
            popup_close();
            if (on_taskbar) {
                bar_pointer(e);         /* hover states only */
                goto cursor;
            }
        }
        if (bar_pointer(e)) {
            windows_pointer_away(e);
        } else if (micpill_pointer(e)) {
            windows_pointer_away(e);
        } else if (notify_pointer(e)) {
            windows_pointer_away(e);
        } else if (windows_pointer(e)) {
            /* used by a window */
        } else if (icons_pointer(e)) {
            /* an icon on the wallpaper, or a rubber band (icons.c) */
        } else if ((e->changed & BUTTON_RIGHT) &&
                   !(e->buttons & BUTTON_RIGHT)) {
            /* Right-click on the empty desktop. */
            desktop_menu_open(e->x, e->y);
        }
    }
cursor:
    cursor_update(e->x, e->y);
}

/* Super+Plus / Super+Minus and Super+Alt+arrows while the lens is on
 * (K792): true when the key was the lens's. With the lens off, nothing
 * here: the keys are the windows' as always. */
static bool magnify_key(const struct input_event *e)
{
    bool alt = (e->modifiers & MOD_ALT) != 0, ctrl = (e->modifiers & MOD_CTRL) != 0;
    if (ctrl)
        return false;
    if (!alt) {
        if (e->key == KEY_EQUAL || e->key == KEY_KP_PLUS)
            return magnify_person_zoom(+1);
        if (e->key == KEY_MINUS || e->key == KEY_KP_MINUS)
            return magnify_person_zoom(-1);
        return false;
    }
    switch (e->key) {
    case KEY_RIGHT: return magnify_person_size(WM_MAG_KEY_STEP, 0);
    case KEY_LEFT:  return magnify_person_size(-WM_MAG_KEY_STEP, 0);
    case KEY_DOWN:  return magnify_person_size(0, WM_MAG_KEY_STEP);
    case KEY_UP:    return magnify_person_size(0, -WM_MAG_KEY_STEP);
    default:        return false;
    }
}

static bool is_super(uint16_t key)
{
    return key == KEY_LEFT_SUPER || key == KEY_RIGHT_SUPER;
}

static void on_key(const struct input_event *e)
{
    desktop.modifiers = e->modifiers;
    bool press = e->action != KEY_ACTION_RELEASE;   /* press or repeat */
    if (e->action == KEY_ACTION_PRESS) {
        desktop.person_pressed = true;  /* WM_KEYBOARD_START's "the person asked" */
        desktop.person_pressed_at = desktop.now;
    }

    /* The media keys (K541; abi/input.h MEDIA KEYS) are past v1's
     * KEY_COUNT: a program built against v1 may size a table by it, so
     * none of them ever goes to a window. The volume keys are the
     * desktop's (volume.c); the track keys go to the media session
     * shown, or the one that last played (media.c, K1310 step 3). */
    if (e->key >= KEY_COUNT) {
        if (!media_key(e))
            (void)volume_media_key(e);
        return;
    }
    /* The root dialog up (K484): every key is its, and none of the
     * desktop's shortcuts work but Alt+F4, which closes it (= Cancel).
     * First of every hook (audit 15: Snip's capture screen took keys
     * before this and relied on its own later check). */
    struct window *root = portal_root_window();
    if (root != NULL) {
        super_alone = false;
        popup_close();
        if (snip_capturing())
            snip_screen_locked();       /* no capture while it is up */
        if (window_active() != root)
            window_activate(root);
        if (e->key == KEY_F4 && (e->modifiers & MOD_ALT) && e->action == KEY_ACTION_PRESS)
            window_ask_close(root);
        else
            windows_key(e);
        return;
    }
    /* Snip's capture screen takes every key but Super+L (snip.c). */
    if (snip_key(e))
        return;

    /* The Windows key alone opens the Start menu (or the launcher) - on its RELEASE, so
     * that Win+D and friends don't. */
    if (is_super(e->key)) {
        if (e->action == KEY_ACTION_PRESS)
            super_alone = true;
        else if (e->action == KEY_ACTION_RELEASE && super_alone) {
            super_alone = false;
            main_menu_toggle();
        }
        return;
    }
    if (press)
        super_alone = false;

    /* Alt+Tab, and everything while the switcher is up. */
    if (popup.kind == POPUP_SWITCHER ||
        (e->key == KEY_TAB && press && (e->modifiers & MOD_ALT))) {
        switcher_key(e);
        return;
    }
    /* Win+key shortcuts. */
    /* The Magnifier's zoom and size while its lens is on (K792; protocol.h,
     * THE PERSON'S KEYS): held keys repeat. */
    if ((e->modifiers & MOD_SUPER) && press && magnify_key(e))
        return;
    if ((e->modifiers & MOD_SUPER) && e->action == KEY_ACTION_PRESS) {
        struct window *w = window_active();
        switch (e->key) {
        case KEY_D:
            popup_close();
            windows_show_desktop();
            return;
        case KEY_R:
            popup_close();
            run_dialog_open();
            return;
        case KEY_L:
            (void)lock_screen();
            return;
        case KEY_F:
            stats_overlay_toggle();     /* frame times in the corner */
            return;
        case KEY_S:
            /* Super+Shift+S: Snip, to take a snip now (snip.c). */
            if (!(e->modifiers & MOD_SHIFT))
                break;
            popup_close();
            snip_start();
            return;
        case KEY_ESCAPE:
            /* The Magnifier's lens away at once, whatever has the keys
             * (protocol.h, THE MAGNIFIER); otherwise Esc as always. */
            if (magnify_person_off())
                return;
            break;
        case KEY_UP:
            if (w != NULL && !w->maximized && (w->flags & WM_FLAG_RESIZABLE))
                window_toggle_maximize(w);
            return;
        case KEY_DOWN:
            if (w != NULL && w->maximized && !w->fullscreen)
                window_toggle_maximize(w);
            else if (w != NULL && w->ops == NULL)
                window_minimize(w);
            return;
        default:
            break;
        }
    }
    /* Alt+F4 closes the active window. */
    if (e->key == KEY_F4 && (e->modifiers & MOD_ALT) && e->action == KEY_ACTION_PRESS) {
        struct window *w = window_active();
        if (w != NULL)
            window_ask_close(w);
        return;
    }
    if (menu_layer_key(e))
        return;
    /* Esc, Ctrl and Shift while files are dragged (dnd.c). */
    if (dnd_key(e))
        return;
    /* Ctrl+Space: Search (summon.c). Before the pop-ups, so it works with
     * the Start menu open too. */
    if (summon_key(e))
        return;
    if (popup.kind != POPUP_NONE && popup.key != NULL) {
        popup.key(e);
        return;
    }
    /* No window is active: the keys are the desktop icons' (F2, Delete,
     * Enter, the arrows...). */
    if (window_active() == NULL && icons_key(e))
        return;
    windows_key(e);
}

/* ============================================ idle lock, pointer prefs == */

/*
 * LOCKING AN IDLE SCREEN ([lock] idle_minutes in desktop.conf; 0 = never)
 * Every key and mouse event the desktop reads - whichever window it goes
 * to - marks the time; when nothing came for that many minutes the
 * screen locks, as with Super+L. The sum is prefs_idle_lock_in()
 * (desktop_prefs.h). Only a desktop that can unlock does it: one started
 * without anybody logged in (from the console, for a test) could never
 * be opened again. Asking the kernel to check a password we don't pass
 * (NULL) tells which: the session's own desktop gets -EFAULT for the bad
 * pointer at once, any other -EPERM or -ENOENT - and no delay either way.
 *
 * THE POINTER ([mouse] speed, left_handed, natural_scroll) AND THE
 * KEYBOARD ([keyboard] layout, repeat_delay, repeat_rate)
 * The kernel applies them (SYS_INPUT_CONFIG) but keeps them nowhere:
 * they are set from the settings when the desktop starts - after each
 * login, so each person gets their own - and again when they change.
 * The layout only when the setting changed (or at the start): `keymap`
 * in a terminal still switches it for the moment.
 */
static struct {
    uint64_t last_input;            /* uptime of the last key or movement  */
    uint32_t minutes;               /* [lock] idle_minutes, valid          */
} idle;

static void prefs_load(void)
{
    idle.minutes = prefs_idle_minutes(settings_get_int(desktop.settings, "lock",
                                                       "idle_minutes", 0));
    struct input_config want = prefs_input_config(
        prefs_mouse_speed(settings_get_int(desktop.settings, "mouse", "speed",
                                           INPUT_SPEED_DEFAULT)),
        settings_get_bool(desktop.settings, "mouse", "left_handed", false),
        settings_get_bool(desktop.settings, "mouse", "natural_scroll", false));
    want.repeat_delay_ms = (uint16_t)prefs_repeat_delay(
        settings_get_int(desktop.settings, "keyboard", "repeat_delay",
                         INPUT_REPEAT_DELAY_DEFAULT));
    want.repeat_rate = (uint16_t)prefs_repeat_rate(
        settings_get_int(desktop.settings, "keyboard", "repeat_rate",
                         INPUT_REPEAT_RATE_DEFAULT));
    struct input_config now;
    if (input_config_get(&now) == 0 &&
        (now.pointer_speed != want.pointer_speed || now.flags != want.flags ||
         now.repeat_delay_ms != want.repeat_delay_ms || now.repeat_rate != want.repeat_rate)) {
        int err = input_config_set(&want);
        if (err < 0)
            printf("desktop: can't set the pointer and the key repeat: %s\n",
                   error_name(err));
    }
    static char layout_applied[INPUT_LAYOUT_NAME_MAX];
    const char *layout = settings_get_string(desktop.settings, "keyboard", "layout", "");
    if (prefs_layout_name_ok(layout) && strcmp(layout, layout_applied) != 0) {
        strlcpy(layout_applied, layout, sizeof layout_applied);
        int err = input_set_layout(layout);
        if (err < 0)
            printf("desktop: can't switch to the keyboard layout '%s': %s\n", layout,
                   error_name(err));
        else
            vkeys_layout_changed();     /* the on-screen keys follow now (K788) */
    }
}

/* Lock if it has been idle long enough; returns ms until it should look
 * again (UINT64_MAX: never). */
static uint64_t idle_tick(void)
{
    if (!lock_possible() || lock_requested())
        return UINT64_MAX;          /* the cover going away starts it over */
    uint64_t wait = prefs_idle_lock_in(desktop.now, idle.last_input, idle.minutes);
    if (wait == 0) {
        if (lock_screen() < 0)
            idle.last_input = desktop.now;  /* don't ask again at once */
        return UINT64_MAX;
    }
    return wait;
}

/* Returns false when the input is gone (Ctrl+Alt+Backspace). */
static bool read_input(void)
{
    struct input_event events[INPUT_BATCH];
    for (;;) {
        long n = input_read(desktop.input, events, INPUT_BATCH, 0);
        if (n == -EPIPE)
            return false;
        if (n <= 0)
            return true;
        idle.last_input = uptime_ms();  /* someone is there */
        for (long i = 0; i < n; i++) {
            const struct input_event *e = &events[i];
            desktop.now = uptime_ms();
            desktop.now_ns = uptime_ns();
            if (e->type == INPUT_EVENT_POINTER)
                on_pointer(e);
            else if (e->type == INPUT_EVENT_KEY)
                on_key(e);
            else if (e->type == INPUT_EVENT_EXPOSE)
                lock_exposed();     /* the secure screen went away: redraw */
            /* INPUT_EVENT_OVERFLOW: some were lost; nothing to repair -
             * the next pointer event carries the full state. */
        }
        remove_doomed();
        if (n < INPUT_BATCH)
            return true;
    }
}

/* ============================================================= the beat == */

uint64_t desk_beat_after(uint64_t period)
{
    uint64_t at = desktop.now + (period > DESK_BEAT_EARLY_MS ? period - DESK_BEAT_EARLY_MS : 0);
    return (at + DESK_BEAT_MS - 1) / DESK_BEAT_MS * DESK_BEAT_MS;
}

uint64_t desk_beat_wait(uint64_t period)
{
    uint64_t at = desk_beat_after(period);
    return at > desktop.now ? at - desktop.now : 0;
}

/*
 * A wait the loop is about to make, of a second or more, ends on the beat
 * instead (up to DESK_BEAT_EARLY_MS early, or later by less than a beat):
 * a time-out of a poll that counts "1000 ms from now" on its own clock
 * (transferk's, transfers.c) is folded into the beat's wake-up. Shorter
 * waits (animations, a pop-up's delay) are left alone.
 */
static uint64_t on_the_beat(uint64_t timeout)
{
    if (timeout == UINT64_MAX || timeout < DESK_BEAT_MS - DESK_BEAT_EARLY_MS)
        return timeout;
    if (timeout > UINT64_MAX / 2)
        return timeout;
    return desk_beat_wait(timeout);
}

/* =========================================================== start-up == */

/*
 * The wallpaper, from the settings (res/defaults/desktop.conf):
 *   wallpaper.file   a picture (BMP, PNG, JPEG, GIF); "" for none
 *   wallpaper.fit    "fill"    cover the screen, cropped to its shape
 *                    "fit"     all of it, on the gradient (bands at the sides)
 *                    "stretch" the screen's shape, whatever the picture's
 * Behind it (and instead of it, when there is none or it can't be read) a
 * plain Windows 7-like blue gradient. The picture is decoded by a worker
 * thread (wallpaper.c: an untrusted file never holds the main loop); the
 * gradient shows until it is ready, and stays if it can't be shown.
 */

/* Before the wallpapers became PNG files they were /res/wallpaper.bmp,
 * dusk.bmp and aurora.bmp; a setting saved then still finds its picture. */
static const char *current_wallpaper_name(const char *file)
{
    static const char *const renamed[][2] = {
        { "/res/wallpaper.bmp", "/res/wallpaper.png" },
        { "/res/dusk.bmp", "/res/dusk.png" },
        { "/res/aurora.bmp", "/res/aurora.png" },
    };
    for (size_t i = 0; i < sizeof renamed / sizeof renamed[0]; i++)
        if (strcmp(file, renamed[i][0]) == 0)
            return renamed[i][1];
    return file;
}

/* Paint the wallpaper the settings ask for, if that isn't the one shown. */
static void update_wallpaper(void)
{
    const char *file = current_wallpaper_name(settings_get_string(desktop.settings, "wallpaper",
                                                                  "file", WALLPAPER_DEFAULT));
    const char *fit = settings_get_string(desktop.settings, "wallpaper", "fit", "fill");
    if (strcmp(file, desktop.wallpaper_shown) == 0 && strcmp(fit, desktop.wallpaper_fit) == 0)
        return;
    strlcpy(desktop.wallpaper_shown, file, sizeof desktop.wallpaper_shown);
    strlcpy(desktop.wallpaper_fit, fit, sizeof desktop.wallpaper_fit);
    wallpaper_show(file, fit);          /* the gradient now, the picture later */
    damage_all();
}

static bool load_wallpaper(void)
{
    if (gfx_surface_alloc(&desktop.wallpaper, desktop.width, desktop.height) < 0)
        return false;
    /* No settings object (out of memory): the defaults, from the fallbacks. */
    desktop.settings = settings_open("desktop");
    desktop.system = settings_open(SYSTEM_PREFS_DOMAIN);
    desk_settings_init();               /* a short lock wait (saving.c) */
    system_choices_refresh(true);       /* serial 1: differs from all-zero */
    lock_look_send();                   /* the curtain follows the person (K580) */
    desktop.wallpaper_shown[0] = '\x01';  /* matches no file: paint now */
    update_wallpaper();
    /* The first frame normally shows the picture; a slow or hostile file
     * can't hold the start longer than this (it comes when it is ready). */
    wallpaper_wait(WALLPAPER_START_WAIT_MS);
    return true;
}

static int start_up(void)
{
    /* The screen and the input are only given to the foreground program
     * - the one the shell started and is waiting for. */
    int err = gfx_display_open(&desktop.display);
    if (err < 0) {
        printf("desktop: can't open the screen: %s\n", error_name(err));
        return err;
    }
    /* With the media keys (K541): the desktop handles them itself and
     * never hands them to a window (on_key). */
    desktop.input = input_open_flags(INPUT_OPEN_MEDIA_KEYS);
    if (desktop.input < 0) {
        gfx_display_close(&desktop.display);
        struct input_explain why;
        const char *text = input_refusal(INPUT_EXPLAIN_OPEN, desktop.input, &why);
        printf("desktop: can't open the keyboard and mouse: %s%s%s\n",
               error_name(desktop.input), text != NULL ? " - " : "", text != NULL ? text : "");
        return desktop.input;
    }
    desktop.width = desktop.display.frame.width;
    desktop.height = desktop.display.frame.height;
    desktop.work = gfx_rect_make(0, PANEL_HEIGHT, desktop.width, desktop.height - PANEL_HEIGHT);

    desktop.port = port_create();
    err = desktop.port < 0 ? desktop.port : port_publish(desktop.port, WM_PORT_NAME);
    if (err < 0) {
        handle_close(desktop.input);
        gfx_display_close(&desktop.display);
        printf("desktop: can't publish the \"%s\" port: %s%s\n", WM_PORT_NAME, error_name(err),
               err == -EEXIST ? " (is a desktop already running?)" : "");
        return err;
    }

    desktop.font = gfx_font_get(GFX_FONT_SANS, 13);
    desktop.font_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    desktop.font_small = gfx_font_get(GFX_FONT_SANS, 11);
    desktop.font_large = gfx_font_get(GFX_FONT_SANS, 20);
    desktop.font_huge = gfx_font_get(GFX_FONT_SANS, 28);
    if (!load_wallpaper()) {
        handle_close(desktop.port);
        handle_close(desktop.input);
        gfx_display_close(&desktop.display);
        printf("desktop: not enough memory for the screen\n");
        return -ENOMEM;
    }

    struct input_state st;
    if (input_state(&st) == 0) {
        desktop.pointer_x = st.x;
        desktop.pointer_y = st.y;
        desktop.buttons = st.buttons;
        desktop.modifiers = st.modifiers;
    }
    desktop.cursor = WM_CURSOR_ARROW;
    desktop.now = uptime_ms();
    desktop.now_ns = uptime_ns();
    desktop.pid = getpid();
    struct account_entry me;
    desktop.uid = identity(&me) == 0 ? me.uid : 0;
    compose_init();
    portal_init();
    layout_load();
    brightness_load();
    idle.last_input = desktop.now;
    prefs_load();
    icons_init();
    bar_changed();
    damage_all();
    return 0;
}

static void shut_down(void)
{
    transfers_stop();
    notify_record_flush();              /* what was counted since the last save */
    /* Dropping every program: they see our port hang up and get
     * WM_EVENT_GONE; the wm library then gives up its windows. */
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].used)
            client_remove(&clients[i]);
    handle_close(desktop.port);
    handle_close(desktop.input);
    gfx_display_close(&desktop.display);
    wallpaper_stop();
    desk_save_flush();                  /* choices still waiting to be saved */
    gfx_surface_free(&desktop.wallpaper);
    settings_close(desktop.settings);
    settings_close(desktop.system);
}

/* ========================================================== main loop == */

int main(int argc, char **argv)
{
    bool stats = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--stats") == 0) {
            stats = true;
        } else if (strcmp(argv[i], "--selftest") == 0 && argc == 2) {
            /* The icons' rules (names, drops, the Trash, the rename box,
             * the grid's places, the copy queue) in /tmp, without a
             * screen: for
             * src/proc/desktop_dnd_test.c. */
            return icons_selftest(NULL);
        } else if (strcmp(argv[i], "--selftest") == 0 && i == 1 && argc == 3 &&
                   (strcmp(argv[2], "trash-rename") == 0 || strcmp(argv[2], "places") == 0 ||
                    strcmp(argv[2], "jobs") == 0)) {
            /* One part: a drop on the Trash and the rename box, the
             * icons' places, or the copy queue. */
            return icons_selftest(argv[2]);
        } else if (strcmp(argv[i], "--selftest") == 0 && i == 1 && argc >= 3 &&
                   strcmp(argv[2], "shell") == 0) {
            /* The Pantheon screen and its drop-downs, without a screen. */
            for (int k = 3; k < argc; k++)
                if (!golden_option(argc, argv, &k)) {
                    printf("usage: desktop --selftest shell [--golden-out DIR]\n");
                    return 2;
                }
            return shell_scene();
        } else if (strcmp(argv[i], "--selftest") == 0 && i == 1 && argc >= 3 &&
                   strcmp(argv[2], "dialogs") == 0) {
            /* The desktop's own dialogs without a screen: their pictures
             * (and, with --golden-out DIR, saved there). */
            for (int k = 3; k < argc; k++)
                if (!golden_option(argc, argv, &k)) {
                    printf("usage: desktop --selftest dialogs [--golden-out DIR]\n");
                    return 2;
                }
            return dialogs_selftest();
        } else if (strcmp(argv[i], "--selftest") == 0 && i == 1 && argc == 3 &&
                   strcmp(argv[2], "windows") == 0) {
            /* Where closed windows come back (K193), without a screen. */
            return windows_selftest();
        } else if (strcmp(argv[i], "--selftest") == 0 && i == 1 && argc == 3 &&
                   strcmp(argv[2], "wallpaper") == 0) {
            /* The wallpaper's worker (audit 15, r2 F4), without a screen. */
            return wallpaper_selftest();
        } else if (strcmp(argv[i], "--selftest") == 0 && i == 1 && argc == 3 &&
                   strcmp(argv[2], "saving") == 0) {
            /* The choices saved after a burst, the short lock wait (audit
             * 15, r4 X5), in /tmp. */
            return saving_selftest();
        } else if (strcmp(argv[i], "--run-startup") == 0 && i == 1 &&
                   (argc == 2 || (argc == 4 && strcmp(argv[2], "--measure") == 0))) {
            /* The startup apps alone, without a screen (tests; by hand):
             * the same rules as at login; with --measure, their impact
             * over MS milliseconds too. Exit code: how many started. */
            uint64_t measure = 0;
            if (argc == 4) {
                int64_t ms;
                if (!parse_int(argv[3], &ms) || ms <= 0 || ms > 600000) {
                    printf("desktop: --measure takes milliseconds, 1 to 600000\n");
                    return 2;
                }
                measure = (uint64_t)ms;
            }
            return startup_apps_run(false, measure);
        } else {
            printf("usage: desktop [--stats]   (--stats: show frame times, as Super+F)\n"
                   "       desktop --selftest [trash-rename | places | jobs | windows | wallpaper |\n"
                   "                          saving]\n"
                   "       desktop --selftest dialogs [--golden-out DIR]\n"
                   "       desktop --selftest shell [--golden-out DIR]\n"
                   "                         the desktop's dialogs and their pictures\n"
                   "                         check the desktop icons' rules in /tmp (or only\n"
                   "                         a drop on the Trash and the rename box, the\n"
                   "                         icons' places, or the copy queue)\n"
                   "       desktop --run-startup [--measure MS]\n"
                   "                         start the startup apps now (and measure their\n"
                   "                         impact over MS milliseconds), then exit\n");
            return 2;
        }
    }
    apps_catalog_init();                /* the built-in and installed apps */
    int err = start_up();
    if (err < 0)
        return 1;
    if (stats)
        stats_overlay_toggle();

    uint64_t next_reap = desk_beat_after(REAP_MS);
    uint64_t next_settings = desk_beat_after(SETTINGS_MS);
    bool frames_shown = false, told_ready = false;
    while (!desktop.quit) {
        desktop.now = uptime_ms();
        desktop.now_ns = uptime_ns();
        /* Kovalen Look follows the windows: the last round's events may
         * have maximized, raised or closed the one in it. */
        klook_update();

        /* Timed things: the clock, delayed pop-ups, "(Not Responding)",
         * finished programs. Each says when it next needs us. */
        uint64_t timeout = bar_tick();
        uint64_t t = windows_tick();
        if (t < timeout)
            timeout = t;
        t = volume_tick();
        if (t < timeout)
            timeout = t;
        t = net_status_tick();
        if (t < timeout)
            timeout = t;
        t = battery_tick();
        if (t < timeout)
            timeout = t;
        t = notify_tick();
        if (t < timeout)
            timeout = t;
        t = micpill_tick();
        if (t < timeout)
            timeout = t;
        t = idle_tick();
        if (t < timeout)
            timeout = t;
        t = stats_tick();
        if (t < timeout)
            timeout = t;
        t = icons_tick();
        if (t < timeout)
            timeout = t;
        t = dialogs_tick();
        if (t < timeout)
            timeout = t;
        t = snip_tick();
        if (t < timeout)
            timeout = t;
        t = transfers_tick();
        if (t < timeout)
            timeout = t;
        t = launcher_tick();            /* K1035: a drag's edge scrolling */
        if (t < timeout)
            timeout = t;
        t = desk_save_tick();           /* choices saved after a burst (saving.c) */
        if (t < timeout)
            timeout = t;
        t = wallpaper_tick();           /* a picture decoded by the worker */
        if (t < timeout)
            timeout = t;
        t = portal_tick();              /* a root dialog's queued finish */
        if (t < timeout)
            timeout = t;
        if (desktop.now >= next_reap) {
            apps_reap();
            portal_reap();
            portal_agents();
            portal_mic();
            portal_camera();
            portal_stop_key();
            next_reap = desk_beat_after(REAP_MS);
        }
        /* The root dialog holds the screen while it is up (K484): each
         * pass, after whatever the last batch of messages changed. */
        portal_root_guard();
        /* The on-screen keyboard is told where its keys go now (only
         * when that changed), and keys it held for a window that lost
         * them are let go (vkeys.c). */
        vkeys_tick();
        if (next_reap - desktop.now < timeout)
            timeout = next_reap - desktop.now;
        /* Settings changed by `config set desktop ...` (or Notepad) show
         * within SETTINGS_MS. Reading a small file every 2 s is cheap. */
        if (desktop.now >= next_settings) {
            if (settings_refresh(desktop.settings)) {
                update_wallpaper();
                layout_load();
                brightness_load();
                prefs_load();
                battery_settings_changed();
                panel_settings_changed();
                icons_settings_changed();   /* the saved places ([icons]) */
                notify_settings_changed();  /* pop-ups, their place ([notifications]) */
            }
            system_choices_refresh(settings_refresh(desktop.system));
            lock_look_send();               /* the curtain's look, if it changed */
            next_settings = desk_beat_after(SETTINGS_MS);
        }
        if (next_settings - desktop.now < timeout)
            timeout = next_settings - desktop.now;
        timeout = on_the_beat(timeout);

        /* Busy programs' backlogs: retry soon. */
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].used) {
                flush_backlog(&clients[i]);
                if (clients[i].backlog_count > 0 && timeout > RETRY_MS)
                    timeout = RETRY_MS;
            }
        remove_doomed();

        /*
         * The frame clock (compose.c): at most one frame per refresh slot.
         * A program presenting as fast as it can - or a stream of pointer
         * events - would otherwise have the desktop recompose and copy to
         * the screen for each one, eating the CPU those programs need and
         * showing frames the screen never displays. Damage collected
         * meanwhile is drawn in one go. Waiting: handle_wait counts in
         * milliseconds, so it is asked to wake a little early, and the
         * rest (under 1.5 ms) is slept to the nanosecond.
         */
        if (compose_pending()) {
            uint64_t now_ns = uptime_ns();
            uint64_t due = compose_due(now_ns);
            if (due > now_ns + 1500000) {
                uint64_t wait = (due - now_ns - 1000000) / 1000000;
                if (wait < timeout)
                    timeout = wait;
            } else {
                if (due > now_ns)
                    clock_sleep_ns(CLOCK_ID_MONOTONIC, CLOCK_SLEEP_ABSOLUTE, due, NULL);
                desktop.now = uptime_ms();
                desktop.now_ns = uptime_ns();
                compose_frame();
                frames_shown = true;
                /* A frame may have queued messages (acknowledgements,
                 * frame callbacks): send what the programs will take now. */
                for (int i = 0; i < MAX_CLIENTS; i++)
                    if (clients[i].used)
                        flush_backlog(&clients[i]);
                remove_doomed();
                if (desktop.quit)
                    break;
                continue;               /* look again at what is due */
            }
        }
        if (desktop.quit)
            break;

        /* The first frame is on the screen and input is read from here
         * on: tell the session (it tells a broken start from a crash of a
         * working desktop by this). */
        if (!told_ready && frames_shown) {
            /* The first desktop of this login (not one started again
             * after a crash) starts the person's startup apps. */
            if (login_ready() == LOGIN_READY_FIRST) {
                startup_apps_run(true, STARTUP_IMPACT_WINDOW_MS);
                keep_files_offer();
            }
            told_ready = true;
            boot_warning_once();
        }

        /* Presents that damaged nothing are answered now, not at some
         * later frame (compose.c), and what that queued is sent. */
        if (compose_ack_idle()) {
            for (int i = 0; i < MAX_CLIENTS; i++)
                if (clients[i].used)
                    flush_backlog(&clients[i]);
            remove_doomed();
            if (desktop.quit)
                break;
        }

        /* Sleep until something happens. */
        struct handle_wait items[4 + MAX_CLIENTS];
        int owner[4 + MAX_CLIENTS];
        int64_t owner_pid[4 + MAX_CLIENTS];
        size_t count = 0;
        items[count++] = (struct handle_wait){ .handle = desktop.input, .wanted = HANDLE_READABLE };
        items[count++] = (struct handle_wait){ .handle = desktop.display.handle, .wanted = 0 };
        items[count++] = (struct handle_wait){ .handle = desktop.port, .wanted = HANDLE_READABLE };
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].used) {
                owner[count] = i;
                owner_pid[count] = clients[i].pid;
                items[count++] = (struct handle_wait){ .handle = clients[i].port, .wanted = 0 };
            }
        size_t clients_end = count;
        /* transferk's events for the panel (transfers.c), after the
         * clients: not a client's port, never doomed. */
        int transfer_port = transfers_port();
        if (transfer_port >= 0)
            items[count++] = (struct handle_wait){ .handle = transfer_port,
                                                   .wanted = HANDLE_READABLE };
        long ready = handle_wait(items, count, timeout);
        if (ready < 0 && ready != -ETIMEDOUT) {
            if (ready == -EINTR)
                break;                  /* we are being stopped */
            sleep_ms(RETRY_MS);         /* shouldn't happen; don't spin */
            continue;
        }
        desktop.now = uptime_ms();
        desktop.now_ns = uptime_ns();
        if (items[1].ready & (HANDLE_HUNG_UP | HANDLE_INVALID))
            break;                      /* Ctrl+Alt+Backspace took the screen */
        if (!read_input())
            break;
        if (items[2].ready & HANDLE_READABLE)
            read_messages();
        /* read_messages() above may have ended a client and given its
         * slot (and even the same handle number) to a NEW one: only the
         * client we waited on may be doomed for that port's hang-up. */
        if (transfer_port >= 0 && (items[clients_end].ready & HANDLE_READABLE) &&
            transfers_port() == transfer_port)
            transfers_read();
        for (size_t i = 3; i < clients_end; i++) {
            struct client *c = &clients[owner[i]];
            if ((items[i].ready & (HANDLE_HUNG_UP | HANDLE_INVALID)) && c->used &&
                c->port == items[i].handle && c->pid == owner_pid[i])
                doom(c);
        }
        remove_doomed();
    }
    shut_down();
    return 0;
}
