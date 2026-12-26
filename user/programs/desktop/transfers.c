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
 */
#include "desktop.h"

#define BACKOFF_FIRST_MS    1000
#define BACKOFF_MAX_MS      60000
#define RAN_LONG_MS         30000       /* ran this long: restart at once   */

static struct {
    int64_t  pid;                       /* 0: not running                   */
    int      port;                      /* its port, -1 until it sends it   */
    uint32_t version;
    uint64_t started_at;
    uint64_t next_start;                /* when to (re)start it             */
    uint64_t backoff;
    bool     missing;                   /* no /bin/transferk: never started */
} tk = { .port = -1, .backoff = BACKOFF_FIRST_MS };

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
uint64_t transfers_tick(void)
{
    if (tk.missing)
        return UINT64_MAX;
    if (tk.pid != 0) {
        int code;
        int64_t got = wait_child_no_hang(tk.pid, &code);
        if (got == -EAGAIN)
            return 1000;                /* still running: look again in 1 s */
        /* It ended: its port is no good now. */
        program_log(LOG_PROBLEM, "desktop: %s ended (%d)", WM_TRANSFER_PROGRAM,
                    got < 0 ? (int)got : code);
        if (tk.port >= 0)
            handle_close(tk.port);
        tk.port = -1;
        tk.pid = 0;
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
            return true;
        }
        /* Without a port, from our transferk: its "still here?" (it
         * stops when a send to us fails). */
        if (pid != tk.pid)
            program_log(LOG_PROBLEM, "desktop: WM_TRANSFER_PORT from pid %lld, not our "
                        "transferk: dropped", (long long)pid);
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
