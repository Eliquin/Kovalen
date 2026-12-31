/*
 * jobs.c - copies and moves into the desktop, several at once (K261; on
 * transferk since TR4).
 *
 * A drop or a paste onto the wallpaper (or onto a folder icon on it)
 * becomes a JOB. The work itself is transferk's, the person's transfer
 * service (docs/TRANSFERS.md section 14): one engine with a journal, the
 * per-file queue and the Transfers window. Each desktop job is a worker
 * thread that hands its list to the batch library (transfer/batch.c) and
 * follows it to its end, so the screen never stops. One runs at a time
 * (JOBS_AT_ONCE: every desktop job writes to the desktop's disk, where
 * transferk runs one job at a time anyway), and beside them at most
 * TRASH_JOBS_AT_ONCE Deletes; the others wait in a queue and start in the
 * order they came. Nothing is refused for being busy.
 * Each worker has a transferk connection of its own (tx_header.conn),
 * beside the one transfers.c keeps for the panel.
 *
 * A NAME THAT IS TAKEN: the person's setting ([files] name_clash,
 * Settings > Storage, read when the job is made): "ask" sets the clashing
 * files aside - the rest are copied, and icons.c says how many wait and
 * opens the Transfers window; "rename" gives the copy "x (2)" at once (a
 * folder too). A copy into its own folder is "x - Copy". Nothing is ever
 * overwritten.
 *
 * The worker talks to transferk through the desktop like any program
 * (WM_TRANSFER_CONNECT): the main thread answers it, so the main thread
 * itself never waits on transferk.
 *
 * This file is the engine alone - no windows - so the self-test can run
 * it (against its own transferk, jobs_use_service): icons.c gives each
 * job its small progress box with Cancel, says how it went at the end,
 * and reads the folder again.
 *
 * THE LIFE OF A JOB
 *   waiting    in the queue; no thread yet. Cancel ends it at once: it
 *              never starts and touches nothing.
 *   running    on its worker. Cancel sets `cancel`; the worker cancels
 *              the transferk job it follows within 100 ms.
 *   finished   the worker has returned (or it was cancelled while
 *              waiting); jobs_poll hands it to icons.c once, after
 *              joining the thread, and a waiting job takes its place.
 * A worker that can't be had (thread_create failing: out of memory) is
 * asked for again at the next poll - the job just waits longer.
 *
 * WHAT THE WORKERS SHARE
 * Nothing: each job has its own paths, report, results and connection;
 * the main thread reads `items_done`, `items_total`, `bytes_done`,
 * `bytes_total`, `counted` and `finished` with atomics and the current
 * file's name under `current_lock` (jobs_current_name), and writes only
 * `cancel`. The results are read only after `finished`.
 */
#include "desktop.h"
#include "fileops/fileops.h"
#include "transfer/batch.h"

static struct {
    struct desk_job  *first, *last;     /* in the order they were added    */
    uint32_t          next_id;
    unsigned          sequence;         /* starts and ends, counted        */
    volatile uint32_t hold;             /* the self-test: workers wait     */
    const char       *service;          /* the self-test's transferk       */
} jobs = { .next_id = 1 };

void jobs_use_service(const char *name)
{
    jobs.service = name;
}

/* ------------------------------------------------------------ the worker -- */

static bool job_cancelled(void *arg)
{
    struct desk_job *j = arg;
    return __atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE) != 0;
}

static void job_progress(void *arg, const struct tx_progress *p, uint64_t before_bytes,
                         uint32_t before_items)
{
    struct desk_job *j = arg;
    __atomic_store_n(&j->items_done, before_items + p->items_done, __ATOMIC_RELEASE);
    __atomic_store_n(&j->items_total, before_items + p->items_total, __ATOMIC_RELEASE);
    __atomic_store_n(&j->bytes_done, before_bytes + p->bytes_done, __ATOMIC_RELEASE);
    __atomic_store_n(&j->bytes_total, before_bytes + p->bytes_total, __ATOMIC_RELEASE);
    /* transferk lists every item first (its walk: the totals still grow,
     * nothing is worked on yet); once an item is worked on or done, the
     * totals are the job's whole. */
    if (p->current != TJ_NONE || p->items_done > 0)
        __atomic_store_n(&j->counted, 1, __ATOMIC_RELEASE);
}

/* The name of the file or folder transferk works on now (batch.c looks
 * it up): for the box; "" when it can't be told. */
