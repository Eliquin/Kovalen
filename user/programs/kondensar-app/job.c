/*
 * job.c - Kondensar's work on a thread of its own, so the window never
 * freezes: opening (a tar.gz is unpacked to read its list), the dry run,
 * extracting, testing, creating.
 *
 * The library calls back on the worker thread (kondensar.h, THREADS):
 *   progress      copied into the job under its lock; one byte into the
 *                 window's pipe (once, until the window has looked) wakes
 *                 the event loop to redraw the bar. Returns false once the
 *                 window said Cancel.
 *   report        each line goes into the job's summary.
 *   ask_existing  the question is put in the job, the window woken, and
 *                 the worker waits until the window answers (or cancels).
 * The archive belongs to the worker while a job runs: the window only
 * reads the tree it built before, never the archive.
 */
#include "kzapp.h"

#define WORKER_STACK (1024u * 1024)

/* Wake the window: one byte, unless one is already waiting. Lock held. */
static void wake(struct job *j)
{
    cond_broadcast(&j->changed);
    if (j->wake >= 0 && !j->woken) {
        j->woken = true;
        file_write(j->wake, "k", 1);
    }
}

static bool on_progress(const struct kz_progress *p, void *user)
{
    struct job *j = user;
    mutex_lock(&j->lock);
    j->progress = *p;
    strlcpy(j->current, p->current != NULL ? p->current : "", sizeof j->current);
    j->progress.current = NULL;         /* the copy above is what is read */
    bool go_on = !j->cancel;
    wake(j);
    mutex_unlock(&j->lock);
    return go_on;
}

static void on_report(enum kz_severity severity, const char *name, int status,
                      const char *message, void *user)
{
    struct job *j = user;
    mutex_lock(&j->lock);
    summary_report(&j->summary, severity, name, status, message);
    mutex_unlock(&j->lock);
}

static enum kz_answer on_ask(const char *path, const struct kz_entry *entry, void *user)
{
    (void)entry;
    struct job *j = user;
    mutex_lock(&j->lock);
    strlcpy(j->ask_path, path, sizeof j->ask_path);
    j->answer = -1;
    j->asking = true;
    wake(j);
    while (j->answer < 0 && !j->cancel)
        cond_wait(&j->changed, &j->lock);
    enum kz_answer answer = j->cancel ? KZ_ANSWER_CANCEL : (enum kz_answer)j->answer;
    j->asking = false;
    j->answer = -1;
    mutex_unlock(&j->lock);
    return answer;
}

static struct kz_callbacks callbacks_for(struct job *j)
{
    struct kz_callbacks c = { on_progress, on_report, on_ask, j };
    return c;
}

static bool exists_beside(const char *path, void *unused)
{
    return path_exists(path, unused);
}

/* The archive's entries as an array of pointers (free it). */
static const struct kz_entry **entry_list(kz_archive *a, size_t *count)
{
    *count = kz_entry_count(a);
    const struct kz_entry **list = malloc((*count ? *count : 1) * sizeof *list);
    if (list != NULL)
        for (size_t i = 0; i < *count; i++)
            list[i] = kz_entry_at(a, i);
    return list;
}

static int run(void *argument)
{
    struct job *j = argument;
    struct kz_result *r = &j->result;
    int st = KZ_ERR_ARGUMENT;
    switch (j->kind) {
    case JOB_OPEN: {
        struct kz_open_options o;
        kz_open_options_default(&o);
        o.callbacks = callbacks_for(j);
        st = kz_open(j->path, &o, &j->opened, r);
        break;
    }
    case JOB_DRY_RUN:
    case JOB_EXTRACT: {
        struct kz_extract_options o;
        kz_extract_options_default(&o);
        o.callbacks = callbacks_for(j);
        o.existing = j->existing;
        o.dry_run = j->kind == JOB_DRY_RUN;
        /* The dry run lists every problem (and goes on past them); the
         * real run leaves them out only once the person saw them. */
        o.skip_problems = o.dry_run || j->skip_problems;
        st = kz_extract(j->archive, j->target, j->indices, j->indices ? j->count : 0, &o, r);
        if (j->kind == JOB_DRY_RUN && (st == KZ_OK || st == KZ_SKIPPED)) {
            size_t n;
            const struct kz_entry **list = entry_list(j->archive, &n);
            mutex_lock(&j->lock);
            if (list != NULL)
                summary_count(&j->summary, list, n, j->indices, j->count, j->target,
                              exists_beside, NULL);
            mutex_unlock(&j->lock);
            free(list);
        }
        break;
    }
    case JOB_TEST: {
        struct kz_limits limits;
        kz_limits_default(&limits);
        struct kz_callbacks c = callbacks_for(j);
        st = kz_test(j->archive, j->indices, j->indices ? j->count : 0, &limits, &c, r);
        break;
    }
    case JOB_CREATE: {
        struct kz_create_options o;
        kz_create_options_default(&o);
        o.callbacks = callbacks_for(j);
        o.format = j->format;
        o.level = j->level;
        o.replace = j->replace;
        const char **sources = malloc((j->source_count ? j->source_count : 1) * sizeof *sources);
        if (sources == NULL) {
            st = KZ_ERR_NO_MEMORY;
            r->status = st;
            strlcpy(r->message, "out of memory", sizeof r->message);
            break;
        }
        for (size_t i = 0; i < j->source_count; i++)
            sources[i] = j->sources[i];
        st = kz_create(j->path, sources, j->source_count, &o, r);
        free(sources);
        break;
    }
    }
    mutex_lock(&j->lock);
    j->status = st;
    j->done = true;
    wake(j);
    mutex_unlock(&j->lock);
    return 0;
}

