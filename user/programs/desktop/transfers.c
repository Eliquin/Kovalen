/*
 * transfers.c - the desktop's side of Transfers (wm/protocol.h,
 * "TRANSFERS"; docs/TRANSFERS.md section 11).
 *
 * The desktop starts the person's transfer service, /bin/transferk, as
 * its child (so it runs as the person, as the desktop does), keeps the
 * port transferk sends it, and hands that port (SEND only) to any
 * program that asks with WM_TRANSFER_CONNECT. Nothing is published by
 * name: a name is first come, first served, and a program that took
 * "transfers" first would receive everyone's jobs. Trust is by pid: only
 * the transferk this desktop started may set the port (pids are never
 * reused).
 *
 * If transferk ends, it is started again: at once if it ran for a while,
 * else after 1, 2, 4 ... 60 seconds, so a transferk that fails at start
 * can't take the desktop's time. Its jobs are safe meanwhile (the
 * engine's journal, docs/TRANSFERS.md section 5): the new one resumes
 * them.
 *
 * THE PANEL'S TRANSFERS ITEM (TR3, docs/TRANSFERS.md section 13): the
 * desktop is also a watcher of transferk, in TX_WATCH_STATES mode, on a
 * port of its own (never the desktop's: transferk's events can't crowd
 * out the windows' messages). It never waits for transferk: HELLO and
 * WATCH go out, and what comes back is read when that port is readable
 * (the main loop's one handle_wait). Turning the watch on sends the state
 * of every job that hasn't ended, then the answer with how many were sent
 * of how many; if none was lost, jobs not heard of again are forgotten (a
 * job removed from the list sends nothing). The watch is turned on again
 * every RESEED_MS while jobs are active and every IDLE_RESEED_MS while
 * none is, so an event lost to a full port is put right within that time.
 *
 * WHEN ALL JOBS ARE DONE (K821): with Settings > Storage > Copying and
 * moving > "Notify me when all transfers are done" on ([files]
 * notify_done, off by default: the owner's "nothing pops up while you
 * are away"), the desktop's own notification says how they ended once
 * the last active job has ended (transfer_jobs.c decides; Do Not
 * Disturb keeps it to the bell's list). A job paused, waiting for the
 * person or asking for a yes is still active: the badge shows those.
 *
 * THE PROGRESS ISLANDS (K1310 step 2; docs/NOTIFICATIONS.md 9): the
 * watch is TX_WATCH_ALL (every job's progress, TX_PROGRESS_HZ a second
 * while it runs; nothing while none does), and each job gets one live
 * progress island, changed in place: "Copying photos" with its ring,
 * "64% · 3 min left" and Stop (TX_CANCEL: what is copied stays). A
 * running job gets it after ISLAND_AFTER_MS, so a copy over in a moment
 * pops nothing up; a job waiting (queued, paused, files waiting for the
 * person, an agent's job asking for a yes) gets it at once. Its end
 * replaces it, as a normal timed island: "Done", "Stopped", or "Failed"
 * (a failure shows even for a job too quick for an island). The panel's
 * state still changes only on a state change; the per-step events touch
 * only the islands (notify.c draws them at most WM_ISLAND_REDRAW_HZ a
 * second).
 */
#include "desktop.h"
#include "transfer/protocol.h"
#include "transfer_jobs.h"

#define BACKOFF_FIRST_MS    1000
#define BACKOFF_MAX_MS      60000
#define RAN_LONG_MS         30000       /* ran this long: restart at once   */
#define ISLAND_AFTER_MS     1000        /* a running job's island after this */

static struct {
    int64_t  pid;                       /* 0: not running                   */
    int      port;                      /* its port, -1 until it sends it   */
    uint32_t version;
    uint64_t started_at;
    uint64_t next_start;                /* when to (re)start it             */
    uint64_t backoff;
    bool     missing;                   /* no /bin/transferk: never started */
} tk = { .port = -1, .backoff = BACKOFF_FIRST_MS };

