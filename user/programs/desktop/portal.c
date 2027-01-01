/*
 * portal.c - the system file chooser's go-between (TK5a; wm/protocol.h
 * WM_CHOOSE, docs/TOOLKIT.md section 9).
 *
 * WHY THE DESKTOP. A program asks for a file over the window protocol it
 * already speaks; the desktop starts /bin/portalk for that one request,
 * as the person (the desktop runs as them), and carries the answer back.
 * So there is no global service and no new port name for anyone to take
 * first, and several people logged in each get their own. The desktop
 * trusts a portal's messages (WM_PORTAL_*) only from a process it started
 * itself from /bin/portalk, by the pid the kernel stamps on each message
 * (pids are never reused); a portal needs no hello for them. Windows of
 * such a process get the system mark (windows.c), which the desktop
 * draws and no program can.
 *
 * A TICKET is one request, from WM_CHOOSE to its last answer:
 *
 *   ASKED      the portal runs; no answer yet. A Save's portal sends its
 *              own port first (WM_PORTAL_PORT, before its window). The
 *              program goes: a Save's portal is told to drop the save
 *              (WM_EV_PORTAL_FINISH, commit 0, waiting on its port) and
 *              its window is asked to close, so a temporary file the
 *              person's Save just made is removed by the portal itself
 *              (K485); any other portal has made no file and is stopped
 *              (kill). The portal ends without an answer: the program
 *              hears -EPIPE.
 *   SAVING     a Save was answered with the temporary file; the program
 *              writes it. The program goes: the portal is told to throw
 *              it away (WM_EV_PORTAL_FINISH, commit 0).
 *   FINISHING  WM_SAVE_FINISH went to the portal; WM_PORTAL_SAVED comes
 *              back and is passed on. The portal ends first: -EPIPE.
 *
 * A ticket ends when its last answer went out AND its portal process
 * has ended (reaped here: portal_reap, every REAP_MS from the main loop).
 *
 * Limits: WM_CHOOSE_OPEN_MAX tickets per program, WM_CHOOSE_TOTAL_MAX in
 * all (-EBUSY past them). A program's start path is collected in pieces
 * before its WM_CHOOSE (STARTS slots, the oldest reused).
 *
 * ROOT WORK (TK5c; protocol.h "ROOT WORK"). WM_CHOOSE with mode
 * WM_CHOOSE_ROOT starts `portalk root ...`: the system's root dialog,
 * which shows the job and has the kernel ask for root's password on its
 * secure screen (K1400: never in a window) and start the job
 * (abi/syscall.h LOGIN_ROOT_RUN - the kernel accepts it only from the
 * portalk this desktop started and named for it with LOGIN_ROOT_DIALOG,
 * K488: not from a file chooser's or a question's portalk). A pid named
 * once stays named until its job starts or another dialog is named; one
 * that ended can do nothing with it (pids are never reused). One at a
 * time. While it is up it holds the screen (portal_root_guard, K484): no full screen, on top, focused,
 * presses outside it and the desktop's own shortcuts ignored. For an
 * install the person must be able to read the file themselves.
 * A program whose root dialog ended without the work done (cancelled,
 * refused, the dialog died) must wait before it may ask again (ROOT_QUIET:
 * 2 s, doubling to 2 minutes; -EAGAIN meanwhile), so a program can't
 * put the dialog back up as fast as the person closes it and lock them
 * out of their own screen (security review of TK5c, finding 4). The wait
 * is kept by the kernel's word on the program, not its file name (audit
 * 15, gates_root_quiet_key): a system program in /bin by its path, every
 * other program under one shared key - a copy under another name waits
 * with the rest. The dialog names a system program by its name and any
 * other by its full path (gates_root_who).
 *
 * AGENTS' QUESTIONS (TK5b; abi/agent.h AGENT_ASK, docs/AGENTS.md 2.4).
 * Every REAP_MS the desktop reads the questions its person's agents are
 * waiting on (AGENT_QUESTIONS: the kernel shows a person only their own
 * agents'). For a new one it starts `portalk agent ID`, which reads the
 * question from the kernel itself and answers it there, with the
 * person's rights; its window carries the system mark like a chooser's.
 * The system setting [agents] requests = never answers each question
 * "denied by your setting" here instead, without a window. A question
 * that ends while its window is up (answered from the console, its time
 * ran out, the agent was stopped) closes the window. A question is shown
 * once: one whose window went away unanswered (a crash) is not shown
 * again, and runs out by itself (AGENT_ASK_WAIT_MS).
 *
 * THE STOP KEY (K434; abi/agent.h AGENT_STOP_KEY). Ctrl+Alt+Pause never
 * reaches a program: the kernel pauses every agent itself. Every REAP_MS
 * the desktop reads how many presses the kernel has handled; when the
 * count moves it shows a notice of what the last one did, so the person
 * sees the key worked (and how to resume) without reading a log. The
 * count at the desktop's start is the baseline: presses before this
 * session are not announced. A notice is at most REAP_MS late; several
 * presses inside one look are one notice (they did the same thing).
 */
#include "desktop.h"
#include "wm/choose.h"
#include "security.h"
#include "gates.h"

#define PORTAL_PROGRAM  "/bin/portalk"
#define STARTS          WM_CHOOSE_TOTAL_MAX

enum ticket_state { T_FREE, T_ASKED, T_SAVING, T_FINISHING, T_DONE };

