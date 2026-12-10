/*
 * jobs.c - copies and moves into the desktop, several at once (K261).
 *
 * A drop or a paste onto the wallpaper (or onto a folder icon on it)
 * becomes a JOB: fileops' copy_tree / move_tree over its list of paths,
 * never overwriting (free_destination names a copy "x (2)"), on a thread
 * of its own so the screen never stops. Up to JOBS_AT_ONCE run at the
 * same time; any more wait in a queue and start, in the order they came,
 * as running ones finish. Nothing is refused for being busy.
 *
 * This file is the engine alone - no windows - so the self-test can run
 * it: icons.c gives each job its small progress box with Cancel, says
 * how it went at the end, and reads the folder again.
 *
 * THE LIFE OF A JOB
 *   waiting    in the queue; no thread yet. Cancel ends it at once: it
 *              never starts and touches nothing.
 *   running    on its worker. Cancel sets `cancel`; the worker stops at
 *              the next file or 64 KiB (fileops' progress call).
 *   finished   the worker has returned (or it was cancelled while
 *              waiting); jobs_poll hands it to icons.c once, after
 *              joining the thread, and a waiting job takes its place.
 * A worker that can't be had (thread_create failing: out of memory) is
 * asked for again at the next poll - the job just waits longer.
 *
 * WHAT THE WORKERS SHARE
 * Nothing but the folders: each job has its own paths, report and flags;
 * the main thread reads `item` and `finished` with atomics, and writes
 * only `cancel`. Two jobs copying things of the same name into one folder
 * at the same moment can both choose the same free name "x (2)"; the
 * second then fails on it ("already exists") and says so - nothing is
 * ever overwritten.
 */
#include "desktop.h"
#include "fileops/fileops.h"

static struct {
    struct desk_job  *first, *last;     /* in the order they were added    */
    uint32_t          next_id;
    unsigned          sequence;         /* starts and ends, counted        */
    volatile uint32_t hold;             /* the self-test: workers wait     */
} jobs = { .next_id = 1 };

/* ------------------------------------------------------------ the worker -- */

static bool job_progress(void *context, const struct op_report *r, const char *verb,
                         const char *current)
{
    struct desk_job *j = context;
    (void)r;
    (void)verb;
    (void)current;
    return __atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE) == 0;
}

static int job_thread(void *argument)
{
    struct desk_job *j = argument;
    /* The self-test holds the workers to see them all running at once. */
    while (__atomic_load_n(&jobs.hold, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE))
        sleep_ms(5);
    struct op_context ctx = { job_progress, j, 0 };
    for (size_t i = 0; i < j->count && !j->report.cancelled; i++) {
        __atomic_store_n(&j->item, (uint32_t)i, __ATOMIC_RELEASE);
        if (__atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE)) {
            j->report.cancelled = true;
            break;
        }
        const char *from = j->paths[i];
        char parent[FILE_PATH_MAX], target[FILE_PATH_MAX];
        path_parent(from, parent);
        struct file_info info;
        bool is_folder = file_stat(from, &info) == 0 && info.type == FILE_TYPE_DIR;
        int err = free_destination(j->dest, path_name(from), is_folder,
                                   strcmp(parent, j->dest) == 0, target);
        if (err < 0) {
            report_failure(&j->report, "find a free name for", from, err);
            continue;
        }
        if (strcmp(path_name(target), path_name(from)) != 0)
            j->report.renamed++;
        if (j->move)
            move_tree(from, target, &j->report, &ctx);
        else
            copy_tree(from, target, &j->report, &ctx);
    }
    __atomic_store_n(&j->finished, 1, __ATOMIC_RELEASE);
    return 0;
}

/* ------------------------------------------------------------- the queue -- */

static size_t running_count(void)
{
    size_t n = 0;
    for (struct desk_job *j = jobs.first; j != NULL; j = j->next)
        n += j->started;
    return n;
}

/* Give waiting jobs a worker, oldest first, while fewer than
 * JOBS_AT_ONCE run. */
static void start_waiting(void)
{
    size_t running = running_count();
    for (struct desk_job *j = jobs.first; j != NULL && running < JOBS_AT_ONCE; j = j->next) {
        if (j->started || __atomic_load_n(&j->finished, __ATOMIC_ACQUIRE))
            continue;
        if (thread_create(&j->thread, job_thread, j) < 0)
            return;                     /* no thread now: the next poll   */
        j->started = true;
        j->start_order = ++jobs.sequence;
        running++;
    }
}

struct desk_job *jobs_add(const char *const *paths, size_t count, const char *dest, bool move)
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