/* The jobs as transferk last told them (the panel item's state). */
#define RESEED_MS           30000
#define IDLE_RESEED_MS      300000
static struct {
    int      port;                      /* ours: transferk's events, -1     */
    bool     asked;                     /* HELLO and WATCH sent             */
    bool     refused;                   /* HELLO refused: not until restart */
    uint32_t next_request, seed_request;
    uint64_t next_seed;
    struct tjobs list;                  /* transfer_jobs.c's rules          */
    int64_t  window_pid;                /* the Transfers window we started  */
    uint32_t cancel_request;            /* our last Stop's TX_CANCEL         */
    uint64_t stop_job;                  /* the last job the person stopped   */
} tw = { .port = -1 };

/* The jobs' islands (K1310 step 2): one per job seen active. */
static struct {
    uint64_t job;                       /* 0: free                          */
    uint64_t seen_at;                   /* first heard of as active         */
    bool     island;                    /* its island is set                */
    struct tx_progress last;            /* its newest progress: a job that
                                           went quiet still gets its island
                                           (transfers_tick)                 */
} ti[TX_JOBS_MAX];

static void islands_forget(void);

static void forget_jobs(void)
{
    if (tw.port >= 0)
        handle_close(tw.port);
    tw.port = -1;
    tw.asked = tw.refused = false;
    tjobs_clear(&tw.list);              /* (transferk ended: no "all done") */
    islands_forget();
    panel_changed();
}

/* The last active job has ended: tell the person, if they asked (K821). */
static void maybe_all_done(void)
{
    struct tjobs_done d;
    if (!tjobs_all_done(&tw.list, &d) || !system_notify_done_load())
        return;
    char body[WM_NOTIFY_BODY_MAX];
    tjobs_done_text(&d, body, sizeof body);
    notify_open("Transfers done", body, "transfers", NOTIFY_OPEN_TRANSFERS, NULL);
}

static void ask_states(void)
{
    struct tx_watch w = {
        .header = { .type = TX_WATCH, .version = TX_VERSION, .request = ++tw.next_request },
        .on = TX_WATCH_ALL,             /* K1310 step 2: the islands' progress */
    };
    if (port_send(tk.port, &w, sizeof w, NO_HANDLE, 0) < 0)
        return;                         /* (busy: the next reseed asks) */
    tw.seed_request = w.header.request;
    tjobs_seed_begin(&tw.list);
}

/* transferk's port is known: say hello and watch, without waiting. */
static void watch_transferk(void)
{
    if (tw.asked || tk.port < 0)
        return;
    if (tw.port < 0) {
        tw.port = port_create();
        if (tw.port < 0) {
            program_log(LOG_PROBLEM, "desktop: no port for transfers: %s",
                        error_name(tw.port));
            tw.port = -1;
            return;
        }
    }
    struct tx_header h = { .type = TX_HELLO, .version = TX_VERSION,
                           .request = ++tw.next_request };
    int err = port_send(tk.port, &h, sizeof h, tw.port, RIGHT_SEND);
    if (err < 0) {
        program_log(LOG_PROBLEM, "desktop: can't reach transferk: %s", error_name(err));
        return;                         /* again on the next tick */
    }
    tw.asked = true;
    ask_states();
    tw.next_seed = desktop.now + RESEED_MS;
}

int transfers_port(void)
{
    return tw.port;
}

/* ----------------------------------------------------- the islands -- */

static void island_event(uint64_t job, uint32_t what, uint32_t button);

/* The state the panel's list holds for `job` (0: none). */
static uint8_t known_state(uint64_t job)
{
    for (uint32_t i = 0; i < tw.list.count; i++)
        if (tw.list.jobs[i].job == job)
            return tw.list.jobs[i].state;
    return 0;
}

static int island_slot(uint64_t job, bool make)
{
    int free_slot = -1;
    for (int i = 0; i < TX_JOBS_MAX; i++) {
        if (ti[i].job == job)
            return i;
        if (ti[i].job == 0 && free_slot < 0)
            free_slot = i;
    }
    if (!make || free_slot < 0)
        return -1;
    ti[free_slot].job = job;
    ti[free_slot].seen_at = desktop.now;
    ti[free_slot].island = false;
    return free_slot;
}

