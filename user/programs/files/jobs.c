/*
 * jobs.c - copying, moving and deleting through transferk (K164; TR4).
 *
 * A paste, a drop, Delete (to the Trash or for good), Restore and Empty
 * Trash are a JOB: file_job_run is the work of a kui task (TK7: kui
 * runs it on a worker thread and brings its end back to update as a
 * message), so the window goes on as usual while it runs.
 *
 * THE WORK IS TRANSFERK'S (TR4, docs/TRANSFERS.md section 14). The
 * person's transfer service does every copy, move and delete: one engine
 * with a journal (a power cut resumes the job), the per-file queue, and
 * the Transfers window that shows every job of every program. This file
 * is its client. It
 *   - checks what Files always checked first, before anything is asked
 *     (paste_problem: into itself, onto itself; and for a copy whether it
 *     fits, check_room);
 *   - hands the list to the batch library (transfer/batch.c, shared with
 *     the desktop and the `transfer` command): one transferk job per
 *     source folder (and per destination, for an Undo's move), followed
 *     until it ends, waits for the person or pauses (its progress to the
 *     status bar, Esc cancels it), and where each item went read back;
 *   - turns that into the results the window has always had (done,
 *     landed, made, restored), so Undo and the selection go on as before.
 * A name that is taken: the person's setting ([files] name_clash,
 * Settings > Storage; owner, 26 December 2026) - "ask" sets the clashing
 * files aside in the job (the rest are copied) and the window says how
 * many wait and opens Transfers; "rename" gives the copy "name (2)" at
 * once. A copy into its own folder is always "name - Copy" (its names are
 * picked here, as before), and the Trash and Restore always keep both.
 *
 * Without transferk (it is starting, or the desktop isn't there) nothing
 * is done and the job says so: there is no second engine to fall back on.
 *
 * WHAT THE TWO THREADS SHARE
 *   Before the task starts the window fills in the job's inputs; from
 *   then on the worker only reads them.
 *   The results are the worker's alone until the task's message arrives;
 *   the window reads them only after that.
 *   While it runs, the only things both touch are `progress` (under
 *   `lock`) and `cancel` (an atomic flag the window sets; the worker sends
 *   TX_CANCEL for the job it follows at its next look, within 100 ms).
 * The connection to transferk is the worker's alone (one per job).
 */
#include "files.h"
#include "transfer/batch.h"

static const char *service_name;        /* a test's transferk (or NULL)    */

void file_jobs_use_service(const char *name)
{
    service_name = name;
}

bool file_jobs_testing(void)
{
    return service_name != NULL;
}

/* ------------------------------------------------------------ the worker -- */

static bool cancel_asked(struct file_job *job)
{
    return __atomic_load_n(&job->cancel, __ATOMIC_ACQUIRE) != 0;
}

/* fileops' progress call while counting (check_room): say whether to go on. */
static bool count_progress(void *context, const struct op_report *r, const char *verb,
                           const char *current)
{
    (void)r;
    struct file_job *job = context;
    mutex_lock(&job->lock);
    strlcpy(job->progress.verb, verb, sizeof job->progress.verb);
    strlcpy(job->progress.current, path_name(current), sizeof job->progress.current);
    mutex_unlock(&job->lock);
    return !cancel_asked(job);
}

/*
 * Before a copy: is there room for it? The sources are counted first, so
 * a copy that can't fit is refused before it writes anything (`no_room`),
 * instead of failing at 90% with the disk full. A source that can't be
 * counted leaves the total unknown: transferk then pauses the job if the
 * disk fills, and the person can free room and go on.
 */