struct ticket {
    enum ticket_state state;
    uint32_t id;                        /* the portal's ticket number      */
    int64_t  app_pid;                   /* the program that asked          */
    uint32_t request;                   /* ... and its number              */
    uint32_t window;                    /* its window it is for, or 0      */
    uint8_t  mode;
    int64_t  portal_pid;                /* kept after it ended: its last
                                           messages may still be queued    */
    bool     portal_checked;            /* its identity was looked at      */
    bool     ended;                     /* the portal process has ended    */
    uint64_t ended_at;                  /* ... since (desktop.now)         */
    int      finish_port;               /* a Save's: SEND, or -1           */
    bool     told;                      /* a finish (keep or drop) went to
                                           the portal                      */
    bool     finish_queued;             /* ... is waiting for room on its
                                           port (portal_tick sends it)     */
    bool     finish_commit;             /* ... keep (true) or drop         */
    char     path[FILE_PATH_MAX];       /* the answer's, in pieces         */
    uint32_t path_got;
    bool     placed;                    /* its window was put over the app's */
    uint64_t done_at;                   /* T_DONE since (desktop.now)      */
    char     quiet[PROCESS_DETAIL_TEXT_MAX];    /* its back-off key (root) */
};

/* A finish queued on a full portal port is tried again this often. */
#define PORTAL_FINISH_RETRY_MS 5

/* A portal owes nothing more after T_DONE; one still running this long
 * after is stopped, so a stuck one can't hold a slot for ever. A Save's
 * portal that was told to drop its save removes the temporary file and
 * ends well before; only one that is stuck can leave it behind, named as
 * a safe save's leftover (lib/safesave.c). */
#define DONE_GRACE_MS   10000
/* A portal that ended sent its last messages before it did, but they may
 * still wait in our queue behind other programs' (a pass reads
 * MESSAGE_BATCH): what it still owes is answered -EPIPE only this long
 * after its end, so a real answer is never beaten by a false one. */
#define ENDED_GRACE_MS  2000

static struct ticket tickets[WM_CHOOSE_TOTAL_MAX];

/* The root dialog's back-off (audit 15): a system program's by its path
 * (the kernel's, so a program can't dodge it by a new pid or a new window
 * title), and one shared by every other program (gates_root_quiet_key:
 * copies under new names don't each start afresh). A full table drops its
 * entry that can ask soonest. */
#define ROOT_QUIET_SLOTS   8
#define ROOT_QUIET_FIRST   2000ULL      /* ms after the first no           */
#define ROOT_QUIET_MAX     120000ULL    /* ms, the longest wait            */
static struct {
    bool     used;
    char     key[PROCESS_DETAIL_TEXT_MAX];  /* "": the non-system programs' */
    uint64_t wait;                      /* the current wait, ms            */
    uint64_t until;                     /* desktop.now it may ask again    */
} root_quiet[ROOT_QUIET_SLOTS];
static uint32_t next_ticket = 1;

/* Start paths sent before a WM_CHOOSE (WM_CHOOSE_PATH). */
static struct {
    int64_t  pid;                       /* 0: free                         */
    uint32_t request;
    uint32_t got;
    uint64_t age;
    char     path[FILE_PATH_MAX];
} starts[STARTS];
static uint64_t start_clock;

/* ------------------------------------------------------------ helpers -- */

static int root_quiet_find(const char *key)
{
    for (int i = 0; i < ROOT_QUIET_SLOTS; i++)
        if (root_quiet[i].used && strcmp(root_quiet[i].key, key) == 0)
            return i;
    return -1;
}

/* A root dialog for `key` ended without the work done: its next wait
 * doubles. */
static void root_quiet_note(const char *key)
{
    int i = root_quiet_find(key);
    if (i < 0) {
        i = 0;
        for (int k = 0; k < ROOT_QUIET_SLOTS; k++) {
            if (!root_quiet[k].used) {
                i = k;
                break;
            }
            if (root_quiet[k].until < root_quiet[i].until)
                i = k;
        }
        memset(&root_quiet[i], 0, sizeof root_quiet[i]);
        root_quiet[i].used = true;
        strlcpy(root_quiet[i].key, key, sizeof root_quiet[i].key);
    }
    uint64_t wait = root_quiet[i].wait == 0 ? ROOT_QUIET_FIRST : root_quiet[i].wait * 2;
    if (wait > ROOT_QUIET_MAX)
        wait = ROOT_QUIET_MAX;
    root_quiet[i].wait = wait;
    root_quiet[i].until = desktop.now + wait;
}

/* The work was done: the program starts afresh. */
static void root_quiet_clear(const char *key)
{
    int i = root_quiet_find(key);
    if (i >= 0)
        memset(&root_quiet[i], 0, sizeof root_quiet[i]);
}

static bool root_quiet_now(const char *key)
{
    int i = root_quiet_find(key);
    return i >= 0 && desktop.now < root_quiet[i].until;
}


static struct ticket *ticket_of_portal(int64_t pid)
{
    for (int i = 0; i < WM_CHOOSE_TOTAL_MAX; i++)
        if (tickets[i].state != T_FREE && tickets[i].portal_pid == pid && pid > 0)
            return &tickets[i];
    return NULL;
}

static struct ticket *ticket_of_app(int64_t pid, uint32_t request)
{
    for (int i = 0; i < WM_CHOOSE_TOTAL_MAX; i++)
        if (tickets[i].state != T_FREE && tickets[i].state != T_DONE &&
            tickets[i].app_pid == pid && tickets[i].request == request)
            return &tickets[i];
    return NULL;
}

static void answer_app(int64_t app_pid, uint32_t request, int status, uint8_t mode,
                       const char *path, int handle, uint32_t rights)
{
    struct client *c = client_of(app_pid);
    if (c == NULL) {
        if (handle >= 0)
            handle_close(handle);
        return;
    }
    size_t length = status == 0 && path != NULL ? strlen(path) : 0;
    for (size_t offset = 0; offset < length; offset += WM_PATH_PIECE) {
        struct wm_path_piece p;
        memset(&p, 0, sizeof p);
        p.header.type = WM_EV_CHOSEN_PATH;
        p.request = request;
        p.offset = (uint16_t)offset;
        p.length = (uint16_t)(length - offset < WM_PATH_PIECE ? length - offset : WM_PATH_PIECE);
        memcpy(p.bytes, path + offset, p.length);
        client_send(c, &p, offsetof(struct wm_path_piece, bytes) + p.length, -1);
    }
    struct wm_ev_chosen m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_CHOSEN;
    m.request = request;
    m.status = status;
    m.mode = mode;
    m.path_length = (uint32_t)length;
    client_send_rights(c, &m, sizeof m, status == 0 ? handle : -1, rights);
    if (status != 0 && handle >= 0)
        handle_close(handle);
}