/* "Copying", "Moving"...: what the job does, for the island's title. */
static const char *op_words(uint8_t op, bool ended)
{
    switch (op) {
    case TJ_COPY:   return ended ? "Copied" : "Copying";
    case TJ_MOVE:   return ended ? "Moved" : "Moving";
    case TJ_DELETE: return ended ? "Deleted" : "Deleting";
    case TJ_CHECK:  return ended ? "Checked" : "Checking";
    default:        return ended ? "Transferred" : "Transferring";
    }
}

/* The job's island from its progress. */
static void island_show(const struct tx_progress *p)
{
    bool active = tjobs_active_state(p->state);
    int k = island_slot(p->job, active);
    if (k < 0)
        return;                         /* ended, never shown: nothing */
    if (&ti[k].last != p)
        ti[k].last = *p;
    char title[WM_ISLAND_TITLE_MAX + TX_NAME_MAX];
    struct wm_island_set m;
    if (active) {
        if (!ti[k].island && p->state == TX_RUNNING &&
            desktop.now - ti[k].seen_at < ISLAND_AFTER_MS)
            return;                     /* a copy over in a moment pops nothing */
        uint16_t progress = WM_ISLAND_BUSY;
        if (p->bytes_total > 0)
            progress = (uint16_t)(p->bytes_done >= p->bytes_total
                                      ? 1000 : p->bytes_done * 1000 / p->bytes_total);
        else if (p->items_total > 0)
            progress = (uint16_t)(p->items_done >= p->items_total
                                      ? 1000 : (uint64_t)p->items_done * 1000 / p->items_total);
        uint32_t seconds = WM_ISLAND_NO_TIME;
        if (p->state == TX_RUNNING && p->bytes_per_s > 0 && p->bytes_total > p->bytes_done) {
            uint64_t rest = p->bytes_total - p->bytes_done;
            uint64_t left = rest / p->bytes_per_s + (rest % p->bytes_per_s != 0);
            seconds = left > WM_ISLAND_SECONDS_MAX ? WM_ISLAND_SECONDS_MAX : (uint32_t)left;
        }
        const char *body = p->state == TX_QUEUED  ? "Waiting for the disk"
                         : p->state == TX_PAUSED  ? "Paused"
                         : p->state == TX_WAITING ? "Files wait for you"
                         : p->state == TX_ASKING  ? "An agent asks for your yes" : "";
        bool stoppable = p->state == TX_RUNNING || p->state == TX_QUEUED ||
                         p->state == TX_PAUSED;
        snprintf(title, sizeof title, "%s %s", op_words(p->op, false), p->title);
        notify_live_fill(&m, WM_ISLAND_PROGRESS, WM_ISLAND_ONGOING, progress, seconds, title,
                         body, "transfers", stoppable ? "Stop" : NULL, NULL);
    } else {
        /* its end, as a normal timed island in its place */
        if (!ti[k].island && p->state != TX_FAILED) {
            ti[k].job = 0;              /* too quick for an island */
            return;
        }
        if (p->state == TX_FINISHED) {
            snprintf(title, sizeof title, "%s %s", op_words(p->op, true), p->title);
            notify_live_fill(&m, WM_ISLAND_PROGRESS, 0, 1000, WM_ISLAND_NO_TIME, title, "Done",
                             "transfers", NULL, NULL);
        } else {
            snprintf(title, sizeof title, "%s %s", op_words(p->op, false), p->title);
            notify_live_fill(&m, WM_ISLAND_MESSAGE, 0, 0, 0, title,
                             p->state == TX_FAILED
                                 ? "Failed. Open Transfers to see why."
                                 : "Stopped. What was done stays.",
                             "transfers", NULL, NULL);
        }
    }
    int err = notify_live_set(island_event, p->job, &m, NOTIFY_OPEN_TRANSFERS, NULL);
    if (err == 0)
        ti[k].island = true;
    if (!active)
        ti[k].job = 0;                  /* its island goes by itself */
}

