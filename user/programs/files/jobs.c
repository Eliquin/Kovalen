/*
 * jobs.c - copying, moving and deleting off the window's thread (K164).
 *
 * A paste, a drop, Delete (to the Trash or for good), Restore and Empty
 * Trash are a JOB: file_job_run is the work of a kui task (TK7: kui
 * runs it on a worker thread and brings its end back to update as a
 * message), so the window goes on as usual - other folders can be
 * opened, searched and sorted while a big copy runs.
 *
 * This file is the engine alone - it never draws and never touches the
 * window's state - so the self-test runs it directly. main.c starts the
 * task, shows the job's progress in the status bar now and then (a kui
 * timer), cancels it on Esc, and when its message comes, reads the
 * folder again and says how it went.
 *
 * ONE JOB AT A TIME. A second paste or delete while one runs is refused
 * with a sentence (main.c); browsing, opening, renaming and starring go
 * on as usual. (The desktop runs several at once, programs/desktop/
 * jobs.c; Files has one status bar to show one job in.)
 *
 * WHAT THE TWO THREADS SHARE
 *   Before the task starts the window fills in the job's inputs; from
 *   then on the worker only reads them.
 *   The results (the report, `done`, the names made...) are the worker's
 *   alone until the task's message arrives (kui hands it over once the
 *   work has returned); the window reads them only after that.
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
        /* An undo of a move from several folders: each back into its own. */
        const char *dest = job->dests != NULL ? job->dests[i] : job->dest;
        char why[REPORT_LINE_MAX];
        const char *problem = paste_problem(from, dest, job->move, why, sizeof why);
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
        /* An undo puts things back under their old names (job->names). */
        const char *want = job->names != NULL ? job->names[i] : path_name(from);
        int err = free_destination(dest, want, is_folder, strcmp(parent, dest) == 0, target);
        if (err < 0) {
            report_failure(&job->report, "find a free name for", from, err);
            continue;
        }
        if (strcmp(path_name(target), want) != 0)
            job->report.renamed++;
        err = job->move ? move_tree(from, target, &job->report, ctx)
                        : copy_tree(from, target, &job->report, ctx);
        job->done[i] = err == 0;
        if (job->done[i])
            strlcpy(job->landed[i], path_name(target), FILE_NAME_MAX);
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
        job->done[i] = trash_put(job->trash, job->paths[i], job->landed[i], FILE_NAME_MAX,
                                 &job->report, ctx) == 0;
}

static void run_restore(struct file_job *job, struct op_context *ctx)
{
    for (size_t i = 0; i < job->count && !cancelled(job); i++) {
        job->done[i] = trash_restore(job->trash, path_name(job->paths[i]), job->restored_to,
                                     &job->report, ctx) == 0;
        if (job->done[i])               /* where it went, for Undo (commands.c) */
            strlcpy(job->restored[i], job->restored_to, FILE_PATH_MAX);
    }
}

int64_t file_job_run(struct file_job *job)
{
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
    return job->report.cancelled ? -ECANCELED : 0;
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
        /* Where each one went, for Undo (commands.c). */
        if (kind == FILE_JOB_TRANSFER || kind == FILE_JOB_TRASH)
            job->landed = calloc(slots, FILE_NAME_MAX);
        if (kind == FILE_JOB_RESTORE)
            job->restored = calloc(slots, FILE_PATH_MAX);
    }
    bool no_landed = kind != FILE_JOB_TRANSFER && kind != FILE_JOB_TRASH;
    if (job == NULL || job->done == NULL || (kind == FILE_JOB_TRANSFER && job->made == NULL) ||
        (!no_landed && job->landed == NULL) ||
        (kind == FILE_JOB_RESTORE && job->restored == NULL)) {
        if (job != NULL) {
            free(job->done);
            free(job->made);
            free(job->landed);
            free(job->restored);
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

void file_job_free(struct file_job *job)
{
    if (job == NULL)
        return;
    free(job->paths);
    free(job->done);
    free(job->made);
    free(job->landed);
    free(job->restored);
    free(job->names);
    free(job->dests);
    free(job);
}