static void answer_saved(int64_t app_pid, uint32_t request, int status)
{
    struct client *c = client_of(app_pid);
    if (c == NULL)
        return;
    struct wm_ev_saved m = { { WM_EV_SAVED, 0 }, request, status };
    client_send(c, &m, sizeof m, -1);
}

/* One try at sending the queued finish. */
static void try_finish(struct ticket *t)
{
    struct wm_portal_finish m = { { WM_EV_PORTAL_FINISH, 0 }, t->id,
                                  t->finish_commit ? 1u : 0u };
    int err = port_send(t->finish_port, &m, sizeof m, NO_HANDLE, 0);
    if (err == 0)
        t->told = true;
    if (err != -EAGAIN)
        t->finish_queued = false;       /* sent, or it never will be */
}

/*
 * Tell a Save's portal to keep or drop the file. False if it can't be.
 * The portal waits on this port and nothing else, so it is never full for
 * long - but the main loop never waits for it either (audit 15, r3 F11:
 * this used to sleep up to 100 ms per ticket, holding every program and
 * the frame clock): a full port queues the finish, and portal_tick sends
 * it as soon as there is room, while the portal runs. When the portal
 * ends first, portal_reap answers what is still owed (-EPIPE), as for any
 * portal that went.
 */
static bool send_finish(struct ticket *t, bool commit)
{
    if (t->finish_port < 0)
        return false;
    t->finish_commit = commit;
    t->finish_queued = true;
    try_finish(t);
    return t->told || t->finish_queued;
}

uint64_t portal_tick(void)
{
    bool waiting = false;
    for (int i = 0; i < WM_CHOOSE_TOTAL_MAX; i++) {
        struct ticket *t = &tickets[i];
        if (t->state == T_FREE || !t->finish_queued)
            continue;
        if (t->finish_port < 0) {
            t->finish_queued = false;
            continue;
        }
        try_finish(t);
        waiting |= t->finish_queued;
    }
    return waiting ? PORTAL_FINISH_RETRY_MS : UINT64_MAX;
}

static void ticket_release(struct ticket *t)
{
    if (t->finish_port >= 0)
        handle_close(t->finish_port);
    memset(t, 0, sizeof *t);
    t->finish_port = -1;
}

/* The program's side is over; free the ticket once its portal has gone. */
static void ticket_done(struct ticket *t)
{
    t->state = T_DONE;
    t->done_at = desktop.now;
    if (t->ended)
        ticket_release(t);
}

/* ------------------------------------------ from the asking program -- */

void portal_choose_path(struct client *c, const void *data, size_t size)
{
    const struct wm_path_piece *m = data;
    if (size < offsetof(struct wm_path_piece, bytes) || m->request == 0)
        return;
    /* A program holds at most WM_CHOOSE_OPEN_MAX slots: past that its own
     * oldest goes, never another program's that is still in use (one
     * program flooding pieces can't spoil another's request). */
    int slot = -1, oldest = 0, own = 0, own_oldest = -1;
    for (int i = 0; i < STARTS; i++) {
        if (starts[i].pid == c->pid && starts[i].request == m->request)
            slot = i;
        if (starts[i].pid == c->pid) {
            own++;
            if (own_oldest < 0 || starts[i].age < starts[own_oldest].age)
                own_oldest = i;
        }
        if (starts[i].age < starts[oldest].age)
            oldest = i;
    }
    if (slot < 0 && own >= WM_CHOOSE_OPEN_MAX)
        oldest = own_oldest;
    if (slot < 0) {
        slot = oldest;
        memset(&starts[slot], 0, sizeof starts[slot]);
        starts[slot].pid = c->pid;
        starts[slot].request = m->request;
    }
    starts[slot].age = ++start_clock;
    if (!wm_path_piece_take(m, size, starts[slot].path, &starts[slot].got))
        starts[slot].got = FILE_PATH_MAX;   /* spoilt: its WM_CHOOSE is refused */
}