struct job *job_new(enum job_kind kind)
{
    struct job *j = calloc(1, sizeof *j);
    if (j == NULL)
        return NULL;
    j->kind = kind;
    j->existing = KZ_EXISTING_ASK;
    j->level = 6;
    j->wake = -1;
    j->answer = -1;
    summary_init(&j->summary);
    return j;
}

int (*job_thread_create)(thread_t *thread, int (*fn)(void *), void *arg,
                         size_t stack_size) = thread_create_sized;

int job_start(struct job *j)
{
    int err = job_thread_create(&j->thread, run, j, WORKER_STACK);
    if (err == 0) {
        j->threaded = true;
        return 0;
    }
    /* No thread to be had: the job fails, nothing done (audit 18 L4,
     * K1876). Running it here, on the window's thread, hung the window
     * for good at the first "already there" question: the answer comes
     * from the window, which was blocked inside the job waiting for it,
     * and Cancel could never be pressed. */
    return err < 0 ? err : -EAGAIN;
}

bool job_done(struct job *j)
{
    mutex_lock(&j->lock);
    bool done = j->done;
    mutex_unlock(&j->lock);
    return done;
}

void job_wait(struct job *j, uint64_t timeout_ms)
{
    mutex_lock(&j->lock);
    if (!j->done && !j->asking)
        cond_wait_timeout(&j->changed, &j->lock, timeout_ms);
    mutex_unlock(&j->lock);
}

void job_snapshot(struct job *j, struct job_view *out)
{
    mutex_lock(&j->lock);
    out->progress = j->progress;
    out->progress.current = NULL;
    strlcpy(out->current, j->current, sizeof out->current);
    /* Answered but the worker not yet back: no longer a question. */
    out->asking = j->asking && j->answer < 0 && !j->cancel;
    strlcpy(out->ask_path, j->ask_path, sizeof out->ask_path);
    out->done = j->done;
    out->cancel = j->cancel;
    j->woken = false;                   /* the window has looked */
    mutex_unlock(&j->lock);
}

void job_cancel(struct job *j)
{
    mutex_lock(&j->lock);
    j->cancel = true;
    cond_broadcast(&j->changed);
    mutex_unlock(&j->lock);
}

void job_answer(struct job *j, enum kz_answer answer)
{
    mutex_lock(&j->lock);
    if (j->asking) {
        j->answer = (int)answer;
        cond_broadcast(&j->changed);
    }
    mutex_unlock(&j->lock);
}

void job_finish(struct job *j)
{
    if (j->threaded) {
        thread_join(j->thread, NULL);
        j->threaded = false;
    }
}

void job_free(struct job *j)
{
    if (j == NULL)
        return;
    job_finish(j);
    free(j->indices);
    free(j->sources);
    summary_free(&j->summary);
    free(j);
}

unsigned progress_percent(const struct kz_progress *p)
{
    if (p->total_bytes > 0)
        return p->done_bytes >= p->total_bytes ? 100
               : (unsigned)(p->done_bytes * 100 / p->total_bytes);
    if (p->total_entries > 0)
        return p->done_entries >= p->total_entries ? 100
               : (unsigned)(p->done_entries * 100 / p->total_entries);
    return 0;
}

const char *phase_text(enum kz_phase phase)
{
    switch (phase) {
    case KZ_PHASE_OPEN:    return "Reading the list";
    case KZ_PHASE_CHECK:   return "Checking";
    case KZ_PHASE_EXTRACT: return "Extracting";
    case KZ_PHASE_TEST:    return "Testing";
    case KZ_PHASE_CREATE:  return "Compressing";
    case KZ_PHASE_VERIFY:  return "Testing the new archive";
    default:               return "Working";
    }
}
