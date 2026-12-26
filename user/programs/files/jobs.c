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
 *   - splits the work into transferk jobs, one per source folder (and per
 *     destination, for an Undo's move), TJ_SOURCES_MAX sources each, and
 *     runs them one after the other;
 *   - follows each one (its progress to the status bar, Esc cancels it)
 *     until it ends, waits for the person or pauses;
 *   - reads its top items (TX_FILTER_TOPS: each source's name where it
 *     went) into the results the window has always had (done, landed,
 *     made, restored), so Undo and the selection go on as before.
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
#include "transfer/client.h"

#define FOLLOW_STEP_MS  100             /* a look at the port, and at cancel */
#define RECORD_EVERY_MS 1000            /* the job's record, in case an     */
                                        /* event was lost (a full port)     */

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

/* One transferk job as Files follows it. */
struct follow {
    struct file_job *job;
    uint64_t id;                        /* 0 until transferk answered      */
    uint64_t bytes_before;              /* the earlier jobs' bytes          */
    unsigned items_before;
};

static const char *verb_of(const struct file_job *job, uint8_t op, uint8_t state)
{
    if (state == TX_QUEUED)
        return "Waiting";               /* for its disk: another job uses it */
    switch (job->kind) {
    case FILE_JOB_TRASH:   return "Trashing";
    case FILE_JOB_RESTORE: return "Restoring";
    default:               break;
    }
    return op == TJ_DELETE ? "Deleting" : op == TJ_MOVE ? "Moving" : "Copying";
}

/* transferk's progress, for the job followed: to the status bar. */
static void on_progress(void *arg, const struct tx_progress *p)
{
    struct follow *f = arg;
    if (f->id == 0 || p->job != f->id)
        return;
    struct file_job *job = f->job;
    mutex_lock(&job->lock);
    strlcpy(job->progress.verb, verb_of(job, p->op, p->state), sizeof job->progress.verb);
    strlcpy(job->progress.current, p->title, sizeof job->progress.current);
    job->progress.files = f->items_before + p->items_done;
    job->progress.bytes = f->bytes_before + p->bytes_done;
    /* A counted total (check_room) stays; else transferk's own. */
    if (!job->total_counted)
        job->progress.total = f->bytes_before + p->bytes_total;
    mutex_unlock(&job->lock);
}

/* Has the job ended, or does it wait for the person (Transfers)? */
static bool settled(uint8_t state)
{
    return state == TX_WAITING || state == TX_FINISHED || state == TX_CANCELLED ||
           state == TX_FAILED || state == TX_PAUSED;
}

/* The job's whole record (TX_LIST). -ENOENT: it was forgotten. */
static int job_record(struct tc_client *c, uint64_t id, struct tx_job_record *out)
{
    struct tx_job_record *all = NULL;
    uint32_t count = 0;
    struct tx_reply r;
    int err = tc_list(c, &all, &count, &r);
    if (err < 0)
        return err;
    err = -ENOENT;
    for (uint32_t i = 0; i < count; i++)
        if (all[i].job == id) {
            *out = all[i];
            err = 0;
            break;
        }
    free(all);
    return err;
}

/* Follow job f->id until it settles (Esc: TX_CANCEL once); its record. */
static int follow_job(struct tc_client *c, struct follow *f, struct tx_job_record *out)
{
    bool cancel_sent = false;
    uint64_t next_look = 0;
    for (;;) {
        if (!cancel_sent && cancel_asked(f->job)) {
            struct tx_reply r;
            (void)tc_control(c, TX_CANCEL, f->id, &r);  /* (ended meanwhile: fine) */
            cancel_sent = true;
            next_look = 0;
        }
        int err = tc_wait(c, FOLLOW_STEP_MS);
        if (err < 0 && err != -ETIMEDOUT)
            return err;                 /* transferk has gone */
        uint64_t now = uptime_ms();
        if (now < next_look)
            continue;
        next_look = now + RECORD_EVERY_MS;
        err = job_record(c, f->id, out);
        if (err < 0)
            return err;
        if (settled(out->state))
            return 0;
    }
}

/* Room for the job's refusal or problem, in the report. */
static void note(struct file_job *job, const char *what, const char *text)
{
    char line[REPORT_LINE_MAX];
    snprintf(line, sizeof line, "%s: %s", what, text);
    job->report.failures++;
    report_note(&job->report, line);
}

/*
 * One transferk job over job->paths[idx[0..n-1]] (one folder's), and its
 * results into the Files job. `names`: each one's name at the
 * destination (NULL: their own). false: Files should stop (transferk has
 * gone, or Esc).
 */
static bool run_one(struct file_job *job, struct tc_client *c, uint8_t op, uint8_t conflict,
                    uint32_t flags, const char *dest, const uint32_t *idx, uint32_t n,
                    const char *const *names)
{
    const char **sources = calloc(n, sizeof *sources);
    if (sources == NULL) {
        note(job, "Files", "not enough memory to ask for the work");
        return false;
    }
    for (uint32_t k = 0; k < n; k++)
        sources[k] = job->paths[idx[k]];
    struct follow f = { .job = job, .bytes_before = job->report.bytes,
                        .items_before = job->report.files };
    c->on_progress = on_progress;
    c->progress_arg = &f;
    struct tx_reply r;
    memset(&r, 0, sizeof r);
    int err = tc_job_new_named(c, op, conflict, flags, dest, sources, names, n, &f.id, &r);
    free(sources);
    if (err < 0) {
        note(job, "Transfers refused it", r.text[0] != '\0' ? r.text : error_name(err));
        return err != -ECONNRESET && err != -EPIPE && err != -ETIMEDOUT;
    }
    job->tx_job = f.id;
    struct tx_job_record rec;
    err = follow_job(c, &f, &rec);
    c->on_progress = NULL;
    if (err < 0) {
        note(job, "Transfers stopped answering", error_name(err));
        return false;
    }
    job->report.bytes += rec.bytes_done;
    job->report.files += rec.items_done;
    job->waiting += rec.items_aside;
    if (rec.state == TX_CANCELLED)
        job->report.cancelled = true;
    if (rec.state == TX_FAILED)
        note(job, "The job failed", rec.text[0] != '\0' ? rec.text : "(no reason given)");
    if (rec.state == TX_PAUSED) {
        job->paused = true;
        strlcpy(job->paused_why, rec.text[0] != '\0' ? rec.text : "paused", REPORT_LINE_MAX);
    }

    /* Its top items: where each source went. */
    uint32_t from = 0;
    do {
        struct tx_files_head head;
        struct tx_file_record *recs = NULL;
        uint32_t next = 0;
        err = tc_files(c, f.id, from, TX_FILTER_TOPS, &head, &recs, &next, &r);
        if (err < 0) {
            note(job, "Can't read what the job did", r.text[0] != '\0' ? r.text
                                                                       : error_name(err));
            break;
        }
        for (uint32_t k = 0; k < head.count; k++) {
            const struct tx_file_record *t = &recs[k];
            if (t->top >= n)
                continue;               /* (not ours: never from transferk) */
            uint32_t i = idx[t->top];
            char name[FILE_NAME_MAX];
            strlcpy(name, t->name, sizeof name);    /* (a hostile one is cut) */
            bool done = t->state == TJ_DONE && !(t->done & TJ_DONE_SKIPPED);
            job->done[i] = done;
            if (!done)
                continue;
            job->report.items++;
            /* A new name: not the one it had (an Undo: not its old one). */
            const char *had = job->names != NULL ? job->names[i] : path_name(job->paths[i]);
            if (job->kind == FILE_JOB_TRANSFER && strcmp(name, had) != 0)
                job->report.renamed++;
            if (job->landed != NULL)
                strlcpy(job->landed[i], name, FILE_NAME_MAX);
            if (job->made != NULL)
                strlcpy(job->made[job->made_count++], name, FILE_NAME_MAX);
            if (job->restored != NULL && path_join(dest, name, job->restored[i]) == 0)
                strlcpy(job->restored_to, job->restored[i], FILE_PATH_MAX);
        }
        free(recs);
        from = next;
    } while (from != 0);
    return !job->report.cancelled;
}

/* ------------------------------------------------- splitting the work -- */

/* One source, by the folder it is in (and where it goes). */
struct entry {
    const char *folder;                 /* its folder: a prefix of `path`  */
    uint32_t    folder_length;
    uint32_t    index;                  /* into job->paths                 */
    const char *dest;                   /* where it goes ("" none)         */
};

static int entry_order(const struct entry *x, const struct entry *y)
{
    uint32_t n = x->folder_length < y->folder_length ? x->folder_length : y->folder_length;
    int c = memcmp(x->folder, y->folder, n);
    if (c == 0 && x->folder_length != y->folder_length)
        c = x->folder_length < y->folder_length ? -1 : 1;
    if (c == 0)
        c = strcmp(x->dest, y->dest);
    if (c == 0)
        c = x->index < y->index ? -1 : x->index > y->index;    /* the order picked */
    return c;
}

/* Heap sort by entry_order: O(n log n), no extra memory, whatever the
 * order picked (as listing.c sorts a folder). */
static void sift(struct entry *e, size_t at, size_t n)
{
    for (;;) {
        size_t big = at, l = 2 * at + 1, r = l + 1;
        if (l < n && entry_order(&e[l], &e[big]) > 0)
            big = l;
        if (r < n && entry_order(&e[r], &e[big]) > 0)
            big = r;
        if (big == at)
            return;
        struct entry t = e[at];
        e[at] = e[big];
        e[big] = t;
        at = big;
    }
}

static void sort_entries(struct entry *e, size_t n)
{
    if (n < 2)
        return;
    for (size_t i = n / 2; i-- > 0;)
        sift(e, i, n);
    for (size_t end = n - 1; end > 0; end--) {
        struct entry t = e[0];
        e[0] = e[end];
        e[end] = t;
        sift(e, 0, end);
    }
}

static bool same_group(const struct entry *x, const struct entry *y)
{
    return x->folder_length == y->folder_length &&
           memcmp(x->folder, y->folder, x->folder_length) == 0 && strcmp(x->dest, y->dest) == 0;
}

/* An entry for `path` ("/a/b" -> folder "/a"; "/b" -> folder "/"). */
static struct entry entry_of(const char *path, uint32_t index, const char *dest)
{
    const char *slash = strrchr(path, '/');
    uint32_t length = slash == NULL ? 0 : slash == path ? 1 : (uint32_t)(slash - path);
    return (struct entry){ path, length, index, dest != NULL ? dest : "" };
}

/* What run_groups asks of each group. */
struct group_rule {
    uint8_t  op, conflict;
    uint32_t flags;
    bool     dest_is_folder;            /* restore: dest = the group's folder */
};

/*
 * The entries sorted into groups (one folder, one destination), each run
 * as transferk jobs of at most TJ_SOURCES_MAX sources. `rule_of` decides
 * each group's op and rule; `name_of` (may be NULL) each source's name.
 */
typedef void (*rule_fn)(struct file_job *job, const struct entry *first, struct group_rule *r);
typedef const char *(*name_fn)(struct file_job *job, uint32_t index, const struct entry *e,
                               char *buffer);

static void run_groups(struct file_job *job, struct tc_client *c, struct entry *e, size_t n,
                       rule_fn rule_of, name_fn name_of)
{
    if (n == 0)
        return;
    sort_entries(e, n);
    uint32_t *idx = calloc(TJ_SOURCES_MAX, sizeof *idx);
    const char **names = calloc(TJ_SOURCES_MAX, sizeof *names);
    char (*name_buf)[FILE_NAME_MAX] = name_of != NULL ? calloc(TJ_SOURCES_MAX, FILE_NAME_MAX)
                                                     : NULL;
    if (idx == NULL || names == NULL || (name_of != NULL && name_buf == NULL)) {
        note(job, "Files", "not enough memory to ask for the work");
        goto out;
    }
    for (size_t at = 0; at < n && !cancel_asked(job);) {
        size_t end = at + 1;
        while (end < n && end - at < TJ_SOURCES_MAX && same_group(&e[at], &e[end]))
            end++;
        struct group_rule rule = { 0 };
        rule_of(job, &e[at], &rule);
        char dest[FILE_PATH_MAX];
        if (rule.dest_is_folder) {
            uint32_t len = e[at].folder_length < sizeof dest ? e[at].folder_length : 0;
            memcpy(dest, e[at].folder, len);
            dest[len] = '\0';
        } else {
            strlcpy(dest, e[at].dest, sizeof dest);
        }
        bool named = false;
        for (size_t k = at; k < end; k++) {
            idx[k - at] = e[k].index;
            names[k - at] = "";
            if (name_of != NULL) {
                const char *name = name_of(job, e[k].index, &e[k], name_buf[k - at]);
                if (name != NULL) {
                    names[k - at] = name;
                    named = true;
                }
            }
        }
        if (!run_one(job, c, rule.op, rule.conflict, rule.flags, dest, idx, (uint32_t)(end - at),
                     named || (rule.flags & TJ_RESTORE) ? names : NULL))
            break;
        at = end;
    }
out:
    free(idx);
    free(names);
    free(name_buf);
}

/* ------------------------------------------------------------ the kinds -- */

static void transfer_rule(struct file_job *job, const struct entry *first, struct group_rule *r)
{
    r->op = job->move ? TJ_MOVE : TJ_COPY;
    /* An Undo, a copy into its own folder ("x - Copy"), or the person's
     * "rename" setting: a new name at once. Else the clashes wait. */
    bool own_folder = strlen(first->dest) == first->folder_length &&
                      memcmp(first->dest, first->folder, first->folder_length) == 0;
    r->conflict = job->names != NULL || own_folder || job->rename_clashes ? TJ_KEEP_BOTH
                                                                         : TJ_ASK;
}

static const char *transfer_name(struct file_job *job, uint32_t i, const struct entry *e,
                                 char *buffer)
{
    if (job->names != NULL)
        return job->names[i];           /* an Undo: the old names */
    bool own_folder = strlen(e->dest) == e->folder_length &&
                      memcmp(e->dest, e->folder, e->folder_length) == 0;
    if (!own_folder && !job->rename_clashes)
        return NULL;                    /* its own name; a clash waits */
    /* Into its own folder: "x - Copy", "x - Copy (2)" ...; with "rename"
     * a taken name is "x (2)", "x (3)" ... - a folder too, never merged
     * into the one there. Picked here; transferk's "keep both" covers a
     * name taken meanwhile. */
    struct file_info info;
    bool is_folder = file_stat(job->paths[i], &info) == 0 && info.type == FILE_TYPE_DIR;
    char target[FILE_PATH_MAX];
    if (free_destination(e->dest, path_name(job->paths[i]), is_folder, own_folder, target) < 0)
        return NULL;                    /* (keep both still gives a new name) */
    strlcpy(buffer, path_name(target), FILE_NAME_MAX);
    return buffer;
}

static void run_transfer(struct file_job *job, struct tc_client *c)
{
    if (job->check_room && !job->move) {
        check_room(job);
        if (job->no_room || job->report.cancelled)
            return;
    }
    struct entry *e = calloc(job->count > 0 ? job->count : 1, sizeof *e);
    if (e == NULL) {
        note(job, "Files", "not enough memory to ask for the work");
        return;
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
        e[n++] = entry_of(job->paths[i], (uint32_t)i, dest);
    }
    run_groups(job, c, e, n, transfer_rule, transfer_name);
    free(e);
}

static void delete_rule(struct file_job *job, const struct entry *first, struct group_rule *r)
{
    r->op = TJ_DELETE;
    r->conflict = TJ_ASK;
    /* In the Trash: for good, its notes too (transferk tidies them). */
    bool in_trash = job->trash_files[0] != '\0' &&
                    strlen(job->trash_files) == first->folder_length &&
                    memcmp(job->trash_files, first->folder, first->folder_length) == 0;
    r->flags = in_trash ? TJ_TRASH : 0;
}

static void trash_rule(struct file_job *job, const struct entry *first, struct group_rule *r)
{
    (void)job;
    (void)first;
    r->op = TJ_MOVE;
    r->conflict = TJ_KEEP_BOTH;
    r->flags = TJ_TRASH;
}

static void run_paths(struct file_job *job, struct tc_client *c, rule_fn rule)
{
    struct entry *e = calloc(job->count > 0 ? job->count : 1, sizeof *e);
    if (e == NULL) {
        note(job, "Files", "not enough memory to ask for the work");
        return;
    }
    for (size_t i = 0; i < job->count; i++)
        e[i] = entry_of(job->paths[i], (uint32_t)i, NULL);
    run_groups(job, c, e, job->count, rule, NULL);
    free(e);
}

/* Restore: each item back where its note says it came from, grouped by
 * that folder; a missing note is said and that item left. */
static char (*restore_origins)[FILE_PATH_MAX];  /* (the worker's, this job's) */

static void restore_rule(struct file_job *job, const struct entry *first, struct group_rule *r)
{
    (void)job;
    (void)first;
    r->op = TJ_MOVE;
    r->conflict = TJ_KEEP_BOTH;
    r->flags = TJ_RESTORE;
    r->dest_is_folder = true;
}

static const char *restore_name(struct file_job *job, uint32_t i, const struct entry *e,
                                char *buffer)
{
    (void)job;
    (void)e;
    strlcpy(buffer, path_name(restore_origins[i]), FILE_NAME_MAX);
    return buffer;
}

static void run_restore(struct file_job *job, struct tc_client *c)
{
    size_t slots = job->count > 0 ? job->count : 1;
    struct entry *e = calloc(slots, sizeof *e);
    restore_origins = calloc(slots, FILE_PATH_MAX);
    if (e == NULL || restore_origins == NULL) {
        note(job, "Files", "not enough memory to ask for the work");
        goto out;
    }
    size_t n = 0;
    for (size_t i = 0; i < job->count; i++) {
        const char *name = path_name(job->paths[i]);
        if (trash_origin(job->trash, name, restore_origins[i]) < 0) {
            char line[REPORT_LINE_MAX];
            snprintf(line, sizeof line, "Nobody knows where %s came from (its note in the "
                     "Trash is missing): drag it out by hand - Cut, then Paste.", name);
            job->report.failures++;
            report_note(&job->report, line);
            continue;
        }
        /* The group's folder is the origin's: the entry is about it. */
        e[n++] = entry_of(restore_origins[i], (uint32_t)i, NULL);
    }
    run_groups(job, c, e, n, restore_rule, restore_name);
out:
    free(e);
    free(restore_origins);
    restore_origins = NULL;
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
        listing_free(&l);
        trash_tidy(job->trash);         /* notes left by a crash */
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
    run_paths(job, c, delete_rule);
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
    case FILE_JOB_DELETE:      run_paths(job, &c, delete_rule); break;
    case FILE_JOB_TRASH:       run_paths(job, &c, trash_rule); break;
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