/* What the person did with a job's island: Stop asks transferk to cancel
 * it (what is done stays; the job's end then replaces the island). */
static void island_event(uint64_t job, uint32_t what, uint32_t button)
{
    if (what == WM_ISLAND_EV_BUTTON && button == 0)
        tw.stop_job = job;              /* (the scene's check) */
    if (what == WM_ISLAND_EV_BUTTON && button == 0 && tk.port >= 0 && tw.asked) {
        struct tx_job_ref r = {
            .header = { .type = TX_CANCEL, .version = TX_VERSION, .request = ++tw.next_request },
            .job = job,
        };
        int err = port_send(tk.port, &r, sizeof r, NO_HANDLE, 0);
        if (err < 0)
            program_log(LOG_PROBLEM, "desktop: can't ask transferk to stop job %llu: %s",
                        (unsigned long long)job, error_name(err));
        else
            tw.cancel_request = r.header.request;
    } else if (what == WM_ISLAND_EV_CLOSED || what == WM_ISLAND_EV_ENDED) {
        int k = island_slot(job, false);
        if (k >= 0)
            ti[k].island = false;       /* (a still running job's: ended by pop-ups off) */
    }
}

/* transferk went: its jobs' islands go (the new one tells them again). */
static void islands_forget(void)
{
    for (int i = 0; i < TX_JOBS_MAX; i++)
        if (ti[i].job != 0) {
            notify_live_clear(island_event, ti[i].job);
            ti[i].job = 0;
        }
}

/* A job's progress from transferk: the panel's list and its island.
 * True if a job's state changed (the panel is drawn again). */
static bool progress_told(struct tx_progress *p)
{
    if (p->state < TX_QUEUED || p->state > TX_ASKING)
        return false;                   /* (hostile or newer: not shown) */
    p->title[sizeof p->title - 1] = '\0';
    uint8_t was = known_state(p->job);
    /* A watch turned on tells every job, the ended ones too: one the list
     * never knew ended long ago - not news, no island, no "done" count
     * (TX_WATCH_STATES never sent those). */
    if (was == 0 && !tjobs_active_state(p->state) && island_slot(p->job, false) < 0)
        return false;
    tjobs_told(&tw.list, p->job, p->state);    /* (its gen: heard in this seed) */
    island_show(p);
    return was != p->state;             /* the panel only on a state change */
}

void transfers_scene_progress(const struct tx_progress *p)
{
    struct tx_progress copy = *p;
    if (progress_told(&copy))
        panel_changed();
}

uint64_t transfers_scene_stopped(void)
{
    return tw.stop_job;
}