void portal_choose(struct client *c, const void *data, size_t size)
{
    const struct wm_choose *m = data;
    if (size != sizeof *m || m->request == 0)
        return;                         /* no number to answer to */
    /* Its start path, taken out of the slot whatever happens next. */
    char start[FILE_PATH_MAX] = "";
    uint32_t start_got = 0;
    for (int i = 0; i < STARTS; i++)
        if (starts[i].pid == c->pid && starts[i].request == m->request) {
            memcpy(start, starts[i].path, sizeof start);
            start_got = starts[i].got;
            memset(&starts[i], 0, sizeof starts[i]);
        }
    bool good = wm_choose_fields_ok(m) &&
                (m->path_length == 0 ? start_got == 0
                                     : wm_path_piece_whole(start, start_got, m->path_length));
    struct window *w = m->header.window != 0 ? window_find(m->header.window) : NULL;
    if (m->header.window != 0 && (w == NULL || w->client != c))
        good = false;
    if (!good) {
        answer_app(c->pid, m->request, -EINVAL, m->mode, NULL, -1, 0);
        return;
    }
    bool root = m->mode == WM_CHOOSE_ROOT;
    int mine = 0, roots = 0;
    struct ticket *t = NULL;
    for (int i = 0; i < WM_CHOOSE_TOTAL_MAX; i++) {
        if (tickets[i].state != T_FREE && tickets[i].state != T_DONE &&
            tickets[i].app_pid == c->pid) {
            mine++;
            if (tickets[i].request == m->request)
                mine = WM_CHOOSE_OPEN_MAX;  /* that number is open already */
        }
        if (tickets[i].state == T_ASKED && tickets[i].mode == WM_CHOOSE_ROOT)
            roots++;
        if (tickets[i].state == T_FREE && t == NULL)
            t = &tickets[i];
    }
    /* One root dialog on the screen at a time: it holds the keyboard. */
    if (mine >= WM_CHOOSE_OPEN_MAX || t == NULL || (root && roots > 0)) {
        answer_app(c->pid, m->request, -EBUSY, m->mode, NULL, -1, 0);
        return;
    }
    char quiet[PROCESS_DETAIL_TEXT_MAX];
    gates_root_quiet_key(quiet, sizeof quiet, c->system, c->path);
    if (root && root_quiet_now(quiet)) {
        answer_app(c->pid, m->request, -EAGAIN, m->mode, NULL, -1, 0);
        return;
    }
    /* An install's package is not opened here (K1363): the dialog
     * (portalk, the person's own rights) reads it whole, shows what is in
     * it, and the request names exactly those bytes by SHA-256 (K487), so
     * root never installs what the person couldn't read. A package that
     * can't be read is refused in the dialog with its reason; an open here
     * on a slow or dying disk would hold the screen. */
    /* The portal: what to ask comes in its argv (each string checked
     * above; the kernel copies them). Who asks is the program's window
     * title, or its program's name - the person sees for whom. */
    char ticket_text[16], mode_text[4];
    snprintf(ticket_text, sizeof ticket_text, "%u", next_ticket);
    snprintf(mode_text, sizeof mode_text, "%u", (unsigned)m->mode);
    /* The title is the program's to set, so the program's name (which
     * the kernel gives) is shown with it: "Notes (notepad)". */
    char who[PROCESS_DETAIL_TEXT_MAX + WM_TITLE_MAX + 4];
    if (root) {
        /* For root work the kernel's name comes first, so a title can't
         * pose as another program ("Settings" from "evil" reads
         * "evil (Settings)"; review finding 8), and a program not of the
         * system is named by its whole path, so a copy at ~/apps/settings
         * can't pass for the system's Settings (audit 15). */
        gates_root_who(who, sizeof who, c->system, c->program, c->path,
                       w != NULL ? w->title : NULL);
    } else if (w != NULL && w->title[0] != '\0' && strcmp(w->title, c->program) != 0)
        snprintf(who, sizeof who, "%s (%s)", w->title, c->program);
    else
        snprintf(who, sizeof who, "%s", c->program);
    const char *argv[] = { PORTAL_PROGRAM, "choose", ticket_text, mode_text, who, c->program,
                           m->types, m->name, start };
    /* Root work: `portalk root TICKET ACTION OPTION WHO PROGRAM ASKER TITLE
     * ARGUMENT`, the argument the file (install), the command line (run,
     * K539) or the name. ASKER and TITLE (K1400) go to the kernel's secure
     * screen, which shows its own name for that pid (it checks the pid is
     * a live program of the person) and the title in brackets. */
    char action_text[4], option_text[4], asker_text[24];
    snprintf(action_text, sizeof action_text, "%u", (unsigned)m->action);
    snprintf(option_text, sizeof option_text, "%u", (unsigned)m->option);
    snprintf(asker_text, sizeof asker_text, "%lld", (long long)c->pid);
    const char *root_argv[] = { PORTAL_PROGRAM, "root", ticket_text, action_text, option_text,
                                who, c->program, asker_text, w != NULL ? w->title : "",
                                m->action == WM_ROOT_INSTALL_APP ||
                                        m->action == WM_ROOT_RUN_PROGRAM
                                    ? start
                                    : m->name };
    int64_t pid = root ? spawn(PORTAL_PROGRAM, root_argv, sizeof root_argv / sizeof root_argv[0])
                       : spawn(PORTAL_PROGRAM, argv, sizeof argv / sizeof argv[0]);
    if (pid < 0) {
        program_log(LOG_PROBLEM, "desktop: can't start the file chooser: %s", error_name((int)pid));
        answer_app(c->pid, m->request, -EPIPE, m->mode, NULL, -1, 0);
        return;
    }
    /* K488: tell the kernel which portalk is this root dialog, so no other
     * portalk of ours (a chooser, a question) can call LOGIN_ROOT_RUN.
     * Done before the person can type anything (the dialog is armed only
     * ROOTASK_ARM_MS after it shows). The kernel can't be told: no dialog. */
    if (root) {
        int named = login_root_dialog(pid);
        if (named < 0) {
            program_log(LOG_PROBLEM, "desktop: the kernel won't take the root dialog's "
                        "portal: %s", error_name(named));
            (void)kill(pid);
            answer_app(c->pid, m->request, -EPIPE, m->mode, NULL, -1, 0);
            return;
        }
    }
    memset(t, 0, sizeof *t);
    t->state = T_ASKED;
    t->id = next_ticket++;
    if (next_ticket == 0)
        next_ticket = 1;
    t->app_pid = c->pid;
    t->request = m->request;
    t->window = m->header.window;
    t->mode = m->mode;
    t->portal_pid = pid;
    t->finish_port = -1;
    strlcpy(t->quiet, quiet, sizeof t->quiet);
}

void portal_save_finish(struct client *c, const void *data, size_t size)
{
    const struct wm_save_finish *m = data;
    if (size != sizeof *m)
        return;
    struct ticket *t = ticket_of_app(c->pid, m->request);
    if (t == NULL || t->state != T_SAVING || m->commit > 1) {
        answer_saved(c->pid, m->request, -EINVAL);
        return;
    }
    if (!send_finish(t, m->commit == 1)) {
        /* The portal can't be told: the program hears -EPIPE, and a drop
         * is tried again while the portal runs (portal_reap), so its
         * temporary file still goes (K485). */
        answer_saved(c->pid, m->request, -EPIPE);
        ticket_done(t);
        return;
    }
    t->state = T_FINISHING;
}