static void check_room(struct file_job *job)
{
    struct op_context ctx = { count_progress, job, 0 };
    struct fs_info fs;
    bool known = fs_info(job->dest, &fs) == 0 && fs.total_bytes > 0;
    uint64_t total = 0;
    for (size_t i = 0; i < job->count; i++) {
        struct tree_count one;
        int err = tree_count(job->paths[i], &one, &ctx);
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
    job->total_counted = true;
}

/* transferk's progress, for the job followed: to the status bar. */
static void batch_progress(void *arg, const struct tx_progress *p, uint64_t before_bytes,
                           uint32_t before_items)
{
    struct file_job *job = arg;
    const char *verb = p->state == TX_QUEUED ? "Waiting"      /* for its disk */
                     : job->kind == FILE_JOB_TRASH ? "Trashing"
                     : job->kind == FILE_JOB_RESTORE ? "Restoring"
                     : p->op == TJ_DELETE ? "Deleting" : p->op == TJ_MOVE ? "Moving" : "Copying";
    mutex_lock(&job->lock);
    strlcpy(job->progress.verb, verb, sizeof job->progress.verb);
    /* The item worked on, as transferk names it (batch_current, K930);
     * until it can be named, the job's title ("photos and 3 more"): what
     * the person picked, never a guess. */
    if (!job->progress.current_named)
        strlcpy(job->progress.current, p->title, sizeof job->progress.current);
    job->progress.files = before_items + p->items_done;
    job->progress.bytes = before_bytes + p->bytes_done;
    if (!job->total_counted)            /* a counted total (check_room) stays */
        job->progress.total = before_bytes + p->bytes_total;
    mutex_unlock(&job->lock);
}

/* The file or folder transferk works on now, by name (the batch library
 * looks it up, at most four times a second: docs/TRANSFERS.md 14c, as the
 * desktop's copy box): the status bar says "Copying report.pdf", not the
 * job's title (K930). "" - it can't be told - gives the title back. */
static void batch_current(void *arg, uint32_t item, const char *name)
{
    struct file_job *job = arg;
    (void)item;
    mutex_lock(&job->lock);
    job->progress.current_named = name[0] != '\0';
    if (name[0] != '\0') {
        strlcpy(job->progress.current, name, sizeof job->progress.current);
        /* A name from the disk, for one status line: no control
         * characters (a name with a line break). */
        for (char *c = job->progress.current; *c != '\0'; c++)
            if ((unsigned char)*c < 0x20 || *c == 0x7f)
                *c = '?';
    }
    mutex_unlock(&job->lock);
}

static bool batch_cancelled(void *arg)
{
    return cancel_asked(arg);
}

static void batch_note(void *arg, const char *what, const char *why)
{
    struct file_job *job = arg;
    char line[REPORT_LINE_MAX];
    snprintf(line, sizeof line, "%s: %s", what, why);
    report_note(&job->report, line);
}

/* Room for one more problem of Files' own, in the report. */
static void note(struct file_job *job, const char *what, const char *why)
{
    job->report.failures++;
    batch_note(job, what, why);
}

/* Run `items` (count of them) through transferk; the batch's results into
 * the job. Each item's own results are read by the caller. */
static void run_items(struct file_job *job, struct tc_client *c, struct tb_item *items,
                      size_t count)
{
    struct tb_batch b = { .items = items, .count = count, .on_progress = batch_progress,
                          .on_current = batch_current, .cancelled = batch_cancelled,
                          .note = batch_note, .arg = job };
    int err = tb_run(c, &b);
    if (err == -ENOMEM)
        note(job, "Files", "not enough memory to ask for the work");
    job->report.failures += b.failures;
    job->report.bytes += b.bytes;
    job->report.files += b.items_done;
    job->report.items += b.tops_done;
    job->report.renamed += b.renamed;
    job->waiting += b.waiting;
    if (b.paused && !job->paused) {
        job->paused = true;
        strlcpy(job->paused_why, b.paused_why, REPORT_LINE_MAX);
    }
    if (b.was_cancelled)
        job->report.cancelled = true;
    if (b.last_job != 0)
        job->tx_job = b.last_job;
}

static struct tb_item *new_items(struct file_job *job, size_t count)
{
    struct tb_item *items = calloc(count > 0 ? count : 1, sizeof *items);
    if (items == NULL)
        note(job, "Files", "not enough memory to ask for the work");
    return items;
}

/* Paste, drop, an Undo's move: Files' own checks, then the batch. */
static void run_transfer(struct file_job *job, struct tc_client *c)
{
    if (job->check_room && !job->move) {
        check_room(job);
        if (job->no_room || job->report.cancelled)
            return;
    }
    struct tb_item *items = new_items(job, job->count);
    uint32_t *index = calloc(job->count > 0 ? job->count : 1, sizeof *index);
    char (*picked)[TJ_NAME_MAX] = calloc(job->count > 0 ? job->count : 1, TJ_NAME_MAX);
    if (items == NULL || index == NULL || picked == NULL) {
        if (items != NULL)
            note(job, "Files", "not enough memory to ask for the work");
        goto out;
    }
    size_t n = 0;
    for (size_t i = 0; i < job->count; i++) {
        /* An undo of a move from several folders: each back into its own. */
        const char *dest = job->dests != NULL ? job->dests[i] : job->dest;
        char why[REPORT_LINE_MAX];
        const char *problem = paste_problem(job->paths[i], dest, job->move, why, sizeof why);
        if (problem != NULL) {
            if (job->refused < JOB_REFUSALS)
                strlcpy(job->refusals[job->refused], problem, REPORT_LINE_MAX);
            job->refused++;
            continue;
        }
        struct tb_item *it = &items[n];
        it->source = job->paths[i];
        it->dest = dest;
        it->op = job->move ? TJ_MOVE : TJ_COPY;
        it->flags = !job->move && job->verify_copies ? TJ_VERIFY : 0;   /* (moves always are) */
        /* An Undo: the old names. A copy into its own folder ("x - Copy")
         * or the person's "rename" setting: a free name picked now (a
         * folder too: "x (2)", never merged into the one there). Those
         * keep both if the name is taken meanwhile; the rest wait for
         * the person when their name is taken. */
        if (job->names != NULL) {
            it->name = job->names[i];
            it->conflict = TJ_KEEP_BOTH;
        } else if (tb_free_name(job->paths[i], dest, job->rename_clashes, picked[n])) {
            it->name = picked[n];
            it->conflict = TJ_KEEP_BOTH;
            if (strcmp(picked[n], path_name(job->paths[i])) != 0)
                job->report.renamed++;
        } else {
            it->conflict = job->rename_clashes ? TJ_KEEP_BOTH : TJ_ASK;
        }
        index[n++] = (uint32_t)i;
    }
    run_items(job, c, items, n);
    for (size_t k = 0; k < n; k++) {
        uint32_t i = index[k];
        job->done[i] = items[k].done;
        if (!items[k].done)
            continue;
        strlcpy(job->landed[i], items[k].landed, FILE_NAME_MAX);
        strlcpy(job->made[job->made_count++], items[k].landed, FILE_NAME_MAX);
    }
out:
    free(items);
    free(index);
    free(picked);
}

/* Delete for good (in the Trash: with its note), or Move to Trash. */
static void run_paths(struct file_job *job, struct tc_client *c, bool to_trash)
{
    struct tb_item *items = new_items(job, job->count);
    if (items == NULL)
        return;
    for (size_t i = 0; i < job->count; i++) {
        struct tb_item *it = &items[i];
        it->source = job->paths[i];
        if (to_trash) {
            it->op = TJ_MOVE;
            it->conflict = TJ_KEEP_BOTH;
            it->flags = TJ_TRASH;
            continue;
        }
        char parent[FILE_PATH_MAX];
        path_parent(job->paths[i], parent);
        it->op = TJ_DELETE;
        it->conflict = TJ_ASK;
        it->flags = job->trash_files[0] != '\0' && strcmp(parent, job->trash_files) == 0
                        ? TJ_TRASH : 0;
    }
    run_items(job, c, items, job->count);
    for (size_t i = 0; i < job->count; i++) {
        job->done[i] = items[i].done;
        if (items[i].done && job->landed != NULL)
            strlcpy(job->landed[i], items[i].landed, FILE_NAME_MAX);
    }
    free(items);
}

/* Restore: each item back where its note says it came from (transferk
 * makes the folder again if it is gone); a missing note is said and that
 * item left. */
static void run_restore(struct file_job *job, struct tc_client *c)
{
    size_t slots = job->count > 0 ? job->count : 1;
    struct tb_item *items = new_items(job, job->count);
    char (*origins)[FILE_PATH_MAX] = calloc(slots, FILE_PATH_MAX);
    char (*folders)[FILE_PATH_MAX] = calloc(slots, FILE_PATH_MAX);
    uint32_t *index = calloc(slots, sizeof *index);
    if (items == NULL || origins == NULL || folders == NULL || index == NULL) {
        if (items != NULL)
            note(job, "Files", "not enough memory to ask for the work");
        goto out;
    }
    size_t n = 0;
    for (size_t i = 0; i < job->count; i++) {
        const char *name = path_name(job->paths[i]);
        if (trash_origin(job->trash, name, origins[n]) < 0) {
            char line[REPORT_LINE_MAX];
            snprintf(line, sizeof line, "Nobody knows where %s came from (its note in the "
                     "Trash is missing): drag it out by hand - Cut, then Paste.", name);
            job->report.failures++;
            report_note(&job->report, line);
            continue;
        }
        path_parent(origins[n], folders[n]);
        items[n] = (struct tb_item){ .source = job->paths[i], .dest = folders[n],
                                     .name = path_name(origins[n]), .op = TJ_MOVE,
                                     .conflict = TJ_KEEP_BOTH, .flags = TJ_RESTORE };
        index[n++] = (uint32_t)i;
    }
    run_items(job, c, items, n);
    for (size_t k = 0; k < n; k++) {
        uint32_t i = index[k];
        job->done[i] = items[k].done;
        if (items[k].done && path_join(folders[k], items[k].landed, job->restored[i]) == 0)
            strlcpy(job->restored_to, job->restored[i], FILE_PATH_MAX);
    }
out:
    free(items);
    free(origins);
    free(folders);
    free(index);
}

/* Empty Trash: every item of its files folder, for good. */
static void run_empty(struct file_job *job, struct tc_client *c)
{
    char files[FILE_PATH_MAX];
    struct listing l;
    if (trash_files_folder(job->trash, files) < 0 || listing_load(&l, files) < 0) {
        note(job, "Empty Trash", "the Trash can't be read");
        return;
    }
    if (l.count == 0) {
        /* Nothing to empty. Stray notes (a crash half-way) are tidied by
         * transferk at the end of its next Empty or delete in the Trash:
         * a tidy here could remove the note of an item transferk is
         * moving in right now (the Trash has one writer, TR4 review). */
        listing_free(&l);
        return;
    }
    free(job->paths);
    job->paths = calloc(l.count, FILE_PATH_MAX);
    bool *done = calloc(l.count, sizeof *done);
    if (job->paths == NULL || done == NULL) {
        free(done);
        job->count = 0;
        listing_free(&l);
        note(job, "Files", "not enough memory to ask for the work");
        return;
    }
    free(job->done);
    job->done = done;
    job->count = 0;
    for (size_t i = 0; i < l.count; i++)
        if (path_join(files, item_name(&l, &l.items[i]), job->paths[job->count]) == 0)
            job->count++;
    listing_free(&l);
    strlcpy(job->trash_files, files, sizeof job->trash_files);
    run_paths(job, c, false);
}

int64_t file_job_run(struct file_job *job)
{
    if (cancel_asked(job)) {
        job->report.cancelled = true;
        return -ECANCELED;
    }
    struct tc_client c;
    int err = service_name != NULL ? tc_connect_name(&c, service_name) : tc_connect(&c);
    if (err < 0) {
        job->no_service = err;
        note(job, "Nothing was done", err == -EAGAIN
                 ? "the transfer service (transferk) is starting; try again in a moment"
                 : "the transfer service (transferk) can't be reached");
        return 0;
    }
    struct tx_reply r;
    err = tc_watch(&c, true, &r);
    if (err < 0)                        /* (the job's record is still read) */
        files_log("can't follow the progress: %s", error_name(err));
    switch (job->kind) {
    case FILE_JOB_TRANSFER:    run_transfer(job, &c); break;
    case FILE_JOB_DELETE:      run_paths(job, &c, false); break;
    case FILE_JOB_TRASH:       run_paths(job, &c, true); break;
    case FILE_JOB_RESTORE:     run_restore(job, &c); break;
    case FILE_JOB_EMPTY_TRASH: run_empty(job, &c); break;
    }
    tc_close(&c);
    if (cancel_asked(job))
        job->report.cancelled = true;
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