void transfers_read(void)
{
    bool changed = false;
    for (int n = 0; n < 256; n++) {     /* (the rest on the next wake) */
        uint8_t data[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long size = port_receive(tw.port, data, sizeof data, &info, 0);
        if (size < 0)
            break;
        if (info.handle >= 0)
            handle_close(info.handle);  /* nothing we asked for has one */
        struct tx_header h;
        if ((size_t)size < sizeof h)
            continue;
        memcpy(&h, data, sizeof h);
        if (h.version != TX_VERSION)
            continue;
        if (h.type == TX_EV_PROGRESS && size == (long)sizeof(struct tx_progress)) {
            struct tx_progress p;
            memcpy(&p, data, sizeof p);
            changed |= progress_told(&p);
        } else if (h.type == TX_EV_REPLY && size == (long)sizeof(struct tx_reply)) {
            struct tx_reply r;
            memcpy(&r, data, sizeof r);
            if (r.status < 0 && h.request == tw.cancel_request) {
                /* Stop refused (an agent's job asking, one that ended
                 * meanwhile): said in the log; the island shows the
                 * job's state as it is */
                r.text[sizeof r.text - 1] = '\0';
                program_log(LOG_PROBLEM, "desktop: transferk didn't stop the job: %s",
                            r.text[0] != '\0' ? r.text : error_name(r.status));
            } else if (r.status < 0 && !tw.refused) {
                tw.refused = true;
                program_log(LOG_PROBLEM, "desktop: transferk refused the panel (%s)",
                            error_name(r.status));
            }
            if (r.status == 0 && h.request == tw.seed_request)
                changed |= tjobs_seed_end(&tw.list, r.count, r.next);
        }
    }
    if (changed) {
        panel_changed();
        maybe_all_done();
    }
}

uint32_t transfers_active(void)
{
    return tjobs_active(&tw.list);
}

bool transfers_waiting(void)
{
    return tjobs_waiting(&tw.list);
}

void transfers_scene(uint32_t active, bool waiting)
{
    tjobs_clear(&tw.list);
    memset(ti, 0, sizeof ti);
    tw.stop_job = 0;
    for (uint32_t i = 0; i < active && i < TX_JOBS_MAX; i++)
        tjobs_told(&tw.list, 1000 + i, waiting && i == 0 ? TX_WAITING : TX_RUNNING);
    panel_changed();
}

void transfers_open_window(void)
{
    /* The window we started, if it is still there: to the front. */
    struct client *c = tw.window_pid != 0 ? client_of(tw.window_pid) : NULL;
    if (c != NULL)
        for (int i = stack_count - 1; i >= 0; i--)
            if (stack[i]->client == c) {
                window_activate(stack[i]);
                return;
            }
    const char *argv[] = { "transfers" };
    int64_t pid = program_launch_argv_pid("transfers", argv, 1);
    tw.window_pid = pid > 0 ? pid : 0;
}

static void start_transferk(void)
{
    struct file_info info;
    if (file_stat(WM_TRANSFER_PROGRAM, &info) < 0) {
        if (!tk.missing)
            program_log(LOG_PROBLEM, "desktop: %s is missing; no transfers",
                        WM_TRANSFER_PROGRAM);
        tk.missing = true;
        return;
    }
    const char *argv[] = { WM_TRANSFER_PROGRAM };
    int64_t pid = spawn(WM_TRANSFER_PROGRAM, argv, 1);
    if (pid < 0) {
        program_log(LOG_PROBLEM, "desktop: can't start %s: %s", WM_TRANSFER_PROGRAM,
                    error_name((int)pid));
        tk.next_start = desktop.now + tk.backoff;
        tk.backoff = tk.backoff * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : tk.backoff * 2;
        return;
    }
    tk.pid = pid;
    tk.started_at = desktop.now;
}

/* ms until it wants to run again. */
/* A running job that went quiet (a slow disk sends no new progress)
 * still gets its island after ISLAND_AFTER_MS. */
static void quiet_islands(void)
{
    for (int i = 0; i < TX_JOBS_MAX; i++)
        if (ti[i].job != 0 && !ti[i].island && ti[i].last.job == ti[i].job &&
            desktop.now - ti[i].seen_at >= ISLAND_AFTER_MS)
            island_show(&ti[i].last);
}

void transfers_scene_quiet(void)
{
    quiet_islands();
}

uint64_t transfers_tick(void)
{
    if (tk.missing)
        return UINT64_MAX;
    if (tk.pid != 0) {
        int code;
        int64_t got = wait_child_no_hang(tk.pid, &code);
        if (got == -EAGAIN) {
            /* Still running: the panel's watch (sent once its port is
             * known; again every RESEED_MS while jobs are active, every
             * IDLE_RESEED_MS while none is). */
            watch_transferk();
            quiet_islands();
            uint64_t every = transfers_active() > 0 ? RESEED_MS : IDLE_RESEED_MS;
            if (tw.asked && desktop.now >= tw.next_seed) {
                ask_states();
                tw.next_seed = desktop.now + every;
            } else if (tw.asked && tw.next_seed > desktop.now + every) {
                tw.next_seed = desktop.now + every;     /* (a job began) */
            }
            return 1000;                /* look again in 1 s */
        }
        /* It ended: its port is no good now. */
        program_log(LOG_PROBLEM, "desktop: %s ended (%d)", WM_TRANSFER_PROGRAM,
                    got < 0 ? (int)got : code);
        if (tk.port >= 0)
            handle_close(tk.port);
        tk.port = -1;
        tk.pid = 0;
        forget_jobs();                  /* the new one tells them again */
        if (desktop.now - tk.started_at >= RAN_LONG_MS)
            tk.backoff = BACKOFF_FIRST_MS;
        tk.next_start = desktop.now + (desktop.now - tk.started_at >= RAN_LONG_MS
                                           ? 0 : tk.backoff);
        if (desktop.now - tk.started_at < RAN_LONG_MS)
            tk.backoff = tk.backoff * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : tk.backoff * 2;
    }
    if (desktop.now >= tk.next_start)
        start_transferk();
    if (tk.missing)
        return UINT64_MAX;
    /* How long until we look again (the main loop's timeouts are relative). */
    return tk.pid != 0 ? 1000 : tk.next_start > desktop.now ? tk.next_start - desktop.now : 0;
}

static void answer(int port, int status)
{
    struct wm_ev_transfer_port m = {
        .header = { .type = WM_EV_TRANSFER_PORT },
        .status = status, .version = tk.version,
    };
    /* SEND only: the asker can talk to transferk, not hand on its port
     * (it can ask us again) nor receive on it. */
    (void)port_send(port, &m, sizeof m, status == 0 ? tk.port : NO_HANDLE,
                    status == 0 ? RIGHT_SEND : 0);
}

/* WM_TRANSFER_SHOW: well formed, and not from an agent - a window popping
 * up is the person's to cause (TR4 review). */
bool transfers_show_allowed(uint32_t sender_agent, const void *data, size_t size)
{
    const struct wm_transfer_connect *m = data;
    return sender_agent == 0 && size == sizeof *m && m->header.type == WM_TRANSFER_SHOW &&
           m->reserved[0] == 0 && m->reserved[1] == 0;
}

bool transfers_message(int64_t pid, const void *data, size_t size, int handle)
{
    const struct wm_header *h = data;
    if (h->type == WM_TRANSFER_PORT) {
        const struct wm_transfer_port *m = data;
        if (pid != 0 && pid == tk.pid && size == sizeof *m && m->reserved == 0 &&
            handle >= 0) {
            if (tk.port >= 0)
                handle_close(tk.port);
            tk.port = handle;
            tk.version = m->version;
            forget_jobs();              /* a new port: watch it afresh */
            watch_transferk();
            return true;
        }
        /* Without a port: nothing to keep (an older transferk's "still
         * here?" ping; today's watches our port for its hang-up). */
        if (pid != tk.pid)
            program_log(LOG_PROBLEM, "desktop: WM_TRANSFER_PORT from pid %lld, not our "
                        "transferk: dropped", (long long)pid);
        if (handle >= 0)
            handle_close(handle);
        return true;
    }
    if (h->type == WM_TRANSFER_SHOW) {
        const struct wm_transfer_connect *m = data;
        (void)m;
        if (desktop.sender_agent != 0)
            program_log(LOG_PROBLEM, "desktop: WM_TRANSFER_SHOW from agent %u: ignored",
                        desktop.sender_agent);
        if (transfers_show_allowed(desktop.sender_agent, data, size))
            transfers_open_window();
        if (handle >= 0)
            handle_close(handle);
        return true;
    }
    if (h->type == WM_TRANSFER_CONNECT) {
        const struct wm_transfer_connect *m = data;
        if (size == sizeof *m && m->reserved[0] == 0 && m->reserved[1] == 0 && handle >= 0)
            answer(handle, tk.port >= 0 ? 0 : -EAGAIN);
        if (handle >= 0)
            handle_close(handle);
        return true;
    }
    return false;
}

/* The desktop is closing: transferk goes too. Its jobs are in their
 * journals and resume with the next session. */
void transfers_stop(void)
{
    forget_jobs();
    if (tk.port >= 0)
        handle_close(tk.port);
    tk.port = -1;
    if (tk.pid != 0) {
        (void)kill(tk.pid);
        int code;
        (void)wait_child(tk.pid, &code);
        tk.pid = 0;
    }
}