static void job_current(void *arg, uint32_t item, const char *name)
{
    struct desk_job *j = arg;
    (void)item;
    mutex_lock(&j->current_lock);
    strlcpy(j->current, name, sizeof j->current);
    mutex_unlock(&j->current_lock);
}

void jobs_current_name(struct desk_job *j, char *out, size_t size)
{
    mutex_lock(&j->current_lock);
    strlcpy(out, j->current, size);
    mutex_unlock(&j->current_lock);
}

static void job_note(void *arg, const char *what, const char *why)
{
    struct desk_job *j = arg;
    char line[REPORT_LINE_MAX];
    snprintf(line, sizeof line, "%s: %s", what, why);
    report_note(&j->report, line);
}

static void work(struct desk_job *j)
{
    struct tc_client c;
    int err = jobs.service != NULL ? tc_connect_name(&c, jobs.service) : tc_connect(&c);
    if (err < 0) {
        j->report.failures++;
        job_note(j, "Nothing was done", err == -EAGAIN
                     ? "the transfer service (transferk) is starting; try again in a moment"
                     : "the transfer service (transferk) can't be reached");
        return;
    }
    struct tx_reply r;
    (void)tc_watch(&c, true, &r);       /* (without: the record is still read) */
    struct tb_item *items = calloc(j->count, sizeof *items);
    char (*picked)[TJ_NAME_MAX] = calloc(j->count, TJ_NAME_MAX);
    if (items == NULL || picked == NULL) {
        j->report.failures++;
        job_note(j, "Nothing was done", "not enough memory");
        goto out;
    }
    for (size_t i = 0; i < j->count; i++) {
        struct tb_item *it = &items[i];
        it->source = j->paths[i];
        if (j->trash) {
            it->op = TJ_MOVE;           /* a Move to Trash (protocol.h)   */
            it->conflict = TJ_KEEP_BOTH;
            it->flags = TJ_TRASH;
            continue;
        }
        it->dest = j->dest;
        it->op = j->move ? TJ_MOVE : TJ_COPY;
        it->flags = !j->move && j->verify_copies ? TJ_VERIFY : 0;      /* (moves always are) */
        if (tb_free_name(j->paths[i], j->dest, j->rename_clashes, picked[i])) {
            it->name = picked[i];       /* "x - Copy", or "x (2)" by the setting */
            it->conflict = TJ_KEEP_BOTH;
            if (strcmp(picked[i], path_name(j->paths[i])) != 0)
                j->report.renamed++;
        } else {
            it->conflict = j->rename_clashes ? TJ_KEEP_BOTH : TJ_ASK;
        }
    }
    struct tb_batch b = { .items = items, .count = j->count, .on_progress = job_progress,
                          .on_current = job_current, .cancelled = job_cancelled, .note = job_note, .arg = j };
    err = tb_run(&c, &b);
    if (err == -ENOMEM) {
        j->report.failures++;
        job_note(j, "Not everything was asked for", "not enough memory");
    }
    j->report.failures += b.failures;
    j->report.items = b.tops_done;
    j->report.files = b.items_done;
    j->report.bytes = b.bytes;
    j->report.renamed += b.renamed;
    j->report.cancelled = b.was_cancelled;
    j->waiting = b.waiting;
    j->paused = b.paused;
    snprintf(j->paused_why, sizeof j->paused_why, "%s", b.paused_why);
    j->tx_job = b.last_job;
out:
    free(items);
    free(picked);
    tc_close(&c);
}

static int job_thread(void *argument)
{
    struct desk_job *j = argument;
    /* The self-test holds the workers to see them all running at once. */
    while (__atomic_load_n(&jobs.hold, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE))
        sleep_ms(5);
    if (__atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE))
        j->report.cancelled = true;
    else
        work(j);
    __atomic_store_n(&j->finished, 1, __ATOMIC_RELEASE);
    return 0;
}

/* ------------------------------------------------------------- the queue -- */

/* Jobs of one kind running (started, not handed back): copies and moves,
 * or Deletes' Trash jobs. */
static size_t running_count(bool trash)
{
    size_t n = 0;
    for (struct desk_job *j = jobs.first; j != NULL; j = j->next)
        n += j->started && j->trash == trash;
    return n;
}

/* Give waiting jobs a worker, oldest first: copies and moves while fewer
 * than JOBS_AT_ONCE run, Deletes while fewer than TRASH_JOBS_AT_ONCE run
 * (a Delete doesn't wait behind a long copy, but many Deletes in a row -
 * or a script driving the desktop - no longer start a thread each;
 * audit 15, r3 F12). */