/* Ask every window of a portal to close, as if the person clicked X. */
static void close_portal_windows(int64_t portal_pid)
{
    for (int k = 0; k < stack_count; k++)
        if (stack[k]->client != NULL && stack[k]->client->pid == portal_pid)
            window_request_close(stack[k]);
}

/* The program went: nothing of its requests may be left behind. */
void portal_client_gone(int64_t pid)
{
    for (int i = 0; i < WM_CHOOSE_TOTAL_MAX; i++) {
        struct ticket *t = &tickets[i];
        if (t->state == T_FREE || t->app_pid != pid)
            continue;
        if (t->state == T_ASKED && t->mode == WM_CHOOSE_ROOT)
            root_quiet_note(t->quiet);    /* quitting doesn't skip the wait */
        if (t->state == T_ASKED && !t->ended) {
            if (t->finish_port >= 0) {
                /* A Save's portal (K485): the person may have just
                 * pressed Save, so a temporary file may exist. Killing
                 * would leave it; the portal drops it itself instead -
                 * the drop waits on its port for when the chooser ends,
                 * and the chooser is asked to close. */
                (void)send_finish(t, false);    /* else portal_reap retries */
                close_portal_windows(t->portal_pid);
            } else {
                /* No file can exist: an Open or a Folder makes none, and
                 * a Save's portal sends its port before its window, so
                 * the person can't have pressed Save yet. */
                (void)kill(t->portal_pid);
            }
        } else if (t->state == T_SAVING) {
            (void)send_finish(t, false);    /* its temporary file goes */
        }
        t->app_pid = 0;
        ticket_done(t);
    }
    for (int i = 0; i < STARTS; i++)
        if (starts[i].pid == pid)
            memset(&starts[i], 0, sizeof starts[i]);
}

/* ---------------------------------------------------- from the portal -- */

/* Is `pid` really our /bin/portalk? It is the pid we started, so this is
 * a second look, not the first line: a system program at that path. */
static bool portal_genuine(struct ticket *t)
{
    if (t->portal_checked)
        return true;
    struct process_details d;
    if (process_details(t->portal_pid, &d) < 0 || !(d.flags & PROCESS_DETAIL_SYSTEM) ||
        d.parent_pid != getpid() || strcmp(d.path, PORTAL_PROGRAM) != 0)
        return false;
    t->portal_checked = true;
    return true;
}

static bool asking_is(int64_t pid);

bool portal_is_portal(int64_t pid)
{
    struct ticket *t = ticket_of_portal(pid);
    return (t != NULL && portal_genuine(t)) || asking_is(pid);
}

bool portal_message(int64_t pid, const void *data, size_t size, int handle)
{
    const struct wm_header *h = data;
    if (h->type < WM_PORTAL_PATH || h->type > WM_PORTAL_SAVED)
        return false;
    struct ticket *t = ticket_of_portal(pid);
    if (t == NULL || !portal_genuine(t)) {
        if (handle >= 0)
            handle_close(handle);
        return true;                    /* not a portal of ours: ignored */
    }
    switch (h->type) {
    case WM_PORTAL_PATH: {
        const struct wm_path_piece *m = data;
        if (t->state == T_ASKED && size >= offsetof(struct wm_path_piece, bytes) &&
            m->request == t->id && !wm_path_piece_take(m, size, t->path, &t->path_got))
            t->path_got = FILE_PATH_MAX;    /* spoilt: the answer fails */
        break;
    }
    case WM_PORTAL_PORT: {
        const struct wm_portal_port *m = data;
        if (size == sizeof *m && m->ticket == t->id && t->state == T_ASKED &&
            t->mode == WM_CHOOSE_SAVE && t->finish_port < 0 && handle >= 0) {
            t->finish_port = handle;
            handle = -1;
        }
        break;
    }
    case WM_PORTAL_ANSWER: {
        const struct wm_portal_answer *m = data;
        if (size != sizeof *m || m->ticket != t->id || t->state != T_ASKED)
            break;
        int status = m->status > 0 ? -EPROTO : m->status;
        if (t->mode == WM_CHOOSE_ROOT) {
            /* A status only: no path, no handle (protocol.h ROOT WORK). */
            if (handle >= 0 || m->path_length != 0)
                status = -EPROTO;
            if (handle >= 0)
                handle_close(handle);
            handle = -1;
            if (status == 0)
                root_quiet_clear(t->quiet);
            else
                root_quiet_note(t->quiet);
        } else if (status == 0 &&
                   (handle < 0 || !wm_path_piece_whole(t->path, t->path_got, m->path_length) ||
                    (t->mode == WM_CHOOSE_SAVE && t->finish_port < 0)))
            status = -EPROTO;
        /* What the program may do with it: read, or (Save) write. */
        uint32_t rights = t->mode == WM_CHOOSE_SAVE ? RIGHT_WRITE : RIGHT_READ;
        if (t->app_pid == 0 || client_of(t->app_pid) == NULL) {
            /* The program went meanwhile. */
            if (status == 0 && t->mode == WM_CHOOSE_SAVE && !t->told)
                (void)send_finish(t, false);    /* else portal_reap retries */
            ticket_done(t);
            break;
        }
        answer_app(t->app_pid, t->request, status, t->mode, t->path,
                   status == 0 ? handle : -1, rights);
        handle = -1;                    /* answer_app took it (or closed it) */
        if (status == 0 && t->mode == WM_CHOOSE_SAVE)
            t->state = T_SAVING;
        else
            ticket_done(t);
        break;
    }
    case WM_PORTAL_SAVED: {
        const struct wm_portal_saved *m = data;
        if (size != sizeof *m || m->ticket != t->id || t->state != T_FINISHING)
            break;
        if (t->app_pid != 0)
            answer_saved(t->app_pid, t->request, m->status > 0 ? -EPROTO : m->status);
        ticket_done(t);
        break;
    }
    }
    if (handle >= 0)
        handle_close(handle);
    return true;
}

/* A portal's new window: over the window it was asked for, if that is
 * still there. */
