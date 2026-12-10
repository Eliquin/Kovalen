/*
 * jobs.c - copying, moving and deleting on a thread of their own (K164).
 *
 * A paste, a drop, Delete (to the Trash or for good), Restore and Empty
 * Trash used to run inside the event loop, which only looked at the
 * keyboard between two 64 KiB pieces: the window showed the progress,
 * but nothing else could be done until the work was over. Now the work
 * is a JOB on a worker thread, and the window goes on as usual - other
 * folders can be opened, searched and sorted while a big copy runs.
 *
 * This file is the engine alone - it never draws and never touches the
 * window's state - so the self-test can run it. main.c starts a job,
 * shows its progress in the status bar now and then, cancels it on Esc,
 * and when it has finished, reads the folder again and says how it went.
 *
 * ONE JOB AT A TIME. A second paste or delete while one runs is refused
 * with a sentence (main.c); browsing, opening, renaming and starring go
 * on as usual. (The desktop runs several at once, programs/desktop/
 * jobs.c; Files has one status bar to show one job in.)
 *
 * WHAT THE TWO THREADS SHARE
 *   Before file_job_start the window fills in the job's inputs; from
 *   then on the worker only reads them.
 *   The results (the report, `done`, the names made...) are the worker's
 *   alone until it sets `finished` (last, with a release store); the
 *   window reads them only after that (with an acquire load) - and
 *   after joining the thread.
 *   While it runs, the only things both touch are `progress` (under
 *   `lock`: the name being worked on is text) and `cancel` (an atomic
 *   flag the window sets; the worker looks at it in fileops' progress
 *   call: at the next file or the next 64 KiB).
 *   Problems are logged from the worker as they happen (fileops'
 *   report_hook -> files_log, which has a lock of its own in log.c).
 * The window's own state - the listing, the starred list, the clipboard,
 * the status bar - is never touched by the worker: main.c does all of
 * that when the job has finished.
 */
#include "files.h"

/* Room for a deep tree: fileops copies and deletes folder by folder,
 * recursively, with a few paths on the stack per level. */
#define JOB_STACK (256u * 1024)

static volatile uint32_t jobs_held;     /* the self-test: workers wait     */

/* ------------------------------------------------------------ the worker -- */

/* fileops' progress call, on the worker: note how far it got (for the
 * window to show) and say whether to go on. */
static bool job_progress(void *context, const struct op_report *r, const char *verb,
                         const char *current)
{
    struct file_job *job = context;
    mutex_lock(&job->lock);
    strlcpy(job->progress.verb, verb, sizeof job->progress.verb);
    strlcpy(job->progress.current, path_name(current), sizeof job->progress.current);
    /* Counting passes an empty report of its own: keep the counts. */
    if (strcmp(verb, "Counting") != 0) {
        job->progress.files = r->files;
        job->progress.bytes = r->bytes;
    }
    mutex_unlock(&job->lock);
    return __atomic_load_n(&job->cancel, __ATOMIC_ACQUIRE) == 0;
}

static bool cancelled(struct file_job *job)
{
    if (__atomic_load_n(&job->cancel, __ATOMIC_ACQUIRE))
        job->report.cancelled = true;
    return job->report.cancelled;
}

/*
 * Before a copy: is there room for it? The sources are counted first, so
 * the progress can say how much of the copy is done - and a copy that
 * can't fit is refused before it writes anything (`no_room`), instead of
 * failing at 90% with the disk full. A source that can't be counted
 * leaves the total unknown: the copy then says what fails.
 */
static void check_room(struct file_job *job, struct op_context *ctx)
{
    struct fs_info fs;
    bool known = fs_info(job->dest, &fs) == 0 && fs.total_bytes > 0;
    uint64_t total = 0;
    for (size_t i = 0; i < job->count; i++) {
        struct tree_count one;
        int err = tree_count(job->paths[i], &one, ctx);
        if (err == -EINTR) {
            job->report.cancelled = true;
            job->cancelled_counting = true;
            return;
        }
        if (err < 0)
            return;                     /* can't tell */
        total += one.bytes;
    }
    if (known && total > fs.free_bytes) {
        job->no_room = true;
        job->need = total;
        job->room = fs.free_bytes;
        return;
    }
    mutex_lock(&job->lock);
    job->progress.total = total;
    mutex_unlock(&job->lock);
}

/* Copy (or move) every path into `dest`, never overwriting: a name that
 * is taken gets "(2)" (free_destination). */