static void start_waiting(void)
{
    size_t running = running_count(false), trashing = running_count(true);
    for (struct desk_job *j = jobs.first; j != NULL; j = j->next) {
        if (j->started || __atomic_load_n(&j->finished, __ATOMIC_ACQUIRE))
            continue;
        if (j->trash ? trashing >= TRASH_JOBS_AT_ONCE : running >= JOBS_AT_ONCE)
            continue;
        if (thread_create(&j->thread, job_thread, j) < 0)
            return;                     /* no thread now: the next poll   */
        j->started = true;
        j->start_order = ++jobs.sequence;
        if (j->trash)
            trashing++;
        else
            running++;
    }
}

static struct desk_job *add(const char *const *paths, size_t count, const char *dest,
                           bool move, bool trash, bool rename_clashes, bool verify_copies);

struct desk_job *jobs_add(const char *const *paths, size_t count, const char *dest, bool move,
                          bool rename_clashes, bool verify_copies)
{
    return add(paths, count, dest, move, false, rename_clashes, verify_copies);
}

struct desk_job *jobs_add_trash(const char *const *paths, size_t count)
{
    return add(paths, count, "", true, true, false, false);
}

static struct desk_job *add(const char *const *paths, size_t count, const char *dest,
                           bool move, bool trash, bool rename_clashes, bool verify_copies)
{
    if (count == 0)
        return NULL;
    struct desk_job *j = calloc(1, sizeof *j);
    if (j == NULL)
        return NULL;
    j->paths = malloc(count * FILE_PATH_MAX);
    if (j->paths == NULL) {
        free(j);
        return NULL;
    }
    for (size_t i = 0; i < count; i++)
        strlcpy(j->paths[i], paths[i], FILE_PATH_MAX);
    j->count = count;
    strlcpy(j->dest, dest, sizeof j->dest);
    j->move = move;
    j->trash = trash;
    j->rename_clashes = rename_clashes;
    j->verify_copies = verify_copies;
    report_init(&j->report);
    j->id = jobs.next_id++;
    if (jobs.next_id == 0)
        jobs.next_id = 1;
    if (jobs.last != NULL)
        jobs.last->next = j;
    else
        jobs.first = j;
    jobs.last = j;
    start_waiting();
    return j;
}

void jobs_cancel(struct desk_job *j)
{
    if (j == NULL)
        return;
    __atomic_store_n(&j->cancel, 1, __ATOMIC_RELEASE);
    if (!j->started) {
        /* Never started: done now, nothing touched. */
        j->report.cancelled = true;
        __atomic_store_n(&j->finished, 1, __ATOMIC_RELEASE);
    }
}

static void unlink_job(struct desk_job *j)
{
    struct desk_job **link = &jobs.first, *previous = NULL;
    while (*link != NULL && *link != j) {
        previous = *link;
        link = &(*link)->next;
    }
    if (*link == NULL)
        return;
    *link = j->next;
    if (jobs.last == j)
        jobs.last = previous;
    j->next = NULL;
}

struct desk_job *jobs_poll(void)
{
    for (struct desk_job *j = jobs.first; j != NULL; j = j->next) {
        if (!__atomic_load_n(&j->finished, __ATOMIC_ACQUIRE))
            continue;
        if (j->started)
            thread_join(j->thread, NULL);
        unlink_job(j);
        j->end_order = ++jobs.sequence;
        start_waiting();                /* its place goes to the next     */
        return j;
    }
    start_waiting();                    /* a worker that couldn't be had  */
    return NULL;
}

void jobs_free(struct desk_job *j)
{
    if (j == NULL)
        return;
    free(j->paths);
    free(j);
}

struct desk_job *jobs_first(void)
{
    return jobs.first;
}

bool jobs_busy(void)
{
    return jobs.first != NULL;
}

size_t jobs_waiting_before(const struct desk_job *job)
{
    size_t n = 0;
    for (struct desk_job *j = jobs.first; j != NULL && j != job; j = j->next)
        n += !j->started && !__atomic_load_n(&j->finished, __ATOMIC_ACQUIRE);
    return n;
}

void jobs_hold(bool hold)
{
    __atomic_store_n(&jobs.hold, hold ? 1u : 0u, __ATOMIC_RELEASE);
}