static bool asking_place(int64_t pid, struct gfx_rect *frame);

void portal_place(int64_t pid, struct gfx_rect *frame)
{
    if (asking_place(pid, frame))
        return;
    struct ticket *t = ticket_of_portal(pid);
    if (t == NULL || t->placed)
        return;
    t->placed = true;
    if (t->mode == WM_CHOOSE_ROOT) {
        /* The root dialog is the screen's, not a window's: the middle. */
        frame->x = (desktop.width - frame->w) / 2;
        frame->y = desktop.work.y + (desktop.work.h - frame->h) / 3;
        if (frame->x < 0)
            frame->x = 0;
        if (frame->y < desktop.work.y)
            frame->y = desktop.work.y;
        return;
    }
    struct window *over = t->window != 0 ? window_find(t->window) : NULL;
    if (over == NULL || over->minimized)
        return;
    frame->x = over->frame.x + (over->frame.w - frame->w) / 2;
    frame->y = over->frame.y + 40;
    if (frame->x + frame->w > desktop.width)
        frame->x = desktop.width - frame->w;
    if (frame->y + frame->h > desktop.work.y + desktop.work.h)
        frame->y = desktop.work.y + desktop.work.h - frame->h;
    if (frame->x < 0)
        frame->x = 0;
    if (frame->y < desktop.work.y)
        frame->y = desktop.work.y;
}

/* Portals that ended: once their last messages have had time to be
 * read (ENDED_GRACE_MS), what they still owe is answered -EPIPE and the
 * ticket goes. A Save being written whose portal is gone can't be put in
 * place any more: its program hears WM_EV_SAVED -EPIPE at once. */
void portal_reap(void)
{
    for (int i = 0; i < WM_CHOOSE_TOTAL_MAX; i++) {
        struct ticket *t = &tickets[i];
        if (t->state == T_FREE)
            continue;
        if (!t->ended) {
            int code;
            int64_t got = wait_child_no_hang(t->portal_pid, &code);
            if (got == -EAGAIN) {
                /* A Save whose program is done with it but whose portal
                 * wasn't told so (a send that failed): tell it now, so it
                 * removes the temporary file rather than being stopped
                 * with it (K485). */
                if (t->state == T_DONE && t->mode == WM_CHOOSE_SAVE && t->finish_port >= 0 &&
                    !t->told && !t->finish_queued)
                    (void)send_finish(t, false);
                if (t->state == T_DONE && desktop.now - t->done_at > DONE_GRACE_MS)
                    (void)kill(t->portal_pid);  /* reaped next time */
                continue;               /* still running */
            }
            t->ended = true;
            t->ended_at = desktop.now;
            t->finish_queued = false;   /* nobody left to tell */
            if (t->finish_port >= 0) {
                handle_close(t->finish_port);
                t->finish_port = -1;
            }
        }
        bool owes = t->state == T_ASKED || t->state == T_FINISHING;
        if (owes && desktop.now - t->ended_at < ENDED_GRACE_MS)
            continue;
        if (t->state == T_ASKED && t->mode == WM_CHOOSE_ROOT)
            root_quiet_note(t->quiet);    /* the dialog died unanswered */
        if (t->app_pid != 0) {
            if (t->state == T_ASKED)
                answer_app(t->app_pid, t->request, -EPIPE, t->mode, NULL, -1, 0);
            else if (t->state == T_FINISHING || t->state == T_SAVING)
                answer_saved(t->app_pid, t->request, -EPIPE);
        }
        ticket_release(t);
    }
}

/* ------------------------------------------------- the root dialog -- */

/* The root dialog's window while it is up, or NULL. Only a genuine portal
 * of a root ticket still waiting for its answer counts. */
struct window *portal_root_window(void)
{
    for (int i = 0; i < WM_CHOOSE_TOTAL_MAX; i++) {
        struct ticket *t = &tickets[i];
        if (t->state != T_ASKED || t->mode != WM_CHOOSE_ROOT || t->ended ||
            !portal_genuine(t))
            continue;
        for (int k = 0; k < stack_count; k++)
            if (stack[k]->client != NULL && stack[k]->client->pid == t->portal_pid &&
                stack[k]->system)
                return stack[k];
    }
    return NULL;
}

bool portal_root_is(int64_t pid)
{
    struct ticket *t = ticket_of_portal(pid);
    return t != NULL && t->mode == WM_CHOOSE_ROOT && t->state == T_ASKED && portal_genuine(t);
}

/* K484: while it is up, nothing may cover the root dialog or look like
 * it. No window stays full screen (a full-screen program could draw a
 * fake taskbar and dialog of its own), and the dialog is on top, shown
 * and focused (windows.c sends every activation to it; main.c keeps the
 * pointer's presses and the keys inside it). */
void portal_root_guard(void)
{
    struct window *root = portal_root_window();
    if (root == NULL)
        return;
    for (int k = 0; k < stack_count; k++)
        if (stack[k]->fullscreen)
            window_set_fullscreen(stack[k], false);
    if (root->minimized || stack[stack_count - 1] != root || window_active() != root)
        window_activate(root);
}

/* ------------------------------------------------ agents' questions -- */

/* Windows up at once: two agents' questions (two agents asking together
 * is already a lot; the rest wait their turn, their time running) and,
 * beside them, two of the microphone's and camera's (audit 15: they shared
 * two places, so agents asking could keep the person from answering the
 * app they had just opened). gates.h, ASKING. */
#define ASKING_MAX      GATES_ASKING_MAX
/* Questions already shown or answered here (a question is shown once). */
#define ASKED_KEPT      32

static struct {
    uint32_t question;                  /* 0: free                          */
    int64_t  pid;                       /* its portalk                      */
    bool     checked;                   /* its identity was looked at       */
    bool     placed;
    uint8_t  device;                    /* 0 an agent's; ASK_MIC, ASK_CAMERA */
} askings[ASKING_MAX];
static uint32_t asked[ASKED_KEPT];
static uint32_t asked_next;
static struct agent_question questions[AGENTS_MAX];