static void run_transfer(struct file_job *job, struct op_context *ctx)
{
    if (job->check_room && !job->move) {
        check_room(job, ctx);
        if (job->no_room || job->report.cancelled)
            return;
    }
    for (size_t i = 0; i < job->count && !cancelled(job); i++) {
        const char *from = job->paths[i];
        char why[REPORT_LINE_MAX];
        const char *problem = paste_problem(from, job->dest, job->move, why, sizeof why);
        if (problem != NULL) {
            if (job->refused < JOB_REFUSALS)
                strlcpy(job->refusals[job->refused], problem, REPORT_LINE_MAX);
            job->refused++;
            continue;
        }
        char parent[FILE_PATH_MAX], target[FILE_PATH_MAX];
        path_parent(from, parent);
        struct file_info info;
        bool is_folder = file_stat(from, &info) == 0 && info.type == FILE_TYPE_DIR;
        int err = free_destination(job->dest, path_name(from), is_folder,
                                   strcmp(parent, job->dest) == 0, target);
        if (err < 0) {
            report_failure(&job->report, "find a free name for", from, err);
            continue;
        }
        if (strcmp(path_name(target), path_name(from)) != 0)
            job->report.renamed++;
        err = job->move ? move_tree(from, target, &job->report, ctx)
                        : copy_tree(from, target, &job->report, ctx);
        job->done[i] = err == 0;
        /* Even a partly copied folder exists now: the window selects it. */
        if (file_stat(target, &info) == 0)
            strlcpy(job->made[job->made_count++], path_name(target), FILE_NAME_MAX);
    }
}

/* Delete for good; in the Trash, its note goes too. */
static void run_delete(struct file_job *job, struct op_context *ctx)
{
    for (size_t i = 0; i < job->count && !cancelled(job); i++) {
        char parent[FILE_PATH_MAX];
        path_parent(job->paths[i], parent);
        int err;
        if (job->trash_files[0] != '\0' && strcmp(parent, job->trash_files) == 0)
            err = trash_erase(job->trash, path_name(job->paths[i]), &job->report, ctx);
        else
            err = delete_tree(job->paths[i], &job->report, ctx);
        job->done[i] = err == 0;
    }
}

static void run_trash(struct file_job *job, struct op_context *ctx)
{
    for (size_t i = 0; i < job->count && !cancelled(job); i++)
        job->done[i] = trash_put(job->trash, job->paths[i], NULL, 0, &job->report, ctx) == 0;
}

static void run_restore(struct file_job *job, struct op_context *ctx)
{
    for (size_t i = 0; i < job->count && !cancelled(job); i++)
        job->done[i] = trash_restore(job->trash, path_name(job->paths[i]), job->restored_to,
                                     &job->report, ctx) == 0;
}

static int job_thread(void *argument)
{
    struct file_job *job = argument;
    /* The self-test holds the worker, to cancel it before it begins. */
    while (__atomic_load_n(&jobs_held, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&job->cancel, __ATOMIC_ACQUIRE))
        sleep_ms(5);
    struct op_context ctx = { job_progress, job, 0 };
    if (!cancelled(job)) {
        switch (job->kind) {
        case FILE_JOB_TRANSFER:    run_transfer(job, &ctx); break;
        case FILE_JOB_DELETE:      run_delete(job, &ctx); break;
        case FILE_JOB_TRASH:       run_trash(job, &ctx); break;
        case FILE_JOB_RESTORE:     run_restore(job, &ctx); break;
        case FILE_JOB_EMPTY_TRASH: trash_empty(job->trash, &job->report, &ctx); break;
        }
    }
    __atomic_store_n(&job->finished, 1, __ATOMIC_RELEASE);
    return 0;
}

/* ------------------------------------------------------------ the window -- */

struct file_job *file_job_new(enum file_job_kind kind, char (*paths)[FILE_PATH_MAX],
                              size_t count)
{
    struct file_job *job = calloc(1, sizeof *job);
    size_t slots = count > 0 ? count : 1;
    if (job != NULL) {
        job->done = calloc(slots, sizeof *job->done);
        if (kind == FILE_JOB_TRANSFER)
            job->made = malloc(slots * FILE_NAME_MAX);
    }
    if (job == NULL || job->done == NULL || (kind == FILE_JOB_TRANSFER && job->made == NULL)) {
        if (job != NULL) {
            free(job->done);
            free(job);
        }
        free(paths);
        return NULL;
    }
    job->kind = kind;
    job->paths = paths;
    job->count = count;
    report_init(&job->report);
    return job;
}

int file_job_start(struct file_job *job)
{
    int err = thread_create_sized(&job->thread, job_thread, job, JOB_STACK);
    if (err == 0)
        job->started = true;
    return err;
}

bool file_job_finished(const struct file_job *job)
{
    return __atomic_load_n(&job->finished, __ATOMIC_ACQUIRE) != 0;
}

void file_job_cancel(struct file_job *job)
{
    __atomic_store_n(&job->cancel, 1, __ATOMIC_RELEASE);
}

bool file_job_cancelling(const struct file_job *job)
{
    return __atomic_load_n(&job->cancel, __ATOMIC_ACQUIRE) != 0;
}

void file_job_progress(struct file_job *job, struct file_job_progress *out)
{
    mutex_lock(&job->lock);
    *out = job->progress;
    mutex_unlock(&job->lock);
}

void file_job_wait(struct file_job *job)
{
    if (job->started) {
        thread_join(job->thread, NULL);
        job->started = false;
    }
}

void file_job_free(struct file_job *job)
{
    if (job == NULL)
        return;
    file_job_wait(job);
    free(job->paths);
    free(job->done);
    free(job->made);
    free(job);
}

void file_jobs_hold(bool hold)
{
    __atomic_store_n(&jobs_held, hold ? 1u : 0u, __ATOMIC_RELEASE);
}