static bool asked_before(uint32_t question)
{
    for (int i = 0; i < ASKED_KEPT; i++)
        if (asked[i] == question)
            return true;
    return false;
}

static void asked_add(uint32_t question)
{
    asked[asked_next++ % ASKED_KEPT] = question;
}

static int asking_of(int64_t pid)
{
    for (int i = 0; i < ASKING_MAX && pid > 0; i++)
        if (askings[i].question != 0 && askings[i].pid == pid)
            return i;
    return -1;
}

/* Is `pid` one of our question windows, really our /bin/portalk? */
static bool asking_is(int64_t pid)
{
    int i = asking_of(pid);
    if (i < 0)
        return false;
    if (askings[i].checked)
        return true;
    struct process_details d;
    if (process_details(pid, &d) < 0 || !(d.flags & PROCESS_DETAIL_SYSTEM) ||
        d.parent_pid != getpid() || strcmp(d.path, PORTAL_PROGRAM) != 0)
        return false;
    askings[i].checked = true;
    return true;
}

/* A question's window: in the middle of the screen's work area (it is
 * for no window of its own), the first time only. */
static bool asking_place(int64_t pid, struct gfx_rect *frame)
{
    int i = asking_of(pid);
    if (i < 0)
        return false;
    if (!askings[i].placed) {
        askings[i].placed = true;
        frame->x = desktop.work.x + (desktop.work.w - frame->w) / 2;
        frame->y = desktop.work.y + (desktop.work.h - frame->h) / 3;
        if (frame->x < desktop.work.x)
            frame->x = desktop.work.x;
        if (frame->y < desktop.work.y)
            frame->y = desktop.work.y;
    }
    return true;
}

/* A free place for a question window of this kind (gates_asking_room),
 * or -1: the rest wait their turn. */
static int asking_slot(bool device)
{
    unsigned agents = 0, devices = 0;
    int free_slot = -1;
    for (int j = 0; j < ASKING_MAX; j++) {
        if (askings[j].question == 0) {
            if (free_slot < 0)
                free_slot = j;
        } else if (askings[j].device != 0) {
            devices++;
        } else {
            agents++;
        }
    }
    return free_slot >= 0 && gates_asking_room(agents, devices, device) ? free_slot : -1;
}

static const struct agent_question *question_find(long n, uint32_t id)
{
    for (long i = 0; i < n && i < AGENTS_MAX; i++)
        if (questions[i].id == id)
            return &questions[i];
    return NULL;
}

void portal_agents(void)
{
    /* Windows that ended go; one whose question ended goes too. */
    long n = agent_questions(questions, AGENTS_MAX);
    if (n < 0) {
        static bool told;
        if (!told)
            program_log(LOG_PROBLEM, "desktop: can't read agents' questions: %s",
                        error_name((int)n));
        told = true;
    }
    for (int i = 0; i < ASKING_MAX; i++) {
        if (askings[i].question == 0)
            continue;
        int code;
        if (wait_child_no_hang(askings[i].pid, &code) != -EAGAIN) {
            memset(&askings[i], 0, sizeof askings[i]);
            continue;
        }
        if (n < 0 || askings[i].device != 0)
            continue;                   /* not known now: its window stays */
        const struct agent_question *q = question_find(n, askings[i].question);
        if (q == NULL || q->state != AGENT_QUESTION_WAITING)
            (void)kill(askings[i].pid);         /* reaped next time */
    }
    uint32_t me = desktop.uid;
    for (long i = 0; i < n && i < AGENTS_MAX; i++) {
        const struct agent_question *q = &questions[i];
        if (q->state != AGENT_QUESTION_WAITING || q->owner_uid != me || asked_before(q->id))
            continue;
        if (desktop.system_prefs.agent_requests == SYSTEM_AGENTS_NEVER) {
            int64_t r = agent_answer(q->id, AGENT_ANSWER_DENY_SETTING, 0);
            if (r < 0 && r != -EALREADY)
                program_log(LOG_PROBLEM, "desktop: can't answer agent %s's question: %s",
                            q->agent_name, error_name((int)r));
            asked_add(q->id);
            continue;
        }
        int slot = asking_slot(false);
        if (slot < 0)
            break;                              /* the rest wait their turn */
        char id[16];
        snprintf(id, sizeof id, "%u", q->id);
        const char *argv[] = { PORTAL_PROGRAM, "agent", id };
        int64_t pid = spawn(PORTAL_PROGRAM, argv, 3);
        asked_add(q->id);
        if (pid < 0) {
            program_log(LOG_PROBLEM, "desktop: can't show agent %s's question: %s",
                        q->agent_name, error_name((int)pid));
            continue;
        }
        askings[slot].question = q->id;
        askings[slot].pid = pid;
    }
}

/* ------------------------------- microphone and camera questions -- */

/* A program asked to record (AUDIO_MIC_ASK; docs/AUDIO.md "Who may
 * record") or for the camera (CAMERA_ASK; docs/CAMERA.md): the kernel
 * keeps the question, this shows it in a system window (`portalk mic ID`,
 * `portalk camera ID`), the only program whose answer the kernel takes.
 * Places of their own beside the agents' questions (ASKING_MAX): two
 * windows at most, each question shown once; a window whose question ended (answered, run out)
 * is closed. The two kernels' question records have one layout (micask.h
 * checks it; here only id, uid and program are read). */
enum { ASK_MIC = 1, ASK_CAMERA = 2 };

struct device_question {
    uint32_t id, uid;
    char     program[40];
};

static struct {
    uint32_t ids[ASKED_KEPT];
    uint32_t next;
} device_asked[2];

static bool device_asked_before(int kind, uint32_t id)
{
    for (int i = 0; i < ASKED_KEPT; i++)
        if (device_asked[kind - 1].ids[i] == id)
            return true;
    return false;
}

/* The kernel's waiting questions for one device, or a negative error. */
static long device_questions(int kind, struct device_question *out, size_t max)
{
    if (kind == ASK_MIC) {
        struct audio_mic_question qs[AUDIO_MIC_QUESTIONS_MAX];
        long n = audio_mic_questions(qs, AUDIO_MIC_QUESTIONS_MAX);
        size_t count = n < 0 ? 0 : (size_t)n < AUDIO_MIC_QUESTIONS_MAX ? (size_t)n
                                                                      : AUDIO_MIC_QUESTIONS_MAX;
        for (size_t k = 0; k < count && k < max; k++) {
            out[k].id = qs[k].id;
            out[k].uid = qs[k].uid;
            memcpy(out[k].program, qs[k].program, sizeof out[k].program);
            out[k].program[sizeof out[k].program - 1] = '\0';
        }
        return n < 0 ? n : (long)(count < max ? count : max);
    }
    struct camera_question qs[CAMERA_QUESTIONS_MAX];
    long n = camera_questions(qs, CAMERA_QUESTIONS_MAX);
    size_t count = n < 0 ? 0 : (size_t)n < CAMERA_QUESTIONS_MAX ? (size_t)n : CAMERA_QUESTIONS_MAX;
    for (size_t k = 0; k < count && k < max; k++) {
        out[k].id = qs[k].id;
        out[k].uid = qs[k].uid;
        memcpy(out[k].program, qs[k].program, sizeof out[k].program);
        out[k].program[sizeof out[k].program - 1] = '\0';
    }
    return n < 0 ? n : (long)(count < max ? count : max);
}

static void portal_device(int kind)
{
    const char *what = kind == ASK_MIC ? "microphone" : "camera";
    struct device_question qs[CAMERA_QUESTIONS_MAX > AUDIO_MIC_QUESTIONS_MAX
                              ? CAMERA_QUESTIONS_MAX : AUDIO_MIC_QUESTIONS_MAX];
    long n = device_questions(kind, qs, sizeof qs / sizeof qs[0]);
    if (n < 0) {
        static bool told[2];
        if (!told[kind - 1] && n != -ENODEV)
            program_log(LOG_PROBLEM, "desktop: can't read the %s's questions: %s", what,
                        error_name((int)n));
        told[kind - 1] = true;
        return;
    }
    size_t count = (size_t)n;
    for (int i = 0; i < ASKING_MAX; i++) {
        if (askings[i].question == 0 || askings[i].device != kind)
            continue;
        int code;
        if (wait_child_no_hang(askings[i].pid, &code) != -EAGAIN) {
            memset(&askings[i], 0, sizeof askings[i]);
            continue;
        }
        bool waiting = false;
        for (size_t k = 0; k < count; k++)
            waiting |= qs[k].id == askings[i].question;
        if (!waiting)
            (void)kill(askings[i].pid);         /* reaped next time */
    }
    for (size_t k = 0; k < count; k++) {
        const struct device_question *q = &qs[k];
        if (q->uid != desktop.uid || device_asked_before(kind, q->id))
            continue;
        int slot = asking_slot(true);
        if (slot < 0)
            break;                              /* the rest wait their turn */
        char id[16];
        snprintf(id, sizeof id, "%u", q->id);
        const char *argv[] = { PORTAL_PROGRAM, kind == ASK_MIC ? "mic" : "camera", id };
        int64_t pid = spawn(PORTAL_PROGRAM, argv, 3);
        device_asked[kind - 1].ids[device_asked[kind - 1].next++ % ASKED_KEPT] = q->id;
        if (pid < 0) {
            program_log(LOG_PROBLEM, "desktop: can't show %s's %s question: %s",
                        q->program, what, error_name((int)pid));
            continue;
        }
        /* Only this portalk may answer this question (the kernel holds
         * the pair). If the kernel won't take it, the window could never
         * answer: end it, and say so. */
        int shown = kind == ASK_MIC ? audio_mic_show(q->id, pid) : camera_show(q->id, pid);
        if (shown < 0) {
            program_log(LOG_PROBLEM, "desktop: can't show %s's %s question: %s",
                        q->program, what, error_name(shown));
            int code;
            if (kill(pid) == 0)
                (void)wait_child(pid, &code);   /* ended at once: not left behind */
            continue;
        }
        askings[slot].question = q->id;
        askings[slot].pid = pid;
        askings[slot].device = (uint8_t)kind;
    }
}

void portal_mic(void)
{
    portal_device(ASK_MIC);
}

void portal_camera(void)
{
    portal_device(ASK_CAMERA);
}

void portal_stop_key(void)
{
    static bool known, told;
    static uint64_t seen;
    struct agent_stop_key status;
    int err = agent_stop_key(&status);
    if (err < 0) {
        /* Not fatal: the key still works, only the notice is missing
         * (the kernel and security logs keep it). Said once. */
        if (!told)
            program_log(LOG_PROBLEM, "desktop: can't watch Ctrl+Alt+Pause: %s",
                        error_name(err));
        told = true;
        return;
    }
    if (!known) {
        known = true;
        seen = status.rounds;           /* the baseline: earlier presses */
        return;
    }
    if (status.rounds == seen)
        return;
    seen = status.rounds;
    char body[160];
    if (status.last_paused == 0)
        snprintf(body, sizeof body, "Ctrl+Alt+Pause: no agent was running, so none was "
                                    "paused.");
    else
        snprintf(body, sizeof body, "Ctrl+Alt+Pause paused %u agent%s. Resume each one in "
                                    "Settings > AI and agents.", status.last_paused,
                 status.last_paused == 1 ? "" : "s");
    notify_open("Agents paused", body, "info", NOTIFY_OPEN_COMMAND, "settings security/agents");
}

void portal_init(void)
{
    for (int i = 0; i < WM_CHOOSE_TOTAL_MAX; i++)
        tickets[i].finish_port = -1;
}
