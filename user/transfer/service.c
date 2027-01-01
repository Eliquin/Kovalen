/*
 * service.c - transferk's queue, jobs and requests (service.h says what
 * and why; protocol.h is the contract with programs).
 *
 * A JOB'S LIFE
 *   QUEUED     made, or resumed after a restart, or decided on; starts
 *              when no running job shares one of its disks.
 *   RUNNING    its thread runs te_open (the first time) and te_run.
 *   PAUSED     the person paused it (kept across restarts: mark_paused),
 *              or it paused itself (a full disk, a gone disk, the
 *              breaker: pause_error and text say why). Resume queues it.
 *   WAITING    everything else is done; files wait for decisions. A
 *              decision queues it again.
 *   FINISHED, CANCELLED, FAILED   ended; kept in the list (its journal
 *              too) until forgotten, the oldest first when the list is
 *              full.
 *
 * LOCKING. One lock (os->lock) guards, for every job: `running`,
 * `worker_done`, `result`, the progress snapshot, the mirror of waiting
 * files and the inbox of decisions. A job's tj_job and te_engine belong
 * to its thread while `running`, to the main thread otherwise; the main
 * thread sets `running` before it starts the thread and clears it only
 * after joining it. Callbacks from the job (on_change, on_progress,
 * at_pass) run in whichever thread owns the job and take the lock
 * themselves, so the owner never holds it while calling the journal.
 */
#ifdef TRANSFER_HOST
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "transfer/service.h"
#include "transfer/policy.h"
#include "transfer/undo.h"

#define ENDED_KEPT      32              /* ended jobs kept in the list      */
#define INBOX_SLACK     256             /* decisions queued beyond the files
                                         * waiting, before a pass takes them */
#define TICK_MS         (1000u / TX_PROGRESS_HZ)
/* A job that paused itself because its disk was gone or full is looked at
 * this often, and queued again once the disk is back or has more room
 * (audit 16, r3 M4: "the job goes on" had been promised, never done). */
#define AUTO_RESUME_MS  3000u

/* The inbox: the person's choices for the job's thread to take at its
 * next pass or item. action 0: a decision for a waiting file; else an
 * enum tx_file_action (SKIP, LAST, UNDO). */
struct decision {
    uint32_t item;
    uint8_t  decision;
    uint8_t  action;
};

/* The mirror of one item for TX_FILES (TR3): what the window lists. */
struct ts_file {
    uint64_t size;
    uint32_t parent;
    uint32_t name;                      /* offset in the job's `names`     */
    uint8_t  state, kind, done, reason;
    int16_t  error;
    uint8_t  later;                     /* sent to the end (main thread)   */
    uint8_t  seen_kind;                 /* set aside: what is there (K815) */
    uint8_t  seen;                      /* filled in                       */
    uint32_t top;                       /* its source                      */
    uint32_t dest;                      /* a top item's name at the
                                         * destination, if not `name`
                                         * (UINT32_MAX)                     */
};

struct ts_job {
    struct ts_service *svc;
    uint64_t id;
    struct tj_job job;
    bool     job_live;                  /* `job` holds a job (not freed)   */
    struct te_engine e;
    bool     opened;                    /* te_open succeeded               */
    const struct te_fs *fs;
    void    *fs_owner;
    /* State, kept by the main thread. */
    uint8_t  state;                     /* enum tx_state                   */
    bool     cancel_wanted;             /* under the lock: the worker reads it */
    bool     pause_wanted;              /* under the lock: asked while te_open
                                         * ran (it clears the engine's flag) */
    int32_t  pause_error;
    char     text[TX_TEXT_MAX];
    uint32_t kept, warnings, specials;
    uint32_t left;                      /* an ended undo: items left (TR5)  */
    /* The thread. `running` and `worker_done` under the lock. */
    void    *thread;
    bool     running, worker_done;
    enum te_result result;
    int      open_error;                /* te_open failed (negative)       */
    /* Under the lock: progress, its generation, the rate. */
    struct te_progress prog;
    uint64_t gen, sent_gen;
    uint8_t  sent_state;                /* main thread: the state last told */
    uint64_t rate, rate_bytes, rate_ms;
    /* Under the lock: the waiting files, and where each item's is. */
    struct tx_item_record *aside;
    uint32_t aside_count, aside_cap;
    uint32_t *slot_of;
    uint32_t slot_cap;
    bool     mirror_lost;               /* out of memory: rebuilt when stopped */
    struct decision *inbox;
    uint32_t inbox_count, inbox_cap;
    /* Under the lock: every item, for TX_FILES (TR3), its names, and how
     * many pass each filter. */
    struct ts_file *files;
    uint32_t files_count, files_cap, files_seen, files_left, files_aside;
    char    *names;
    uint32_t names_used, names_cap;
    /* The top items as the job ended (TX_FILTER_TOPS after the end: the
     * mirror is gone then). Main thread; `tops_lost`: out of memory. */
    struct ts_file *tops;
    uint32_t *top_ids;
    uint32_t tops_count;
    char    *top_names;
    bool     tops_lost;
    bool     engine_ready;              /* under the lock: te_open done, the
                                         * engine may be asked (te_request_*) */
    bool     listed;                    /* under the lock: the walk is done,
                                         * so item ids last (TX_FILE_ACT)   */
    /* Copies that never change. */
    uint8_t  op, conflict;
    uint32_t flags;
    uint32_t agent;
    bool     asked;                     /* an agent's, never allowed: no
                                         * journal, nothing done (TR6)    */
    bool     reloaded;                  /* an agent's, read back after a
                                         * restart: no agent's any more  */
    /* K1452: what an agent may see of it - the verdict for agent
     * `sight_agent` under the grants whose fingerprint is `sight_print`
     * (main thread; agent_sees). The paths never change, so a verdict
     * lasts until the agent's grants do. */
    uint32_t sight_agent;
    uint64_t sight_print;
    bool     sight_ok;
    bool     person_paused;             /* paused by the person, or held
                                         * with its agent: an agent may
                                         * not resume it                  */
    uint64_t paused_free;               /* paused for a full disk: the free
                                         * bytes then (UINT64_MAX: unknown,
                                         * no going on by itself)          */
    char     dest[TJ_PATH_MAX];
    char   (*sources)[TJ_PATH_MAX];
    uint32_t source_count;
    char     title[TX_NAME_MAX];
    char     devices[TS_DEVICES_MAX][TS_DEVICE_MAX];
    uint32_t device_count;
    /* Its history (TR5), main thread: the job an undo undoes, the undo
     * made for an ended job (an undo's: its put-back, made), and a
     * cancel-and-remove whose undo follows when it has stopped. */
    uint64_t undoes, undone_by;
    bool     remove_after;
};

static void lock(struct ts_service *s)   { s->os->lock(s->os->ctx); }
static void unlock(struct ts_service *s) { s->os->unlock(s->os->ctx); }

static void copy_text(char *out, size_t size, const char *in)
{
    size_t n = strlen(in);
    if (n >= size)
        n = size - 1;
    memcpy(out, in, n);
    out[n] = '\0';
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != NULL && slash[1] != '\0' ? slash + 1 : path;
}

static bool at_or_below(const char *path, const char *top)
{
    size_t n = strlen(top);
    if (strcmp(top, "/") == 0)
        return true;
    return strncmp(path, top, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

static bool ended(const struct ts_job *job)
{
    return job->state == TX_FINISHED || job->state == TX_CANCELLED || job->state == TX_FAILED;
}

/* ------------------------------------------------------------ mirror -- */

static void mirror_clear_locked(struct ts_job *job)
{
    job->aside_count = 0;
    for (uint32_t i = 0; i < job->slot_cap; i++)
        job->slot_of[i] = UINT32_MAX;
    job->files_count = job->files_seen = job->files_left = job->files_aside = 0;
    job->names_used = 0;
}

/* Which filters a file passes (TX_FILTER_LEFT, _ASIDE). */
static bool file_left(const struct ts_file *f)
{
    return f->seen && f->state == TJ_WAITING;
}

static bool file_aside(const struct ts_file *f)
{
    return f->seen && (f->state == TJ_ASIDE ||
                       (f->state == TJ_DONE && f->done == (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU)));
}

/* Under the lock: `text` into the mirror's names; *at its offset. */
static bool names_add_locked(struct ts_job *job, const char *text, uint32_t *at)
{
    size_t n = strlen(text) + 1;
    if (job->names_used + n > job->names_cap) {
        size_t want = job->names_cap ? job->names_cap : 4096;
        while (job->names_used + n > want)
            want *= 2;
        if (want > UINT32_MAX)
            return false;
        char *bigger = realloc(job->names, want);
        if (bigger == NULL)
            return false;
        job->names = bigger;
        job->names_cap = (uint32_t)want;
    }
    memcpy(job->names + job->names_used, text, n);
    *at = job->names_used;
    job->names_used += (uint32_t)n;
    return true;
}

/* Under the lock: item `id` of the files mirror as `now` (its name from
 * `name` the first time; `dest`, a top item's name at the destination,
 * or NULL). False: out of memory (the mirror is lost). */
static bool files_put_locked(struct ts_job *job, uint32_t id, const struct ts_file *now,
                             const char *name, const char *dest)
{
    if (id >= job->files_cap) {
        uint32_t want = job->files_cap ? job->files_cap : 256;
        while (want <= id)
            want = want > UINT32_MAX / 2 ? id + 1 : want * 2;
        struct ts_file *bigger = realloc(job->files, (size_t)want * sizeof *bigger);
        if (bigger == NULL)
            return false;
        job->files = bigger;
        job->files_cap = want;
    }
    while (job->files_count <= id)
        memset(&job->files[job->files_count++], 0, sizeof job->files[0]);
    struct ts_file *f = &job->files[id];
    /* A top item's name at the destination: a new one (a name kept
     * twice, "x (2)") is added; the same one again isn't. */
    uint32_t dest_at = UINT32_MAX;
    if (f->seen && f->dest != UINT32_MAX)
        dest_at = f->dest;
    if (dest != NULL) {
        const char *was = f->seen ? job->names + (dest_at != UINT32_MAX ? dest_at : f->name)
                                  : name;
        if (strcmp(was, dest) != 0 && !names_add_locked(job, dest, &dest_at))
            return false;
    }
    if (!f->seen) {
        uint32_t at;
        if (!names_add_locked(job, name, &at))
            return false;
        struct ts_file fresh = *now;
        fresh.name = at;
        fresh.dest = dest_at;
        job->files_seen++;
        *f = fresh;
    } else {
        job->files_left -= file_left(f);
        job->files_aside -= file_aside(f);
        uint32_t keep_name = f->name;
        uint8_t keep_later = f->later | now->later;
        *f = *now;
        f->name = keep_name;
        f->later = keep_later;
        f->dest = dest_at;
    }
    f->seen = 1;
    job->files_left += file_left(f);
    job->files_aside += file_aside(f);
    return true;
}

/* Item `id` of the job changed: copy what the mirror shows of it. In the
 * thread that owns the job (it reads the job), then under the lock. */
static void mirror_change(void *arg, uint32_t id)
{
    struct ts_job *job = arg;
    struct ts_service *s = job->svc;
    if (id == TJ_NONE) {
        /* A walk begins again and numbers the items afresh: choices
         * queued for the old numbers would land on other files. (The
         * window's buttons are refused until the new walk ends.) */
        lock(s);
        mirror_clear_locked(job);
        job->listed = false;
        job->inbox_count = 0;
        job->gen++;
        unlock(s);
        return;
    }
    if (id == TJ_WALKED) {
        lock(s);
        job->listed = true;
        job->gen++;
        unlock(s);
        return;
    }
    const struct tj_item *it = &job->job.items[id];
    struct ts_file file = {
        .size = it->size, .parent = it->parent, .state = it->state, .kind = it->kind,
        .done = it->done, .reason = it->reason, .error = (int16_t)it->error, .top = it->top,
        .seen_kind = it->state == TJ_ASIDE ? it->seen_kind : 0,
        .later = it->later,             /* the journal's Last (K816)       */
    };
    const char *name = tj_name(&job->job, id);
    struct tx_item_record rec = { 0 };
    bool aside = it->state == TJ_ASIDE;
    if (aside) {
        rec.item = id;
        rec.reason = it->reason;
        rec.kind = it->kind;
        rec.error = it->error;
        rec.size = it->size;
        rec.mtime = it->mtime;
        rec.seen_size = it->seen_size;
        rec.seen_mtime = it->seen_mtime;
        rec.seen_kind = it->seen_kind;
        if (tj_source_path(&job->job, id, rec.path, sizeof rec.path) < 0)
            copy_text(rec.path, sizeof rec.path, tj_name(&job->job, id));
    }
    lock(s);
    if (!files_put_locked(job, id, &file, name,
                          it->parent == TJ_NONE ? tj_dest_name(&job->job, id) : NULL)) {
        job->mirror_lost = true;
        unlock(s);
        return;
    }
    if (id >= job->slot_cap) {
        uint32_t want = job->slot_cap ? job->slot_cap : 64;
        while (want <= id)
            want = want > UINT32_MAX / 2 ? id + 1 : want * 2;
        uint32_t *bigger = realloc(job->slot_of, (size_t)want * sizeof *bigger);
        if (bigger == NULL) {
            job->mirror_lost = true;
            unlock(s);
            return;
        }
        for (uint32_t i = job->slot_cap; i < want; i++)
            bigger[i] = UINT32_MAX;
        job->slot_of = bigger;
        job->slot_cap = want;
    }
    uint32_t slot = job->slot_of[id];
    if (aside) {
        if (slot == UINT32_MAX) {
            if (job->aside_count == job->aside_cap) {
                uint32_t want = job->aside_cap ? job->aside_cap * 2 : 16;
                struct tx_item_record *bigger =
                    realloc(job->aside, (size_t)want * sizeof *bigger);
                if (bigger == NULL) {
                    job->mirror_lost = true;
                    unlock(s);
                    return;
                }
                job->aside = bigger;
                job->aside_cap = want;
            }
            slot = job->aside_count++;
            job->slot_of[id] = slot;
        }
        job->aside[slot] = rec;
    } else if (slot != UINT32_MAX) {
        /* The last record takes its place. */
        uint32_t last = --job->aside_count;
        if (slot != last) {
            job->aside[slot] = job->aside[last];
            job->slot_of[job->aside[slot].item] = slot;
        }
        job->slot_of[id] = UINT32_MAX;
    }
    job->gen++;
    unlock(s);
}

/* The main thread owns the job: the mirror made again from it. */
static void mirror_rebuild(struct ts_job *job)
{
    lock(job->svc);
    mirror_clear_locked(job);
    job->mirror_lost = false;
    job->listed = job->job.walked;
    unlock(job->svc);
    for (uint32_t id = 0; id < job->job.count; id++)
        mirror_change(job, id);
}

/* The job's top items as they are now, kept for TX_FILTER_TOPS after the
 * job has ended (its mirror is freed then). Main thread, while it owns
 * `job->job` (no worker runs it): at the end, and for a job read back
 * already ended. */
static void tops_keep(struct ts_job *job)
{
    const struct tj_job *j = &job->job;
    uint32_t count = 0;
    size_t bytes = 0;
    for (uint32_t id = 0; id < j->count; id++)
        if (j->items[id].parent == TJ_NONE) {
            count++;
            bytes += strlen(tj_dest_name(j, id)) + 1;
        }
    struct ts_file *tops = count ? calloc(count, sizeof *tops) : NULL;
    uint32_t *ids = count ? calloc(count, sizeof *ids) : NULL;
    char *names = count && bytes <= UINT32_MAX ? malloc(bytes) : NULL;
    bool lost = count != 0 && (tops == NULL || ids == NULL || names == NULL);
    if (lost) {
        free(tops);
        free(ids);
        free(names);
        tops = NULL;
        ids = NULL;
        names = NULL;
        count = 0;
    }
    uint32_t n = 0, at = 0;
    for (uint32_t id = 0; !lost && id < j->count; id++) {
        const struct tj_item *it = &j->items[id];
        if (it->parent != TJ_NONE)
            continue;
        const char *name = tj_dest_name(j, id);
        size_t len = strlen(name) + 1;
        memcpy(names + at, name, len);
        tops[n] = (struct ts_file){
            .size = it->size, .parent = TJ_NONE, .name = at, .state = it->state,
            .kind = it->kind, .done = it->done, .reason = it->reason,
            .error = (int16_t)it->error, .seen = 1, .top = it->top, .dest = UINT32_MAX,
        };
        ids[n++] = id;
        at += (uint32_t)len;
    }
    lock(job->svc);
    free(job->tops);
    free(job->top_ids);
    free(job->top_names);
    job->tops = tops;
    job->top_ids = ids;
    job->top_names = names;
    job->tops_count = count;
    job->tops_lost = lost;
    unlock(job->svc);
}

/* ---------------------------------------------------- job callbacks -- */

static void on_progress(void *arg, const struct te_progress *p)
{
    struct ts_job *job = arg;
    lock(job->svc);
    job->prog = *p;
    job->gen++;
    unlock(job->svc);
}

/* At the start of a pass, in the job's thread: the person's decisions. */
static bool at_pass(void *arg)
{
    struct ts_job *job = arg;
    struct ts_service *s = job->svc;
    lock(s);
    uint32_t n = job->inbox_count;
    struct decision *taken = job->inbox;
    job->inbox = NULL;
    job->inbox_count = job->inbox_cap = 0;
    unlock(s);
    bool any = false;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t item = taken[i].item;
        switch (taken[i].action) {
        case 0:
            if (tj_set_decision(&job->job, item, (enum tj_decision)taken[i].decision) == 0)
                any = true;
            break;
        case TX_FILE_SKIP:
            /* (No longer waiting - copied, or begun and stopped as asked
             * - then nothing to do.) */
            if (item < job->job.count && job->job.items[item].state == TJ_WAITING &&
                tj_set_done(&job->job, item, TJ_DONE_SKIPPED | TJ_DONE_BY_YOU) == 0)
                any = true;
            break;
        case TX_FILE_UNDO:
            if (tj_unskip(&job->job, item) == 0)
                any = true;
            break;
        case TX_FILE_LAST:
            /* Into the journal either way (K816); the engine, if it is
             * open, also at once (else te_open reads it back). */
            if (job->opened)
                (void)te_set_later(&job->e, item);
            else
                (void)tj_set_later(&job->job, item);
            break;
        }
    }
    free(taken);
    return any;
}

static int worker(void *arg)
{
    struct ts_job *job = arg;
    enum te_result r = TE_FAILED;
    int open_error = 0;
    if (!job->opened) {
        open_error = te_open(&job->e, &job->job, job->fs);
        if (open_error == 0) {
            job->opened = true;
            job->e.on_progress = on_progress;
            job->e.progress_arg = job;
            job->e.at_pass = at_pass;
            job->e.pass_arg = job;
            /* The engine may be asked from now on; files sent to the end
             * before it opened go there now. */
            lock(job->svc);
            job->engine_ready = true;
            for (uint32_t id = 0; id < job->files_count; id++)
                if (job->files[id].later)
                    (void)te_set_later(&job->e, id);
            unlock(job->svc);
        }
    }
    if (job->opened) {
        /* Asked while te_open ran: it set up the engine afresh, and the
         * request it may have cleared is kept here. */
        lock(job->svc);
        bool cancel = job->cancel_wanted;
        bool pause = job->pause_wanted;
        unlock(job->svc);
        if (cancel)
            te_request_cancel(&job->e);
        if (pause)
            te_request_pause(&job->e);
        r = te_run(&job->e);
    }
    lock(job->svc);
    job->result = r;
    job->open_error = open_error;
    job->worker_done = true;
    unlock(job->svc);
    return 0;
}

/* -------------------------------------------------------------- jobs -- */

static void job_free(struct ts_service *s, struct ts_job *job)
{
    if (job->opened)
        te_close(&job->e);
    if (job->fs_owner != NULL)
        s->os->job_fs_free(s->os->ctx, job->fs_owner);
    if (job->job_live)
        tj_free(&job->job);
    free(job->aside);
    free(job->slot_of);
    free(job->inbox);
    free(job->files);
    free(job->names);
    free(job->tops);
    free(job->top_ids);
    free(job->top_names);
    free(job->sources);
    free(job);
}

static struct ts_job *find_job(struct ts_service *s, uint64_t id)
{
    for (uint32_t i = 0; i < s->job_count; i++)
        if (s->jobs[i]->id == id)
            return s->jobs[i];
    return NULL;
}

static void drop_job(struct ts_service *s, uint32_t index)
{
    if (s->sums_job == s->jobs[index]->id) {
        tj_free(&s->sums);
        s->sums_job = 0;
    }
    job_free(s, s->jobs[index]);
    memmove(&s->jobs[index], &s->jobs[index + 1],
            (s->job_count - index - 1) * sizeof s->jobs[0]);
    s->job_count--;
}

/* The copies the main thread reads without the job: paths, title, disks. */
static int job_describe(struct ts_service *s, struct ts_job *job)
{
    const struct tj_job *j = &job->job;
    job->op = j->op;
    job->conflict = j->conflict;
    job->flags = j->flags;
    job->undoes = j->undoes;
    job->undone_by = j->undone_by;
    job->agent = j->who_set ? j->who_agent : 0;
    copy_text(job->dest, sizeof job->dest, j->dest);
    if (j->source_count == 0)
        return -EINVAL;                 /* a journal cut before its sources */
    job->sources = malloc((size_t)j->source_count * sizeof *job->sources);
    if (job->sources == NULL)
        return -ENOMEM;
    memcpy(job->sources, j->sources, (size_t)j->source_count * sizeof *job->sources);
    job->source_count = j->source_count;
    const char *first = base_name(j->sources[0]);
    if (j->source_count == 1)
        copy_text(job->title, sizeof job->title, first);
    else {
        char more[24];
        int n = snprintf(more, sizeof more, " and %u more", j->source_count - 1);
        size_t room = sizeof job->title - (size_t)n - 1;
        size_t len = strlen(first) < room ? strlen(first) : room;
        memcpy(job->title, first, len);
        memcpy(job->title + len, more, (size_t)n + 1);
    }
    /* The disks it uses: its destination's and its sources'. */
    job->device_count = 0;
    for (uint32_t i = 0; i <= j->source_count && job->device_count < TS_DEVICES_MAX; i++) {
        const char *path = i == 0 ? (j->op == TJ_DELETE ? NULL : j->dest) : j->sources[i - 1];
        if (path == NULL)
            continue;
        char device[TS_DEVICE_MAX] = "";
        if (s->os->device_of(s->os->ctx, path, device, sizeof device) < 0)
            device[0] = '\0';
        bool seen = false;
        for (uint32_t d = 0; d < job->device_count && !seen; d++)
            seen = strcmp(job->devices[d], device) == 0;
        if (!seen)
            copy_text(job->devices[job->device_count++], TS_DEVICE_MAX, device);
    }
    job->prog.items_total = j->count;
    job->prog.items_done = j->done;
    job->prog.items_aside = j->aside;
    job->prog.current = TJ_NONE;
    return 0;
}

static struct ts_job *job_new(struct ts_service *s, uint64_t id)
{
    struct ts_job *job = calloc(1, sizeof *job);
    if (job == NULL)
        return NULL;
    job->svc = s;
    job->id = id;
    return job;
}

/* Room for `n` more jobs: the oldest ended ones go if the list is full
 * (never `keep`: the job being undone). */
/* Room for `n` more jobs: ended ones go, oldest first - first those an
 * agent asked for that never ran (no journal, nothing done), then, for
 * the person (`for_agent` false), any ended job. An agent's ask never
 * pushes out the person's history and its undo (fresh review of TR6). */
static bool make_room_for(struct ts_service *s, uint32_t n, const struct ts_job *keep,
                          bool for_agent)
{
    for (int pass = 0; pass < (for_agent ? 1 : 2); pass++)
        for (uint32_t i = 0; s->job_count + n > TX_JOBS_MAX && i < s->job_count;) {
            struct ts_job *job = s->jobs[i];
            if (ended(job) && job != keep && (pass == 1 || job->asked)) {
                if (!job->asked)
                    s->os->journal_remove(s->os->ctx, job->id);
                drop_job(s, i);
            } else {
                i++;
            }
        }
    return s->job_count + n <= TX_JOBS_MAX;
}

static bool make_room(struct ts_service *s, bool for_agent)
{
    return make_room_for(s, 1, NULL, for_agent);
}

/* The next job number: one no journal file has (a file made since we
 * started, by hand, is never appended to). */
static uint64_t next_free_id(struct ts_service *s)
{
    for (int tries = 0; tries < 16; tries++) {
        char *old = NULL;
        size_t old_size = 0;
        int e = s->os->journal_read(s->os->ctx, s->next_id, &old, &old_size);
        free(old);
        if (e == -ENOENT)
            break;
        s->next_id++;
    }
    return s->next_id;
}

static bool journal_rules_ok(const struct ts_service *s, const struct tj_job *j);

/* Make a ts_job of a job built here (an undo's, TR5): `built` (recorded:
 * its journal so far in built->out) becomes the job's. The journal is on
 * the disk before the job is listed. 0, or a negative errno (`built` is
 * freed either way). */
static int queue_built(struct ts_service *s, struct tj_job *built)
{
    if (!journal_rules_ok(s, built)) {
        tj_free(built);
        return -EINVAL;                 /* (a bug if ever: the rules are ours) */
    }
    struct ts_job *job = job_new(s, built->id);
    if (job == NULL) {
        tj_free(built);
        return -ENOMEM;
    }
    job->job = *built;
    memset(built, 0, sizeof *built);
    job->job_live = true;
    int err = job_describe(s, job);
    if (err == 0)
        err = s->os->job_fs(s->os->ctx, job->id, &job->fs, &job->fs_owner);
    if (err == 0)
        err = job->fs->journal_write(job->fs->ctx, job->job.out.data, job->job.out.size);
    if (err == 0)
        err = job->fs->journal_sync(job->fs->ctx);
    tj_out_clear(&job->job);
    if (err < 0) {
        s->os->journal_remove(s->os->ctx, job->id);
        job_free(s, job);
        return err;
    }
    job->job.on_change = mirror_change;
    job->job.change_arg = job;
    job->state = TX_QUEUED;
    s->jobs[s->job_count++] = job;
    if (job->id >= s->next_id)
        s->next_id = job->id + 1;
    return 0;
}

/* Build and queue every job of plan `p` (made from `from`): the number
 * of the first in *first. All or nothing: a job that can't be made or
 * saved takes back the ones before it. */
static int queue_plan(struct ts_service *s, const struct tj_job *from, const struct tu_plan *p,
                      const struct ts_job *keep, uint64_t *first)
{
    if (!make_room_for(s, p->job_count, keep, false))
        return -EBUSY;
    uint32_t before = s->job_count;
    int err = 0;
    for (uint32_t k = 0; err == 0 && k < p->job_count; k++) {
        struct tj_job built;
        err = tu_build(from, p, k, next_free_id(s), s->uid, s->trash_files, true, &built);
        if (err == 0)
            err = queue_built(s, &built);
    }
    if (err < 0) {
        while (s->job_count > before) {
            s->os->journal_remove(s->os->ctx, s->jobs[s->job_count - 1]->id);
            drop_job(s, s->job_count - 1);
        }
        return err;
    }
    *first = s->jobs[before]->id;
    return 0;
}

/* Append record(s) `j` has just made to job `id`'s journal, synced. */
static int journal_append(struct ts_service *s, uint64_t id, struct tj_job *j)
{
    const struct te_fs *fs;
    void *owner;
    int err = s->os->job_fs(s->os->ctx, id, &fs, &owner);
    if (err < 0)
        return err;
    err = fs->journal_write(fs->ctx, j->out.data, j->out.size);
    if (err == 0)
        err = fs->journal_sync(fs->ctx);
    s->os->job_fs_free(s->os->ctx, owner);
    tj_out_clear(j);
    return err;
}

/* Undo ended job `job` (TR5): its journal read back and planned
 * (undo.c), the jobs queued, the job marked undone (in its journal
 * first). NULL, or why not (*err, *rule). */
static const char *make_undo(struct ts_service *s, struct ts_job *job, uint64_t *first,
                             uint32_t *count, int *err, uint32_t *rule)
{
    *rule = TX_RULE_UNDO;
    if (!ended(job)) {
        *err = -EINVAL;
        *rule = TX_RULE_NOT_NOW;
        return "The job hasn't ended yet.";
    }
    if (job->undone_by != 0 && !(job->flags & TJ_UNDO)) {
        *err = -EINVAL;
        return "This job was undone already.";
    }
    char *data = NULL;
    size_t size = 0;
    struct tj_job j;
    bool truncated;
    uint32_t bad;
    *err = s->os->journal_read(s->os->ctx, job->id, &data, &size);
    if (*err == 0) {
        *err = tj_replay(&j, data, size, &truncated, &bad);
        free(data);
    }
    if (*err < 0) {
        *rule = TX_RULE_NONE;
        return "The job's record can't be read.";
    }
    struct tu_plan p;
    const char *why = tu_plan(&j, &p, err);
    if (why == NULL) {
        *count = p.job_count;
        *err = queue_plan(s, &j, &p, job, first);
        tu_plan_free(&p);
        if (*err == -EBUSY) {
            *rule = TX_RULE_TOO_MANY;
            why = "Too many jobs; let some finish first.";
        } else if (*err < 0) {
            *rule = TX_RULE_NONE;
            why = "The undo can't be made.";
        }
    }
    if (why == NULL) {
        /* The mark (`undone`) goes in the job's journal: a restart keeps
         * it, so the job can't be undone twice. If it can't be written,
         * the undo still runs (its own journal says what it undoes). */
        j.recording = true;
        if (tj_set_undone(&j, *first) == 0 && journal_append(s, job->id, &j) < 0)
            s->refused++;
        job->undone_by = *first;
        lock(s);
        job->gen++;
        unlock(s);
    }
    tj_free(&j);
    return why;
}

/* An undo that has ended puts back from the Trash the files the first
 * job had replaced, now that their replacements have gone (TR5): a
 * Restore per folder. The undo's own `undone` record says it was done,
 * so a restart in between does it (once). */
/* An ended undo's items it left as they were, or a check's files not as
 * its list says (their `left` records). */
static uint32_t left_count(const struct tj_job *j)
{
    uint32_t n = 0;
    if ((j->flags & TJ_UNDO) || j->op == TJ_CHECK)
        for (uint32_t id = 0; id < j->count; id++)
            n += j->items[id].state == TJ_DONE && j->items[id].reason != TJ_REASON_NONE;
    return n;
}

static void put_back(struct ts_service *s, struct ts_job *job, struct tj_job *j)
{
    if (!(j->flags & TJ_UNDO) || (j->flags & TJ_RESTORE) || j->undone_by != 0 ||
        s->trash_files[0] == '\0')
        return;
    struct tu_plan p;
    if (tu_plan_put_back(j, &p) < 0) {
        s->refused++;
        return;
    }
    uint64_t first = 0;
    if (p.job_count > 0 && queue_plan(s, j, &p, job, &first) == 0) {
        bool was = j->recording;
        j->recording = true;
        if (tj_set_undone(j, first) == 0 && journal_append(s, job->id, j) < 0)
            s->refused++;
        j->recording = was;
        job->undone_by = first;
    } else if (p.job_count > 0) {
        s->refused++;
        copy_text(job->text, sizeof job->text,
                  "The files it replaced are still in the Trash: restore them from there.");
    }
    tu_plan_free(&p);
}

/* An ended job keeps only its summary: the journal's items go. */
static void job_ended(struct ts_service *s, struct ts_job *job)
{
    lock(s);
    job->engine_ready = false;
    unlock(s);
    if (job->opened) {
        job->kept += job->e.kept_sources;       /* (+ an earlier engine's: */
        job->warnings += job->e.warnings;       /* closed_for_place)      */
        job->specials += job->e.specials;
        te_close(&job->e);
        job->opened = false;
    }
    if (job->fs_owner != NULL) {
        s->os->job_fs_free(s->os->ctx, job->fs_owner);
        job->fs_owner = NULL;
        job->fs = NULL;
    }
    if (job->job_live) {
        job->left = left_count(&job->job);
        put_back(s, job, &job->job);
        tops_keep(job);
    }
    lock(s);
    mirror_clear_locked(job);
    free(job->inbox);
    job->inbox = NULL;
    job->inbox_count = job->inbox_cap = 0;
    job->gen++;
    unlock(s);
    if (job->job_live) {
        job->job.on_change = NULL;
        tj_free(&job->job);
        job->job_live = false;
    }
    s->os->mark_paused(s->os->ctx, job->id, false);
    /* Cancel and remove (TR5): now that it has stopped, its undo. */
    if (job->remove_after) {
        job->remove_after = false;
        uint64_t first;
        uint32_t count, rule;
        int err;
        const char *why = make_undo(s, job, &first, &count, &err, &rule);
        if (why != NULL)
            copy_text(job->text, sizeof job->text, why);
    }
    /* Keep at most ENDED_KEPT ended jobs. */
    uint32_t kept = 0;
    for (uint32_t i = s->job_count; i-- > 0;)
        if (ended(s->jobs[i]) && ++kept > ENDED_KEPT && s->jobs[i] != job) {
            s->os->journal_remove(s->os->ctx, s->jobs[i]->id);
            drop_job(s, i);
        }
}

static bool shares_disk(const struct ts_job *a, const struct ts_job *b)
{
    for (uint32_t i = 0; i < a->device_count; i++)
        for (uint32_t k = 0; k < b->device_count; k++)
            if (strcmp(a->devices[i], b->devices[k]) == 0)
                return true;
    return false;
}

/* The Trash's own jobs (Move to Trash, Restore, Empty Trash): renames and
 * deletes in the person's home. They run beside the disk's copies, so a
 * Delete doesn't wait for a long copy to finish, but one at a time among
 * themselves: the Trash's names and notes have one writer (TR4 review;
 * Files, the desktop and Photos all put things there through transferk). */
static bool trash_class(const struct ts_job *job)
{
    return job->job_live && (job->job.flags & (TJ_TRASH | TJ_RESTORE)) != 0;
}

static bool start(struct ts_service *s, struct ts_job *job)
{
    if (job->fs == NULL) {
        int err = s->os->job_fs(s->os->ctx, job->id, &job->fs, &job->fs_owner);
        if (err < 0) {
            job->state = TX_PAUSED;
            job->pause_error = -err;
            copy_text(job->text, sizeof job->text, "The job's record can't be opened.");
            return false;
        }
    }
    lock(s);
    job->running = true;
    job->worker_done = false;
    job->pause_wanted = false;
    unlock(s);
    job->state = TX_RUNNING;
    job->pause_error = 0;
    job->text[0] = '\0';
    if (s->os->thread_start(s->os->ctx, worker, job, &job->thread) < 0) {
        lock(s);
        job->running = false;
        unlock(s);
        job->state = TX_QUEUED;                 /* tried again next tick   */
        return false;
    }
    return true;
}

static bool running(struct ts_service *s, struct ts_job *job)
{
    lock(s);
    bool r = job->running;
    unlock(s);
    return r;
}

/* The person's decisions, now (the main thread owns the job), and on
 * the disk before the program hears "made": a crash or a stop before the
 * job runs again keeps them. */
static bool apply_inbox_now(struct ts_service *s, struct ts_job *job)
{
    bool any = at_pass(job);
    if (job->job.out.size == 0)
        return any;
    int err = 0;
    if (job->fs == NULL)
        err = s->os->job_fs(s->os->ctx, job->id, &job->fs, &job->fs_owner);
    if (err == 0)
        err = job->fs->journal_write(job->fs->ctx, job->job.out.data, job->job.out.size);
    if (err == 0)
        err = job->fs->journal_sync(job->fs->ctx);
    if (err == 0)
        tj_out_clear(&job->job);
    /* (else kept in memory: te_open writes them when the job runs) */
    return any;
}

/* A job's thread ended: what it ran into decides the state. */
static void reap(struct ts_service *s, struct ts_job *job);

/* A job whose thread has ended but isn't reaped yet is reaped now, so a
 * request sees what it really is (not "running"). */
static void settle(struct ts_service *s, struct ts_job *job)
{
    lock(s);
    bool done = job->running && job->worker_done;
    unlock(s);
    if (done)
        reap(s, job);
}

/* The engine of a job paused for a gone disk, closed (its counts kept):
 * the next start opens it again. Main thread, the job not running. */
static void closed_for_place(struct ts_service *s, struct ts_job *job)
{
    if (!job->opened)
        return;
    lock(s);
    job->engine_ready = false;
    unlock(s);
    job->kept += job->e.kept_sources;
    job->warnings += job->e.warnings;
    job->specials += job->e.specials;
    te_close(&job->e);
    job->opened = false;
}

/* The first folder of `path` or above it that opens: its handle, or -1. */
static int open_up(const struct te_fs *fs, const char *path)
{
    char at[TJ_PATH_MAX];
    copy_text(at, sizeof at, path);
    for (;;) {
        int base;
        int err = fs->open_base(fs->ctx, at, &base);
        if (err == 0)
            return base;
        if (err != -ENOENT || strcmp(at, "/") == 0)
            return -1;
        char *slash = strrchr(at, '/');
        if (slash == NULL)
            return -1;
        if (slash == at)
            slash[1] = '\0';
        else
            *slash = '\0';
    }
}

/* The destination's free bytes (UINT64_MAX: can't tell). */
static uint64_t dest_free(struct ts_job *job)
{
    if (job->fs == NULL || !job->job_live)
        return UINT64_MAX;
    int base = open_up(job->fs, job->job.dest);
    if (base < 0)
        return UINT64_MAX;
    struct te_volume v;
    int err = job->fs->volume(job->fs->ctx, base, &v);
    job->fs->close(job->fs->ctx, base);
    return err < 0 ? UINT64_MAX : v.free_bytes;
}

/* Is folder `path` there - or with `walk_up`, the first folder above it
 * that is (a Restore makes its destination again) - and on the volume the
 * job recorded ("": not recorded yet, any)? As te_open will judge it. */
static bool place_is_back(const struct te_fs *fs, const char *path, const char *recorded,
                          bool walk_up)
{
    int base;
    if (walk_up) {
        if ((base = open_up(fs, path)) < 0)
            return false;
    } else if (fs->open_base(fs->ctx, path, &base) < 0) {
        return false;
    }
    struct te_volume v;
    int err = fs->volume(fs->ctx, base, &v);
    fs->close(fs->ctx, base);
    if (err < 0)
        return false;
    v.id[TJ_VOLUME_MAX - 1] = '\0';
    return recorded[0] == '\0' || te_volume_match(recorded, v.id);
}

static void folder_of(const char *path, char *out, size_t size);

/*
 * A job that paused itself for its disk (gone: ENODEV, or a folder of it
 * not there: ENOENT; full: ENOSPC) - never one the person (or an agent's
 * hold) paused - goes back in the queue once that has changed: every
 * disk of it back as the volume the job recorded, or more free room than
 * when it paused (te_run then checks that what is left fits, and pauses
 * again if not). Looked at every AUTO_RESUME_MS; only cheap opens and
 * volume questions, no thread, so a job that stays paused doesn't flicker
 * between states (audit 16, r3 M4; docs/TRANSFERS.md section 3).
 */
static void resume_when_back(struct ts_service *s)
{
    for (uint32_t i = 0; i < s->job_count; i++) {
        struct ts_job *job = s->jobs[i];
        if (job->state != TX_PAUSED || job->person_paused || job->asked || !job->job_live ||
            job->fs == NULL || running(s, job))
            continue;
        bool back = false;
        if (job->pause_error == ENOSPC) {
            uint64_t now_free = dest_free(job);
            back = job->paused_free != UINT64_MAX && now_free != UINT64_MAX &&
                   now_free > job->paused_free;
        } else if (job->pause_error == ENODEV || job->pause_error == ENOENT) {
            const struct tj_job *j = &job->job;
            char at[TJ_PATH_MAX];
            if (j->op == TJ_CHECK)
                folder_of(j->dest, at, sizeof at);     /* a check's dest is its list */
            else
                copy_text(at, sizeof at, j->dest);
            back = j->op == TJ_DELETE ||
                   place_is_back(job->fs, at, j->dest_volume,
                                 (j->flags & TJ_RESTORE) != 0 ||
                                     ((j->flags & TJ_UNDO) && j->op == TJ_MOVE));  /* K1456 */
            for (uint32_t k = 0; back && k < j->source_count; k++) {
                folder_of(j->sources[k], at, sizeof at);
                back = place_is_back(job->fs, at, j->source_volumes[k], false);
            }
        }
        if (!back)
            continue;
        job->state = TX_QUEUED;
        job->text[0] = '\0';
        job->pause_error = 0;
        s->os->mark_paused(s->os->ctx, job->id, false);
    }
}

static void reap(struct ts_service *s, struct ts_job *job)
{
    s->os->thread_join(s->os->ctx, job->thread);
    job->thread = NULL;
    lock(s);
    job->running = false;
    enum te_result r = job->result;
    int open_error = job->open_error;
    bool lost = job->mirror_lost;
    unlock(s);
    if (lost && job->job_live)
        mirror_rebuild(job);
    if (!job->opened) {
        /* te_open failed: a disk not there, a folder gone. */
        lock(s);
        bool cancel = job->cancel_wanted;
        unlock(s);
        if (cancel) {
            tj_set_end(&job->job, TJ_END_CANCELLED);
            if (tj_write_all(&job->job) == 0)
                job->fs->journal_replace(job->fs->ctx, job->job.out.data, job->job.out.size);
            tj_out_clear(&job->job);
            job->state = TX_CANCELLED;
            job_ended(s, job);
            return;
        }
        if (open_error == -EINVAL) {
            /* Never runnable (audit 16, r3 L4): a folder into itself or a
             * move onto itself (the paths changed since the job was
             * asked for), or a record the engine refuses. A clear end
             * with its reason, not a pause that can't be resumed. */
            job->state = TX_FAILED;
            job->pause_error = EINVAL;
            copy_text(job->text, sizeof job->text,
                      "It can't run: a folder can't go into itself, nor a move onto "
                      "itself.");
            /* Its end recorded (K1455), or it would be queued again at
             * the next start. A journal that can't be written leaves it
             * to fail the same way then. */
            if (job->job_live && job->job.ended == 0 && tj_set_failed(&job->job, EINVAL) == 0 &&
                tj_write_all(&job->job) == 0)
                job->fs->journal_replace(job->fs->ctx, job->job.out.data, job->job.out.size);
            if (job->job_live)
                tj_out_clear(&job->job);
            job_ended(s, job);
            return;
        }
        job->state = TX_PAUSED;
        job->pause_error = -open_error;
        copy_text(job->text, sizeof job->text,
                  open_error == -ENODEV || open_error == -ENOENT
                      ? "A folder or disk of this job isn't there."
                      : "The job's folders can't be opened.");
        return;
    }
    switch (r) {
    case TE_FINISHED:
        job->state = TX_FINISHED;
        job_ended(s, job);
        break;
    case TE_WAITING_FOR_YOU:
        if (apply_inbox_now(s, job))
            job->state = TX_QUEUED;
        else
            job->state = TX_WAITING;
        break;
    case TE_PAUSED:
        job->state = TX_PAUSED;
        job->pause_error = job->e.pause_error;
        copy_text(job->text, sizeof job->text, job->e.pause_text);
        if (job->e.pause_error != 0)
            s->os->mark_paused(s->os->ctx, job->id, false);
        if (job->pause_error == ENOSPC)
            job->paused_free = dest_free(job);
        /* A disk gone: the engine's folder handles are on a volume that
         * went away and don't come back with it. Closed now, so the next
         * run opens the folders afresh and checks it is the same volume
         * (te_open). */
        if (job->pause_error == ENODEV)
            closed_for_place(s, job);
        break;
    case TE_CANCELLED:
        job->state = TX_CANCELLED;
        job_ended(s, job);
        break;
    case TE_FAILED:
    default:
        job->state = TX_FAILED;
        job->pause_error = job->e.error;
        copy_text(job->text, sizeof job->text, "The transfer engine stopped with an error.");
        job_ended(s, job);
        break;
    }
}

/* ---------------------------------------------------------- answers -- */

/* A program's connection: its process and the number it chose (one
 * program - the desktop's panel and its copies - may have several). */
static struct ts_client *client_of(struct ts_service *s, int64_t pid, uint32_t conn)
{
    for (int i = 0; i < TX_CLIENTS_MAX; i++)
        if (s->clients[i].used && s->clients[i].pid == pid && s->clients[i].conn == conn)
            return &s->clients[i];
    return NULL;
}

static void client_drop(struct ts_service *s, struct ts_client *c)
{
    s->os->close(s->os->ctx, c->port);
    memset(c, 0, sizeof *c);
}

/* 0, or the send's error (-EPIPE: the program is gone, its place freed). */
static int send_to(struct ts_service *s, struct ts_client *c, const void *msg, size_t size,
                   int attach)
{
    int err = s->os->send(s->os->ctx, c->port, msg, size, attach);
    if (err == -EPIPE)
        client_drop(s, c);
    return err < 0 ? err : 0;
}

/* A request's name, for an agent's action record (K1433). */
static const char *request_name(uint16_t type)
{
    static const char *const names[] = {
        [TX_HELLO] = "hello", [TX_JOB_NEW] = "a new job", [TX_LIST] = "the job list",
        [TX_ITEMS] = "a job's waiting files", [TX_PATHS] = "a job's paths",
        [TX_DECIDE] = "a file's decision", [TX_DECIDE_ALL] = "decisions for all files",
        [TX_PAUSE] = "pause", [TX_RESUME] = "resume", [TX_CANCEL] = "cancel",
        [TX_FORGET] = "forget a job", [TX_WATCH] = "watch", [TX_GOODBYE] = "goodbye",
        [TX_FILES] = "a job's files", [TX_FILE_ACT] = "a file's action", [TX_UNDO] = "undo",
        [TX_CANCEL_REMOVE] = "cancel and remove", [TX_SUMS] = "a job's checksums",
        [TX_LEFT] = "what an undo left", [TX_ALLOW] = "allow a job", [TX_DENY] = "deny a job",
    };
    return type < sizeof names / sizeof names[0] && names[type] != NULL ? names[type]
                                                                        : "a request";
}

static void reply(struct ts_service *s, struct ts_client *c, uint32_t request, int status,
                  uint32_t count, uint64_t job, uint32_t next, enum tx_rule rule,
                  const char *text, int attach)
{
    /* An agent's request refused by an agent rule: its action record
     * says so too (K1433; the kernel takes one record per message). */
    if (status < 0 && s->asking.agent != 0 && (rule == TX_RULE_AGENT || rule == TX_RULE_GRANTS) &&
        s->os->agent_refused != NULL) {
        char what[64];
        snprintf(what, sizeof what, "transfers: %s", request_name(s->asking_type));
        s->os->agent_refused(s->os->ctx, s->asking.agent, s->asking.pid, status, what,
                             rule == TX_RULE_AGENT ? "only the person may do that"
                                                   : "outside the agent's folder grants");
    }
    struct tx_reply r = {
        .header = { .type = TX_EV_REPLY, .version = TX_VERSION, .request = request },
        .status = status, .count = count, .job = job, .next = next, .rule = rule,
    };
    if (text != NULL)
        copy_text(r.text, sizeof r.text, text);
    if (status < 0)
        s->refused++;
    else
        s->served++;
    send_to(s, c, &r, sizeof r, attach);
}

static void refuse(struct ts_service *s, struct ts_client *c, uint32_t request, int status,
                   enum tx_rule rule, const char *text)
{
    reply(s, c, request, status, 0, 0, 0, rule, text, -1);
}

/* Shared memory with `size` bytes of `data`, attached to an answer and
 * closed here; -1 when it can't be made (the answer says -ENOMEM). */
static int share(struct ts_service *s, const void *data, size_t size)
{
    int handle = -1;
    if (s->os->share(s->os->ctx, data, size > 0 ? size : 1, &handle) < 0)
        return -1;
    return handle;
}

/* TX_HISTORY_* for a job (TR5). */
static uint8_t history_of(const struct ts_job *job)
{
    uint8_t h = 0;
    bool undo = job->flags & TJ_UNDO;
    if (undo)
        h |= TX_HISTORY_UNDO;
    else if (job->undone_by != 0)
        h |= TX_HISTORY_UNDONE;
    if (!undo && job->undone_by == 0 && ended(job) && !job->asked && job->op != TJ_DELETE &&
        job->op != TJ_CHECK && !(job->flags & TJ_RESTORE))
        h |= TX_HISTORY_UNDOABLE;
    if (job->remove_after)
        h |= TX_HISTORY_REMOVE;
    return h;
}

static void fill_record(struct ts_service *s, struct ts_job *job, struct tx_job_record *r)
{
    memset(r, 0, sizeof *r);
    r->job = job->id;
    r->op = job->op;
    r->state = job->state;
    r->conflict = job->conflict;
    r->flags = job->flags;
    r->pause_error = job->pause_error;
    r->source_count = job->source_count;
    r->agent = job->agent;
    r->kept_sources = job->kept;
    r->items_left = job->left;
    r->warnings = job->warnings;
    r->specials = job->specials;
    r->history = history_of(job);
    r->undoes = job->undoes;
    r->undone_by = (job->flags & TJ_UNDO) ? 0 : job->undone_by;
    copy_text(r->title, sizeof r->title, job->title);
    copy_text(r->text, sizeof r->text, job->text);
    copy_text(r->dest, sizeof r->dest, job->dest);
    lock(s);
    r->items_total = job->prog.items_total;
    r->items_done = job->prog.items_done;
    r->items_aside = job->prog.items_aside;
    r->bytes_total = job->prog.bytes_total;
    r->bytes_done = job->prog.bytes_done;
    r->bytes_per_s = job->state == TX_RUNNING ? job->rate : 0;
    r->current = job->state == TX_RUNNING ? job->prog.current : TJ_NONE;
    r->current_size = r->current != TJ_NONE ? job->prog.current_size : 0;
    r->current_done = r->current != TJ_NONE ? job->prog.bytes_done - job->prog.current_base : 0;
    unlock(s);
}

static bool agent_sees(struct ts_service *s, uint32_t agent, struct ts_job *job);

/* The job's progress to the watchers: to those of every change, and to
 * those of state changes when its state changed - or, `only` not NULL,
 * to that one client (a watch just turned on). */
static bool send_progress(struct ts_service *s, struct ts_job *job, struct ts_client *only)
{
    struct tx_progress p = {
        .header = { .type = TX_EV_PROGRESS, .version = TX_VERSION },
        .job = job->id, .op = job->op, .state = job->state,
        .pause_error = job->pause_error, .agent = job->agent, .history = history_of(job),
    };
    copy_text(p.title, sizeof p.title, job->title);
    lock(s);
    p.items_total = job->prog.items_total;
    p.items_done = job->prog.items_done;
    p.items_aside = job->prog.items_aside;
    p.bytes_total = job->prog.bytes_total;
    p.bytes_done = job->prog.bytes_done;
    p.bytes_per_s = job->state == TX_RUNNING ? job->rate : 0;
    p.current = job->state == TX_RUNNING ? job->prog.current : TJ_NONE;
    p.current_size = p.current != TJ_NONE ? job->prog.current_size : 0;
    p.current_done = p.current != TJ_NONE ? job->prog.bytes_done - job->prog.current_base : 0;
    if (only != NULL) {
        unlock(s);
        return send_to(s, only, &p, sizeof p, -1) == 0;
    }
    job->sent_gen = job->gen;
    unlock(s);
    bool state_changed = job->sent_state != job->state;
    job->sent_state = job->state;
    for (int i = 0; i < TX_CLIENTS_MAX; i++) {
        struct ts_client *c = &s->clients[i];
        if (c->used && (c->watching == TX_WATCH_ALL ||
                        (c->watching == TX_WATCH_STATES && state_changed)) &&
            agent_sees(s, c->agent, job))
            send_to(s, c, &p, sizeof p, -1);
    }
    return true;
}

/* --------------------------------------------------------- requests -- */

/* How many folders the sources are in, counted up to one past
 * TX_SOURCE_FOLDERS_MAX (no more is needed). */
static uint32_t source_folders(const char *const *sources, uint32_t count)
{
    const char *seen[TX_SOURCE_FOLDERS_MAX + 1];
    size_t seen_len[TX_SOURCE_FOLDERS_MAX + 1];
    uint32_t n = 0;
    for (uint32_t i = 0; i < count && n <= TX_SOURCE_FOLDERS_MAX; i++) {
        const char *slash = strrchr(sources[i], '/');
        size_t len = slash != NULL ? (size_t)(slash - sources[i]) : 0;
        bool known = false;
        for (uint32_t k = n; k-- > 0 && !known;)
            known = seen_len[k] == len && strncmp(seen[k], sources[i], len) == 0;
        if (!known) {
            seen[n] = sources[i];
            seen_len[n++] = len;
        }
    }
    return n;
}

/* Is `path` directly in `folder`? */
static bool directly_in(const char *path, const char *folder)
{
    size_t n = strlen(folder);
    return strncmp(path, folder, n) == 0 && path[n] == '/' && path[n + 1] != '\0' &&
           strchr(path + n + 1, '/') == NULL;
}

/* TJ_TRASH and TJ_RESTORE only ever touch the person's own Trash (struct
 * tx_paths), so a program can't use them to put notes elsewhere or to
 * move things out of a folder that isn't the Trash as a "restore". NULL,
 * or why not (the reply's words). */
static const char *trash_rules(const struct ts_service *s, const struct tx_job_new *m,
                               const char *dest, const char *const *sources,
                               const char *const *names, uint32_t count)
{
    uint32_t flags = m->flags & (TJ_TRASH | TJ_RESTORE);
    if (flags == 0) {
        /* Nothing goes into the Trash but by its own jobs: a plain copy
         * or move there could plant a note (a .trashinfo) that a Restore
         * then follows (TR4 review). */
        if (m->op != TJ_DELETE && s->trash_root[0] != '\0' && at_or_below(dest, s->trash_root))
            return "Only Move to Trash puts things in the Trash.";
        return NULL;
    }
    if (flags == (TJ_TRASH | TJ_RESTORE) || (m->op == TJ_COPY) ||
        ((flags & TJ_RESTORE) && m->op != TJ_MOVE))
        return "That isn't a Trash job: Move to Trash, Restore or Empty Trash.";
    /* (An undo's Restore asks: a taken name is left, never doubled. Only
     * transferk makes those: do_job_new refuses TJ_UNDO.) */
    bool undo_restore = (m->flags & TJ_UNDO) && (flags & TJ_RESTORE) && m->conflict == TJ_ASK;
    if (m->op == TJ_MOVE && m->conflict != TJ_KEEP_BOTH && !undo_restore)
        return "The Trash keeps both names: its moves use \"keep both\".";
    for (uint32_t i = 0; i < count; i++) {
        bool inside = directly_in(sources[i], s->trash_files);
        if ((flags & TJ_TRASH) && m->op == TJ_MOVE) {
            if (at_or_below(sources[i], s->trash_root) || at_or_below(s->trash_root, sources[i]))
                return "That is the Trash, or already in it.";
        } else if (!inside) {
            return "Only items in your Trash can be restored or deleted from it.";
        }
    }
    if ((flags & TJ_RESTORE) && at_or_below(dest, s->trash_root))
        return "Items can't be restored into the Trash.";
    (void)names;
    return NULL;
}

/* ------------------------------------------------------ agents (TR6) -- */

/* Is `path` the folder `grant` or beneath it? (Both clean and absolute.) */
static bool covered_by(const char *grant, const char *path)
{
    if (strcmp(grant, "/") == 0)
        return true;
    size_t n = strlen(grant);
    return strncmp(grant, path, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

/* Does a grant with the right cover `path` (by name alone)? */
static bool covered_by_any(const struct ts_grant *g, size_t count, const char *path, bool write)
{
    for (size_t i = 0; i < count; i++)
        if ((g[i].write || !write) && covered_by(g[i].path, path))
            return true;
    return false;
}

/* Is `path` inside a grant with the right (`write` too, if asked), and
 * reached from it as the kernel would judge (no link, no other disk on
 * the way)? Every covering grant is tried: a folder on another disk may
 * have a grant of its own. 0, or why not: -EACCES (no grant covers it),
 * else the last grant's refusal (-ELOOP, -EXDEV, -ENOENT). */
static int granted(struct ts_service *s, const struct ts_grant *g, size_t count,
                   const char *path, bool write)
{
    int err = -EACCES;
    for (size_t i = 0; i < count; i++) {
        if ((!g[i].write && write) || !covered_by(g[i].path, path))
            continue;
        err = s->os->beneath(s->os->ctx, g[i].path, path);
        if (err == 0)
            return 0;
    }
    return err;
}

/* The folder `path` is in ("/" for "/x"). */
static void folder_of(const char *path, char *out, size_t size)
{
    copy_text(out, size, path);
    char *slash = strrchr(out, '/');
    if (slash == out)
        slash[1] = '\0';
    else if (slash != NULL)
        *slash = '\0';
}

/* K1452 (owner's rule, 31 December 2026): what an agent may see. The
 * person's programs see every job. An agent sees the jobs it asked for
 * itself (not one read back after a restart: agent numbers come again
 * after a boot), and of the others only those whose every path - each
 * source and the destination (a check's list; a delete has none) - is
 * inside its read grants, looked up as the kernel judges a grant (no
 * link, no other disk on the way: granted). Anything else is left out
 * of its list and its watch, and asking about it by number is refused
 * (TX_RULE_GRANTS): a job's title, paths and file names are the
 * person's (docs/AI.md 3.1: narrow permissions).
 *
 * The grants are read once per round (one message, or one tick: a
 * grant taken back counts from the next one), and each job keeps its
 * verdict for the grants it was made under: a job's paths never change,
 * so the lookups (a system call per path) run once per job and grant
 * set. Like the running jobs' check (K818), a link put on the way later
 * is judged at the agent's next grant change. */
static bool sight_grants(struct ts_service *s, uint32_t agent, size_t *count, uint64_t *print)
{
    if (s->sight_agent != agent || s->sight_round != s->round) {
        size_t n = 0;
        int err = s->os->agent_folders(s->os->ctx, agent, s->sight, TS_GRANTS_MAX, &n);
        if (n > TS_GRANTS_MAX)
            n = TS_GRANTS_MAX;
        s->sight_agent = agent;
        s->sight_round = s->round;
        s->sight_count = err < 0 ? 0 : n;
        s->sight_ok = err >= 0;
        /* FNV-1a over the grants as they are now. */
        uint64_t h = 14695981039346656037ull;
        for (size_t i = 0; i < s->sight_count; i++) {
            s->sight[i].path[TJ_PATH_MAX - 1] = '\0';
            for (const char *c = s->sight[i].path; ; c++) {
                h = (h ^ (uint8_t)*c) * 1099511628211ull;
                if (*c == '\0')
                    break;
            }
            h = (h ^ (s->sight[i].write ? 2u : 1u)) * 1099511628211ull;
        }
        s->sight_print = h;
    }
    *count = s->sight_count;
    *print = s->sight_print;
    return s->sight_ok;
}

static bool agent_sees(struct ts_service *s, uint32_t agent, struct ts_job *job)
{
    if (agent == 0 || (job->agent == agent && !job->reloaded))
        return true;
    if (s->os->agent_folders == NULL || s->os->beneath == NULL || job->sources == NULL)
        return false;
    size_t count;
    uint64_t print;
    if (!sight_grants(s, agent, &count, &print) || count == 0)
        return false;                   /* not running, or no folder grant */
    if (job->sight_agent == agent && job->sight_print == print)
        return job->sight_ok;
    bool ok = true;
    /* By name first (no system call), then each path looked up. */
    for (int pass = 0; pass < 2 && ok; pass++) {
        for (uint32_t i = 0; i <= job->source_count && ok; i++) {
            const char *path = i == 0 ? (job->op == TJ_DELETE ? NULL : job->dest)
                                      : job->sources[i - 1];
            if (path == NULL)
                continue;
            if (path[0] != '/')
                ok = false;
            else if (pass == 0)
                ok = covered_by_any(s->sight, count, path, false);
            else
                ok = granted(s, s->sight, count, path, false) == 0;
        }
    }
    job->sight_agent = agent;
    job->sight_print = print;
    job->sight_ok = ok;
    return ok;
}

static const char *const NOT_IN_SIGHT =
    "That job is outside the agent's folder grants: an agent sees only its own jobs "
    "and those wholly inside its grants.";

/* An agent's job, against its folder grants (docs/AGENTS.md section 2):
 * every source read (written for a move or a delete: it goes), the
 * destination written (a check's list read). A grant is a resolved
 * folder, so each path must be its real one: no link on the way (the
 * last part of a source may be one: it is copied or deleted as a link,
 * never followed). NULL, or why not (and *rule, *err). */
static const char *agent_grants_cover(struct ts_service *s, uint32_t agent, uint8_t op,
                                      const char *dest, const char *const *sources,
                                      uint32_t n, uint32_t *rule, int *err)
{
    static struct ts_grant grants[TS_GRANTS_MAX];       /* (main thread only) */
    size_t count = 0;
    *rule = TX_RULE_GRANTS;
    *err = s->os->agent_folders(s->os->ctx, agent, grants, TS_GRANTS_MAX, &count);
    if (*err < 0)
        return "The agent isn't one of yours that is running.";
    if (count > TS_GRANTS_MAX)
        count = TS_GRANTS_MAX;
    char folder[TJ_PATH_MAX];
    bool goes = op == TJ_MOVE || op == TJ_DELETE;
    /* A source's folder is checked (the source itself may be a link: it
     * is copied as one); the destination itself; a check's list's folder. */
    for (uint32_t i = 0; i < n; i++) {
        folder_of(sources[i], folder, sizeof folder);
        /* (a source that is a granted folder itself: that folder) */
        const char *at = covered_by_any(grants, count, folder, goes) ? folder : sources[i];
        int e = covered_by_any(grants, count, sources[i], goes) ? granted(s, grants, count, at, goes)
                                                               : -EACCES;
        /* The source itself may be another disk's top (it may be a link:
         * copied as one, so only another disk refuses it here). */
        if (e == 0 && at != sources[i] && granted(s, grants, count, sources[i], goes) == -EXDEV)
            e = -EXDEV;
        if (e < 0) {
            *err = e;
            return e == -EACCES ? (goes ? "An item to move or delete is outside the agent's write grants."
                                        : "An item to copy is outside the agent's read grants.")
                 : e == -ELOOP  ? "An item's path goes through a link: give its real path."
                 : e == -EXDEV  ? "An item is on another disk inside the grant: that disk isn't granted."
                                : "An item's folder isn't there.";
        }
    }
    if (op == TJ_DELETE)
        return NULL;
    if (op == TJ_CHECK)
        folder_of(dest, folder, sizeof folder);
    else
        copy_text(folder, sizeof folder, dest);
    if (!covered_by_any(grants, count, folder, op != TJ_CHECK))
        copy_text(folder, sizeof folder, dest);
    int e = covered_by_any(grants, count, dest, op != TJ_CHECK)
                ? granted(s, grants, count, folder, op != TJ_CHECK) : -EACCES;
    if (e < 0) {
        *err = e;
        return e == -EACCES ? (op == TJ_CHECK ? "The checksum list is outside the agent's read grants."
                                              : "The destination is outside the agent's write grants.")
             : e == -ELOOP  ? "The destination's path goes through a link: give its real path."
             : e == -EXDEV  ? "The destination is on another disk inside the grant: that disk isn't granted."
                            : "The destination isn't there.";
    }
    return NULL;
}

/* May an agent ask for this job at all? NULL, or why not. */
static const char *agent_may_ask(struct ts_service *s, uint32_t agent,
                                 const struct tx_job_new *m, uint32_t *rule, int *err)
{
    *rule = TX_RULE_AGENT;
    *err = -EPERM;
    if (s->os->agent_folders == NULL || s->os->beneath == NULL ||
        s->os->agents_may_ask == NULL)
        return "This transfer service doesn't take agents' jobs.";
    if (!s->os->agents_may_ask(s->os->ctx))
        return "The person's setting says agents may not ask (Settings > AI and agents).";
    if (m->flags & (TJ_TRASH | TJ_RESTORE))
        return "The Trash is the person's: an agent's job can't use it.";
    uint32_t asking = 0, everyones = 0;
    for (uint32_t i = 0; i < s->job_count; i++)
        if (s->jobs[i]->state == TX_ASKING) {
            everyones++;
            asking += s->jobs[i]->agent == agent;
        }
    if (asking >= TS_ASKING_PER_AGENT) {
        *rule = TX_RULE_TOO_MANY;
        *err = -EBUSY;
        return "This agent already has 4 jobs waiting for the person's yes.";
    }
    if (everyones >= TS_ASKING_MAX) {
        *rule = TX_RULE_TOO_MANY;
        *err = -EBUSY;
        return "Agents already have 16 jobs waiting for the person's yes.";
    }
    return NULL;
}

/* An agent's job that never ran ends: denied, withdrawn, or its grants
 * no longer cover it. It had no journal; nothing was done. */
/* An agent's job against its grants as they are now (at the yes, and at
 * the agent's resume). */
static const char *grants_still_cover(struct ts_service *s, struct ts_job *job,
                                      uint32_t *rule, int *err)
{
    const char *sources[TJ_SOURCES_MAX];
    for (uint32_t i = 0; i < job->job.source_count && i < TJ_SOURCES_MAX; i++)
        sources[i] = job->job.sources[i];
    return agent_grants_cover(s, job->agent, job->op, job->job.dest, sources,
                              job->job.source_count, rule, err);
}

static void end_asking(struct ts_job *job, const char *why)
{
    if (job->job_live)
        tj_free(&job->job);
    job->job_live = false;
    job->state = TX_CANCELLED;
    copy_text(job->text, sizeof job->text, why);
}

static void do_job_new(struct ts_service *s, struct ts_client *c, const struct tx_job_new *m,
                       int attach, uint32_t agent)
{
    uint32_t rq = m->header.request;
    if (m->op < TJ_COPY || m->op > TJ_CHECK || m->conflict > TJ_SKIP ||
        (m->flags & ~TJ_FLAGS_KNOWN) != 0 || (m->flags & TJ_SWEEP) != 0 ||
        m->reserved != 0 || m->named > 1 ||
        (m->named && m->op == TJ_DELETE) || (!m->named && (m->flags & TJ_RESTORE))) {
        refuse(s, c, rq, -EINVAL, TX_RULE_BAD_MESSAGE, "Unknown operation, rule or option.");
        return;
    }
    /* Undo jobs are transferk's own, made from a job's journal (TR5): a
     * program asks with TX_UNDO, never builds one. */
    if (m->flags & TJ_UNDO) {
        refuse(s, c, rq, -EINVAL, TX_RULE_UNDO, "Undo jobs are made by asking to undo a job.");
        return;
    }
    /* A check (TR5) reads one folder against one list, and decides
     * nothing: no options. */
    if (m->op == TJ_CHECK && (m->flags != 0 || m->conflict != TJ_ASK || m->named)) {
        refuse(s, c, rq, -EINVAL, TX_RULE_BAD_MESSAGE, "A check takes no options.");
        return;
    }
    if (attach < 0) {
        refuse(s, c, rq, -EINVAL, TX_RULE_BAD_MESSAGE, "The paths are missing.");
        return;
    }
    /* A private copy first: the sender may change its memory meanwhile. */
    char *text = NULL;
    long got = s->os->read_shared(s->os->ctx, attach, TX_PATHS_MAX_BYTES, &text);
    struct tx_paths head;
    if (got < (long)sizeof head) {
        free(text);
        refuse(s, c, rq, got == -ENOMEM ? -ENOMEM : -EINVAL,
               got == -ENOMEM ? TX_RULE_NONE : TX_RULE_BAD_MESSAGE,
               got == -ENOMEM ? "Out of memory." : "The paths can't be read.");
        return;
    }
    memcpy(&head, text, sizeof head);
    size_t avail = (size_t)got - sizeof head;
    if (head.count == 0 || head.count > TJ_SOURCES_MAX || head.bytes > avail ||
        (m->op == TJ_CHECK && head.count != 1)) {
        free(text);
        refuse(s, c, rq, -EINVAL, TX_RULE_BAD_MESSAGE, "The list of paths is malformed.");
        return;
    }
    const char *p = text + sizeof head, *end = p + head.bytes;
    /* The destination, the sources, and their names after them. */
    static const char *paths[2 * TJ_SOURCES_MAX + 1];    /* (main thread only) */
    uint32_t strings = m->named ? 2 * head.count + 1 : head.count + 1;
    for (uint32_t i = 0; i < strings; i++) {
        const char *nul = memchr(p, '\0', (size_t)(end - p));
        if (nul == NULL || (size_t)(nul - p) >= TJ_PATH_MAX) {
            free(text);
            refuse(s, c, rq, -EINVAL, TX_RULE_BAD_PATH, "A path is too long or not ended.");
            return;
        }
        paths[i] = p;
        p = nul + 1;
    }
    const char *const *names = m->named ? paths + 1 + head.count : NULL;
    for (uint32_t i = 0; names != NULL && i < head.count; i++)
        if (names[i][0] != '\0' && !tj_name_ok(names[i])) {
            free(text);
            refuse(s, c, rq, -EINVAL, TX_RULE_BAD_PATH, "A name to give isn't a plain file name.");
            return;
        }
    bool to_trash = m->op == TJ_MOVE && (m->flags & TJ_TRASH);
    const char *dest = m->op == TJ_DELETE ? "/" : to_trash ? s->trash_files : paths[0];
    if ((m->flags & (TJ_TRASH | TJ_RESTORE)) && s->trash_files[0] == '\0') {
        free(text);
        refuse(s, c, rq, -ENOENT, TX_RULE_TRASH, "This account has no Trash.");
        return;
    }
    if (((m->op == TJ_DELETE || to_trash) && paths[0][0] != '\0') ||
        (m->op != TJ_DELETE && !to_trash && !tj_path_ok(dest)) ||
        (m->op == TJ_CHECK && dest[1] == '\0')) {
        free(text);
        refuse(s, c, rq, -EINVAL, TX_RULE_BAD_PATH, "The destination isn't a clean, whole path.");
        return;
    }
    if (source_folders(paths + 1, head.count) > TX_SOURCE_FOLDERS_MAX) {
        free(text);
        refuse(s, c, rq, -E2BIG, TX_RULE_FOLDERS,
               "A job's items come from at most 8 folders: start one job per folder.");
        return;
    }
    const char *trash_problem = trash_rules(s, m, dest, paths + 1, names, head.count);
    if (trash_problem != NULL) {
        free(text);
        refuse(s, c, rq, -EINVAL, TX_RULE_TRASH, trash_problem);
        return;
    }
    /* (A check's list may well be in the folder it checks.) */
    for (uint32_t i = 1; i <= head.count; i++) {
        if (m->op != TJ_DELETE && m->op != TJ_CHECK && at_or_below(dest, paths[i])) {
            free(text);
            refuse(s, c, rq, -EINVAL, TX_RULE_INTO_ITSELF,
                   "A folder can't go into itself.");
            return;
        }
    }
    if (agent != 0) {
        uint32_t rule = 0;
        int aerr = 0;
        const char *why = agent_may_ask(s, agent, m, &rule, &aerr);
        if (why == NULL)
            why = agent_grants_cover(s, agent, m->op, dest, paths + 1, head.count, &rule, &aerr);
        if (why != NULL) {
            free(text);
            refuse(s, c, rq, aerr, rule, why);
            return;
        }
    }
    if (!make_room(s, agent != 0)) {
        free(text);
        refuse(s, c, rq, -EBUSY, TX_RULE_TOO_MANY, "Too many jobs; let some finish first.");
        return;
    }
    /* A journal file with this number (made since we started, by hand)
     * is never appended to: the next free number is taken. */
    for (int tries = 0; tries < 16; tries++) {
        char *old = NULL;
        size_t old_size = 0;
        int e = s->os->journal_read(s->os->ctx, s->next_id, &old, &old_size);
        free(old);
        if (e == -ENOENT)
            break;
        s->next_id++;
    }
    struct ts_job *job = job_new(s, s->next_id);
    int err = job == NULL ? -ENOMEM
                          : tj_init(&job->job, (enum tj_op)m->op, (enum tj_conflict)m->conflict,
                                    m->flags, s->next_id, dest, true);
    if (job != NULL && err == 0)
        job->job_live = true;
    /* Who asked comes first in the journal (tj_set_who: before the
     * sources): the person, or one of their agents (TR6). */
    if (err == 0)
        err = tj_set_who(&job->job, s->uid, agent);
    for (uint32_t i = 1; err == 0 && i <= head.count; i++)
        err = tj_add_source(&job->job, paths[i]);
    for (uint32_t i = 0; err == 0 && names != NULL && i < head.count; i++)
        if (names[i][0] != '\0')
            err = tj_set_source_name(&job->job, i, names[i]);
    free(text);
    if (err == 0)
        err = job_describe(s, job);
    if (err < 0) {
        if (job != NULL)
            job_free(s, job);
        refuse(s, c, rq, err, err == -EINVAL || err == -E2BIG ? TX_RULE_BAD_PATH : TX_RULE_NONE,
               err == -EINVAL ? "A source isn't a clean, whole path (\"/\" can't be one)."
                              : "The job can't be made.");
        return;
    }
    /* An agent's job waits for the person's yes, in memory only: its
     * journal (kept in job.out) is written when it is allowed (TR6). An
     * ask that a restart loses is lost, like an agent's question. */
    if (agent != 0) {
        job->asked = true;
        job->state = TX_ASKING;
        copy_text(job->text, sizeof job->text, "Asked by an agent: it waits for your yes.");
        s->jobs[s->job_count++] = job;
        s->next_id++;
        reply(s, c, rq, 0, 0, job->id, 0, TX_RULE_NONE, NULL, -1);
        return;
    }
    /* Its journal reaches the disk before the program hears "made": a
     * job it was told about survives a crash of transferk (or a power
     * cut) from here on. */
    err = s->os->job_fs(s->os->ctx, job->id, &job->fs, &job->fs_owner);
    if (err == 0)
        err = job->fs->journal_write(job->fs->ctx, job->job.out.data, job->job.out.size);
    if (err == 0)
        err = job->fs->journal_sync(job->fs->ctx);
    tj_out_clear(&job->job);
    if (err < 0) {
        s->os->journal_remove(s->os->ctx, job->id);
        job_free(s, job);
        refuse(s, c, rq, err, TX_RULE_NONE, "The job's record can't be saved.");
        return;
    }
    job->job.on_change = mirror_change;
    job->job.change_arg = job;
    job->state = TX_QUEUED;
    s->jobs[s->job_count++] = job;
    s->next_id++;
    reply(s, c, rq, 0, 0, job->id, 0, TX_RULE_NONE, NULL, -1);
    ts_tick(s);                                 /* start it now if it may  */
}

/* The Trash's auto-delete (Settings > Storage > Trash; docs/TRANSFERS.md
 * section 17): transferk's own sweep found `names` in the Trash older than
 * the person's limit. They become one Empty-Trash job (TJ_DELETE with
 * TJ_TRASH, and TJ_SWEEP: transferk's own), journaled before it is
 * listed, and the Transfers window shows it like any other. A restart
 * drops it unfinished (load): a delete never goes on by itself after a
 * restart, and a paused one would hold up every later sweep and, resumed
 * at last, could delete a newer item of the same name (fresh review) -
 * the next sweep reads the dates again instead. Each name must be a plain
 * file name (no "/", "." or ".."): the paths are built here, directly in
 * the person's Trash, so nothing outside it can be named. */
int ts_trash_expire(struct ts_service *s, const char *const *names, uint32_t count,
                    uint64_t *job_id)
{
    if (s == NULL || names == NULL || count == 0 || count > TJ_SOURCES_MAX)
        return -EINVAL;
    if (s->trash_files[0] == '\0')
        return -ENOENT;
    for (uint32_t i = 0; i < count; i++)
        if (names[i] == NULL || !tj_name_ok(names[i]))
            return -EINVAL;
    /* One Trash job at a time is the Trash's rule anyway (trash_class);
     * a sweep while one waits would list the same items twice, or race a
     * Restore the person has just asked for. The next sweep tries again. */
    for (uint32_t i = 0; i < s->job_count; i++)
        if (!ended(s->jobs[i]) && trash_class(s->jobs[i]))
            return -EBUSY;
    if (!make_room(s, false))
        return -EBUSY;
    struct tj_job built;
    uint64_t id = next_free_id(s);
    int err = tj_init(&built, TJ_DELETE, TJ_ASK, TJ_TRASH | TJ_SWEEP, id, "/", true);
    if (err < 0)
        return err;
    err = tj_set_who(&built, s->uid, 0);
    char path[TJ_PATH_MAX];
    for (uint32_t i = 0; err == 0 && i < count; i++) {
        int n = snprintf(path, sizeof path, "%s/%s", s->trash_files, names[i]);
        err = n < 0 || (size_t)n >= sizeof path ? -ENAMETOOLONG : tj_add_source(&built, path);
    }
    if (err < 0) {
        tj_free(&built);
        return err;
    }
    err = queue_built(s, &built);           /* frees `built` either way */
    if (err < 0)
        return err;
    if (job_id != NULL)
        *job_id = id;
    ts_tick(s);                             /* start it now if it may   */
    return 0;
}

/* The person's answer to an agent's job (TX_ALLOW, TX_DENY). */
static void do_answer(struct ts_service *s, struct ts_client *c, uint16_t type,
                      const struct tx_job_ref *m, struct ts_job *job)
{
    uint32_t rq = m->header.request;
    if (job->state != TX_ASKING) {
        refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, "Only a job an agent asked for waits for a yes.");
        return;
    }
    if (type == TX_DENY) {
        end_asking(job, "You said no.");
        reply(s, c, rq, 0, 0, job->id, 0, TX_RULE_NONE, NULL, -1);
        return;
    }
    /* Again, now: a grant may have been taken back, a folder swapped for
     * a link, since the agent asked. */
    uint32_t rule = 0;
    int err = 0;
    const char *why = grants_still_cover(s, job, &rule, &err);
    if (why != NULL) {
        char text[TX_TEXT_MAX];
        snprintf(text, sizeof text, "Not started: %s", why);
        end_asking(job, text);
        refuse(s, c, rq, err, rule, why);
        return;
    }
    /* The number was taken at the ask; a file with it made since (by
     * hand, or by a program of the person's) is never appended to, nor
     * removed (fresh review of TR6). */
    char *there = NULL;
    size_t there_size = 0;
    err = s->os->journal_read(s->os->ctx, job->id, &there, &there_size);
    free(there);
    if (err != -ENOENT) {
        refuse(s, c, rq, err < 0 ? err : -EEXIST, TX_RULE_NONE,
               "A file with this job's number is in the transfers folder: it isn't started.");
        return;
    }
    err = s->os->job_fs(s->os->ctx, job->id, &job->fs, &job->fs_owner);
    if (err == 0)
        err = job->fs->journal_write(job->fs->ctx, job->job.out.data, job->job.out.size);
    if (err == 0)
        err = job->fs->journal_sync(job->fs->ctx);
    if (err < 0) {
        /* Still asking: the person may try again. */
        s->os->journal_remove(s->os->ctx, job->id);
        if (job->fs_owner != NULL)
            s->os->job_fs_free(s->os->ctx, job->fs_owner);
        job->fs = NULL;
        job->fs_owner = NULL;
        refuse(s, c, rq, err, TX_RULE_NONE, "The job's record can't be saved.");
        return;
    }
    tj_out_clear(&job->job);
    job->asked = false;
    job->job.on_change = mirror_change;
    job->job.change_arg = job;
    job->state = TX_QUEUED;
    copy_text(job->text, sizeof job->text, "");
    reply(s, c, rq, 0, 0, job->id, 0, TX_RULE_NONE, NULL, -1);
    ts_tick(s);
}

/* `agent`: who asks (0: the person's program), K1452. */
static void do_list(struct ts_service *s, struct ts_client *c, uint32_t rq, uint32_t agent)
{
    struct tx_job_record *records = calloc(s->job_count > 0 ? s->job_count : 1, sizeof *records);
    if (records == NULL) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    size_t n = 0;                       /* an agent: only what it may see */
    for (size_t i = 0; i < s->job_count; i++)
        if (agent_sees(s, agent, s->jobs[i]))
            fill_record(s, s->jobs[i], &records[n++]);
    int h = share(s, records, n * sizeof *records);
    free(records);
    if (h < 0) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    reply(s, c, rq, 0, (uint32_t)n, 0, 0, TX_RULE_NONE, NULL, h);
    s->os->close(s->os->ctx, h);
}

static void do_items(struct ts_service *s, struct ts_client *c, const struct tx_job_ref *m,
                     struct ts_job *job)
{
    uint32_t rq = m->header.request;
    lock(s);
    uint32_t total = job->aside_count;
    uint32_t from = m->from < total ? m->from : total;
    uint32_t n = total - from < TX_ITEMS_PER_CALL ? total - from : TX_ITEMS_PER_CALL;
    struct tx_item_record *copy = malloc((size_t)(n > 0 ? n : 1) * sizeof *copy);
    if (copy != NULL && n > 0)          /* (none aside: aside may be NULL) */
        memcpy(copy, job->aside + from, (size_t)n * sizeof *copy);
    unlock(s);
    if (copy == NULL) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    int h = share(s, copy, (size_t)n * sizeof *copy);
    free(copy);
    if (h < 0) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    uint32_t next = from + n < total ? from + n : 0;
    reply(s, c, rq, 0, n, job->id, next, TX_RULE_NONE, NULL, h);
    s->os->close(s->os->ctx, h);
}

/* An ended job's journal, read back (TX_SUMS, TX_LEFT): one job's is
 * kept until another is asked for or the job goes. NULL: refused. */
static const struct tj_job *ended_journal(struct ts_service *s, struct ts_client *c,
                                          uint32_t rq, struct ts_job *job, const char *not_yet)
{
    settle(s, job);
    if (!ended(job)) {
        refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, not_yet);
        return NULL;
    }
    if (s->sums_job != job->id) {
        if (s->sums_job != 0)
            tj_free(&s->sums);
        s->sums_job = 0;
        char *data = NULL;
        size_t size = 0;
        bool truncated;
        uint32_t bad;
        int err = s->os->journal_read(s->os->ctx, job->id, &data, &size);
        if (err == 0) {
            err = tj_replay(&s->sums, data, size, &truncated, &bad);
            free(data);
        }
        if (err < 0) {
            refuse(s, c, rq, err, TX_RULE_NONE, "The job's record can't be read.");
            return NULL;
        }
        s->sums_job = job->id;
    }
    return &s->sums;
}

/* TX_SUMS (TR5): an ended job's checksums, a page from item `from` on. */
static void do_sums(struct ts_service *s, struct ts_client *c, const struct tx_job_ref *m,
                    struct ts_job *job)
{
    uint32_t rq = m->header.request;
    const struct tj_job *j =
        ended_journal(s, c, rq, job, "The checksums come when the job has ended.");
    if (j == NULL)
        return;
    struct tx_sum_record *out = calloc(TX_SUMS_PER_CALL, sizeof *out);
    if (out == NULL) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    uint32_t n = 0, id = m->from;
    size_t base = strlen(j->dest) + (strcmp(j->dest, "/") == 0 ? 0 : 1);
    for (; id < j->count && n < TX_SUMS_PER_CALL; id++) {
        const uint8_t *sum = tj_sum(j, id);
        char path[TJ_PATH_MAX];
        if (sum == NULL || tu_item_path(j, id, true, path, sizeof path) < 0 ||
            strlen(path) <= base)
            continue;
        out[n].item = id;
        memcpy(out[n].sum, sum, TJ_SUM_SIZE);
        copy_text(out[n].path, sizeof out[n].path, path + base);
        n++;
    }
    /* (the next item with a sum, if any: else 0, "no more") */
    while (id < j->count && tj_sum(j, id) == NULL)
        id++;
    int h = share(s, out, (size_t)n * sizeof *out);
    free(out);
    if (h < 0) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    reply(s, c, rq, 0, n, job->id, id < j->count ? id : 0, TX_RULE_NONE, NULL, h);
    s->os->close(s->os->ctx, h);
}

/* TX_LEFT (TR5): what an ended undo left as it was, a page from item
 * `from` on, each with where it is (its source path in the undo). */
static void do_left(struct ts_service *s, struct ts_client *c, const struct tx_job_ref *m,
                    struct ts_job *job)
{
    uint32_t rq = m->header.request;
    if (!(job->flags & TJ_UNDO) && job->op != TJ_CHECK) {
        refuse(s, c, rq, -EINVAL, TX_RULE_UNDO,
               "Only an undo or a check lists files it left as they were.");
        return;
    }
    const struct tj_job *j =
        ended_journal(s, c, rq, job, "What it left is listed when the job has ended.");
    if (j == NULL)
        return;
    struct tx_item_record *out = calloc(TX_ITEMS_PER_CALL, sizeof *out);
    if (out == NULL) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
#define LEFT(id) (j->items[id].state == TJ_DONE && j->items[id].reason != TJ_REASON_NONE)
    uint32_t n = 0, id = m->from;
    for (; id < j->count && n < TX_ITEMS_PER_CALL; id++) {
        const struct tj_item *it = &j->items[id];
        if (!LEFT(id))
            continue;
        out[n] = (struct tx_item_record){ .item = id, .reason = it->reason, .kind = it->kind,
                                          .error = it->error, .size = it->size,
                                          .mtime = it->mtime };
        if (tj_source_path(j, id, out[n].path, sizeof out[n].path) < 0)
            copy_text(out[n].path, sizeof out[n].path, tj_name(j, id));
        n++;
    }
    while (id < j->count && !LEFT(id))
        id++;
#undef LEFT
    int h = share(s, out, (size_t)n * sizeof *out);
    free(out);
    if (h < 0) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    reply(s, c, rq, 0, n, job->id, id < j->count ? id : 0, TX_RULE_NONE, NULL, h);
    s->os->close(s->os->ctx, h);
}

static void do_paths(struct ts_service *s, struct ts_client *c, uint32_t rq, struct ts_job *job)
{
    size_t bytes = strlen(job->op == TJ_DELETE ? "" : job->dest) + 1;
    for (uint32_t i = 0; i < job->source_count; i++)
        bytes += strlen(job->sources[i]) + 1;
    char *buf = malloc(sizeof(struct tx_paths) + bytes);
    if (buf == NULL) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    struct tx_paths head = { .count = job->source_count, .bytes = (uint32_t)bytes };
    memcpy(buf, &head, sizeof head);
    char *p = buf + sizeof head;
    const char *dest = job->op == TJ_DELETE ? "" : job->dest;
    memcpy(p, dest, strlen(dest) + 1);
    p += strlen(dest) + 1;
    for (uint32_t i = 0; i < job->source_count; i++) {
        size_t n = strlen(job->sources[i]) + 1;
        memcpy(p, job->sources[i], n);
        p += n;
    }
    int h = share(s, buf, sizeof head + bytes);
    free(buf);
    if (h < 0) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    reply(s, c, rq, 0, job->source_count, job->id, 0, TX_RULE_NONE, NULL, h);
    s->os->close(s->os->ctx, h);
}

/* Queue a decision for a waiting file: into the inbox while the job runs
 * (taken at its next pass), else applied now. */
static int decide_one(struct ts_service *s, struct ts_job *job, uint32_t item, uint8_t decision,
                      uint8_t action)
{
    lock(s);
    if (job->inbox_count == job->inbox_cap) {
        uint32_t want = job->inbox_cap ? job->inbox_cap * 2 : 16;
        struct decision *bigger = realloc(job->inbox, (size_t)want * sizeof *bigger);
        if (bigger == NULL) {
            unlock(s);
            return -ENOMEM;
        }
        job->inbox = bigger;
        job->inbox_cap = want;
    }
    job->inbox[job->inbox_count++] = (struct decision){ item, decision, action };
    unlock(s);
    return 0;
}

/* After decisions: a job that isn't running takes them now. */
static void decisions_made(struct ts_service *s, struct ts_job *job)
{
    if (running(s, job))
        return;
    if (apply_inbox_now(s, job) && job->state == TX_WAITING)
        job->state = TX_QUEUED;
}

static bool allowed(const struct tx_item_record *r, uint8_t decision)
{
    return decision >= TJ_DECIDE_RETRY && decision <= TJ_DECIDE_MAX &&
           tp_decision_allowed((enum tj_reason)r->reason, r->kind,
                               tp_seen_kind(r->seen_kind, r->kind), (enum tj_decision)decision);
}

static void do_decide(struct ts_service *s, struct ts_client *c, const struct tx_decide *m,
                      struct ts_job *job, bool all)
{
    uint32_t rq = m->header.request;
    settle(s, job);
    if (ended(job) || !job->job_live) {
        refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, "The job has ended.");
        return;
    }
    if (m->reserved != 0 || m->reason > TJ_REASON_MAX) {
        refuse(s, c, rq, -EINVAL, TX_RULE_BAD_MESSAGE, "Unknown reason.");
        return;
    }
    /* Which files, from the mirror (under the lock: the job may run). */
    uint32_t n = 0, cap = 0;
    uint32_t *items = NULL;
    bool found = false, ok = true;
    lock(s);
    for (uint32_t i = 0; i < job->aside_count && ok; i++) {
        const struct tx_item_record *r = &job->aside[i];
        if (all ? (m->reason == 0 || r->reason == m->reason) : r->item == m->item) {
            found = true;
            if (!allowed(r, m->decision))
                continue;
            if (n == cap) {
                uint32_t want = cap ? cap * 2 : 16;
                uint32_t *bigger = realloc(items, (size_t)want * sizeof *bigger);
                if (bigger == NULL) {
                    ok = false;
                    break;
                }
                items = bigger;
                cap = want;
            }
            items[n++] = r->item;
        }
    }
    unlock(s);
    if (!ok) {
        free(items);
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    if (!all && !found) {
        free(items);
        refuse(s, c, rq, -ENOENT, TX_RULE_NO_JOB, "That file isn't waiting.");
        return;
    }
    if (!all && n == 0) {
        free(items);
        refuse(s, c, rq, -EINVAL, TX_RULE_NOT_ALLOWED,
               "That choice isn't offered for this file.");
        return;
    }
    /* At most the waiting files and a little more stay queued until the
     * job's next pass takes them: asking again and again can't fill the
     * memory. */
    lock(s);
    bool full = (uint64_t)job->inbox_count + n > (uint64_t)job->aside_count + INBOX_SLACK;
    unlock(s);
    if (full) {
        free(items);
        refuse(s, c, rq, -EBUSY, TX_RULE_NOT_NOW,
               "Earlier decisions for this job are still being taken; ask again soon.");
        return;
    }
    int err = 0;
    for (uint32_t i = 0; i < n && err == 0; i++)
        err = decide_one(s, job, items[i], m->decision, 0);
    free(items);
    decisions_made(s, job);
    if (err < 0)
        refuse(s, c, rq, err, TX_RULE_NONE, "Out of memory.");
    else
        reply(s, c, rq, 0, n, job->id, 0, TX_RULE_NONE, NULL, -1);
    ts_tick(s);
}

/* TX_FILES: a page of the job's items that pass the filter. */
static void do_files(struct ts_service *s, struct ts_client *c, const struct tx_files *m,
                     struct ts_job *job)
{
    uint32_t rq = m->header.request;
    if (m->filter > TX_FILTER_MAX || m->reserved[0] || m->reserved[1] || m->reserved[2]) {
        refuse(s, c, rq, -EINVAL, TX_RULE_BAD_MESSAGE, "Unknown filter.");
        return;
    }
    settle(s, job);
    bool tops = m->filter == TX_FILTER_TOPS;
    bool one = m->filter == TX_FILTER_ITEM;     /* `from` is an item (K931) */
    bool kept = ended(job) || !job->job_live;    /* only the kept top items */
    if (kept && !tops) {
        refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW,
               "A job that has ended keeps only its summary and the items it was given.");
        return;
    }
    if (kept && job->tops_lost) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory: the job's items weren't kept.");
        return;
    }
    size_t size = sizeof(struct tx_files_head) + TX_FILES_PER_CALL * sizeof(struct tx_file_record);
    uint8_t *buf = malloc(size);
    if (buf == NULL) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    struct tx_files_head head = { 0 };
    struct tx_file_record *out = (struct tx_file_record *)(buf + sizeof head);
    uint32_t next = 0;
    lock(s);
    uint32_t now = job->engine_ready ? te_item_now(&job->e) : TJ_NONE;
    if (!tops) {
        head.all = job->files_seen;
        head.left = job->files_left;
        head.aside = job->files_aside;
    }
    /* Rows by their index in the filtered list: a scan from the top (a
     * million items is a few milliseconds; the window asks for the rows
     * in sight, a few times a second at most). An ended job's top items
     * come from what was kept. */
    const struct ts_file *list = kept ? job->tops : job->files;
    const char *names = kept ? job->top_names : job->names;
    uint32_t total = kept ? job->tops_count : job->files_count;
    uint32_t row = 0, i = 0, from = m->from;
    if (one) {
        /* One item, found by its number: no scan, whatever rows come
         * before it (K931). Its row is 0. */
        i = from < total ? from : total;
        if (i < total)
            total = i + 1;
        from = 0;
    }
    for (; i < total; i++) {
        const struct ts_file *f = &list[i];
        uint32_t id = kept ? job->top_ids[i] : i;
        if (!f->seen || (tops && f->parent != TJ_NONE) ||
            (m->filter == TX_FILTER_LEFT && !file_left(f)) ||
            (m->filter == TX_FILTER_ASIDE && !file_aside(f)))
            continue;
        if (tops) {
            head.all++;
            head.left += file_left(f);
            head.aside += file_aside(f);
        }
        if (row++ < from || (next != 0 && tops))
            continue;
        if (head.count == TX_FILES_PER_CALL) {
            next = row - 1;             /* (> 0: at least one came before) */
            if (tops)
                continue;               /* (counting the rest)             */
            break;
        }
        struct tx_file_record *o = &out[head.count++];
        memset(o, 0, sizeof *o);
        o->item = id;
        o->parent = f->parent;
        o->top = f->top;
        o->state = f->state;
        o->kind = f->kind;
        o->done = f->done;
        o->reason = f->reason;
        o->error = f->error;
        o->later = f->later && f->state == TJ_WAITING;
        o->current = !kept && id == now;
        o->seen_kind = f->seen_kind;
        o->size = f->size;
        copy_text(o->name, sizeof o->name,
                  names + (tops && f->dest != UINT32_MAX ? f->dest : f->name));
    }
    unlock(s);
    memcpy(buf, &head, sizeof head);
    int h = share(s, buf, sizeof head + (size_t)head.count * sizeof *out);
    free(buf);
    if (h < 0) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    reply(s, c, rq, 0, head.count, job->id, next, TX_RULE_NONE, NULL, h);
    s->os->close(s->os->ctx, h);
}

/* TX_FILE_ACT: one of the person's per-file buttons. The file being
 * worked on is stopped by the engine at once; the rest go through the
 * inbox, taken before the job's next item (or now, if it doesn't run). */
static void do_file_act(struct ts_service *s, struct ts_client *c, const struct tx_file_act *m,
                        struct ts_job *job)
{
    uint32_t rq = m->header.request;
    if (m->action < TX_FILE_STOP || m->action > TX_FILE_ACTION_MAX || m->reserved[0] ||
        m->reserved[1] || m->reserved[2]) {
        refuse(s, c, rq, -EINVAL, TX_RULE_BAD_MESSAGE, "Unknown action.");
        return;
    }
    settle(s, job);
    if (ended(job) || !job->job_live) {
        refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, "The job has ended.");
        return;
    }
    lock(s);
    bool listed = job->listed;
    bool known = m->item < job->files_count && job->files[m->item].seen;
    struct ts_file f = known ? job->files[m->item] : (struct ts_file){ 0 };
    bool ready = job->running && job->engine_ready;
    uint32_t now = ready ? te_item_now(&job->e) : TJ_NONE;
    bool full = (uint64_t)job->inbox_count + 1 > (uint64_t)job->aside_count + INBOX_SLACK;
    unlock(s);
    if (!listed) {
        /* (Its files are numbered as they are found; a walk cut short is
         * done again, numbered afresh.) */
        refuse(s, c, rq, -EAGAIN, TX_RULE_NOT_NOW,
               "The job is still finding its files; ask again when it has.");
        return;
    }
    if (!known) {
        refuse(s, c, rq, -ENOENT, TX_RULE_NO_JOB, "No such file in this job.");
        return;
    }
    if (f.kind == TJ_DIR) {
        refuse(s, c, rq, -EINVAL, TX_RULE_NOT_ALLOWED,
               "A folder goes with its files: act on the files.");
        return;
    }
    const char *why = NULL;
    switch (m->action) {
    case TX_FILE_STOP:
        if (now != m->item)
            why = "Only the file being copied can be stopped.";
        break;
    case TX_FILE_SKIP:
        if (now != m->item && f.state != TJ_WAITING)
            why = f.state == TJ_ASIDE ? "It waits for you: decide what happens to it."
                                      : "That file isn't still to do.";
        break;
    case TX_FILE_LAST:
        if (now == m->item || f.state != TJ_WAITING)
            why = "Only a file still to do (not begun) can go to the end.";
        break;
    case TX_FILE_UNDO:
        if (f.state != TJ_DONE || f.done != (TJ_DONE_SKIPPED | TJ_DONE_BY_YOU))
            why = "Only a file you skipped can be taken back.";
        break;
    }
    if (why != NULL) {
        refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, why);
        return;
    }
    if ((m->action == TX_FILE_STOP || m->action == TX_FILE_SKIP) && now == m->item) {
        te_request_stop(&job->e, m->item, m->action == TX_FILE_SKIP);
        reply(s, c, rq, 0, 1, job->id, 0, TX_RULE_NONE, NULL, -1);
        return;
    }
    if (full) {
        refuse(s, c, rq, -EBUSY, TX_RULE_NOT_NOW,
               "Earlier choices for this job are still being taken; ask again soon.");
        return;
    }
    if (decide_one(s, job, m->item, 0, m->action) < 0) {
        refuse(s, c, rq, -ENOMEM, TX_RULE_NONE, "Out of memory.");
        return;
    }
    lock(s);
    if (m->action == TX_FILE_LAST && m->item < job->files_count)
        job->files[m->item].later = 1;  /* (shown; and kept for te_open) */
    bool still = job->running && job->engine_ready;
    unlock(s);
    if (still) {
        /* Before the next item; and if this file has just begun, the
         * engine may have looked already (te_item_now's contract). */
        te_request_actions(&job->e);
        if (m->action == TX_FILE_SKIP && te_item_now(&job->e) == m->item)
            te_request_stop(&job->e, m->item, true);
    } else {
        decisions_made(s, job);
    }
    reply(s, c, rq, 0, 1, job->id, 0, TX_RULE_NONE, NULL, -1);
    ts_tick(s);
}

/* Pause a running or queued job (false: it is neither). */
static bool pause_job(struct ts_service *s, struct ts_job *job, const char *text)
{
    if (running(s, job)) {
        lock(s);
        job->pause_wanted = true;           /* te_open may be clearing it */
        unlock(s);
        te_request_pause(&job->e);
    } else if (job->state == TX_QUEUED) {
        job->state = TX_PAUSED;
        job->pause_error = 0;
        copy_text(job->text, sizeof job->text, text);
    } else {
        return false;
    }
    s->os->mark_paused(s->os->ctx, job->id, true);
    return true;
}

static void do_control(struct ts_service *s, struct ts_client *c, uint16_t type,
                       const struct tx_job_ref *m, struct ts_job *job, uint32_t agent)
{
    uint32_t rq = m->header.request;
    settle(s, job);
    bool is_running = running(s, job);
    if (job->state == TX_ASKING) {
        /* Nothing has run: cancel is a no (the agent's own: withdrawn). */
        if (type == TX_CANCEL) {
            end_asking(job, agent != 0 ? "The agent withdrew it." : "You said no.");
            reply(s, c, rq, 0, 0, job->id, 0, TX_RULE_NONE, NULL, -1);
        } else {
            refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, "It waits for the person's yes.");
        }
        return;
    }
    switch (type) {
    case TX_PAUSE:
        if (!pause_job(s, job, "Paused.")) {
            refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, "Only a running or queued job pauses.");
            return;
        }
        /* What the person paused, only the person resumes (TR6). */
        if (agent == 0)
            job->person_paused = true;
        break;
    case TX_RESUME:
        if (is_running || job->state != TX_PAUSED) {
            refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, "Only a paused job resumes.");
            return;
        }
        if (agent != 0 && job->person_paused) {
            refuse(s, c, rq, -EPERM, TX_RULE_AGENT,
                   "The person paused it (or its agent was held): the person resumes it.");
            return;
        }
        if (agent != 0) {
            /* A resume is a fresh start the agent controls: its grants
             * are checked again (fresh review of TR6). */
            uint32_t rule = 0;
            int gerr = 0;
            const char *why = grants_still_cover(s, job, &rule, &gerr);
            if (why != NULL) {
                refuse(s, c, rq, gerr, rule, why);
                return;
            }
        }
        job->person_paused = false;
        job->state = TX_QUEUED;
        job->text[0] = '\0';
        job->pause_error = 0;
        s->os->mark_paused(s->os->ctx, job->id, false);
        break;
    case TX_CANCEL:
        if (ended(job)) {
            refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, "The job has ended.");
            return;
        }
        lock(s);
        job->cancel_wanted = true;          /* the worker may be reading it */
        unlock(s);
        if (is_running)
            te_request_cancel(&job->e);
        else
            start(s, job);                      /* ends it, whatever its disk */
        break;
    case TX_UNDO:
    case TX_CANCEL_REMOVE: {
        if (job->op == TJ_CHECK) {
            refuse(s, c, rq, -EINVAL, TX_RULE_UNDO,
                   "A check changes nothing: there is nothing to undo or remove.");
            return;
        }
        if (type == TX_CANCEL_REMOVE && !ended(job)) {
            /* Cancel now; the undo follows when it has stopped (job_ended). */
            lock(s);
            job->cancel_wanted = true;
            unlock(s);
            job->remove_after = true;
            if (is_running)
                te_request_cancel(&job->e);
            else
                start(s, job);
            break;
        }
        uint64_t first = 0;
        uint32_t count = 0, rule = 0;
        int err = 0;
        const char *why = make_undo(s, job, &first, &count, &err, &rule);
        if (why != NULL) {
            refuse(s, c, rq, err, rule, why);
            return;
        }
        reply(s, c, rq, 0, count, first, 0, TX_RULE_NONE, NULL, -1);
        ts_tick(s);
        return;
    }
    case TX_FORGET:
        if (!ended(job) || is_running) {
            refuse(s, c, rq, -EINVAL, TX_RULE_NOT_NOW, "Only an ended job can be forgotten.");
            return;
        }
        for (uint32_t i = 0; i < s->job_count; i++)
            if (s->jobs[i] == job) {
                s->os->journal_remove(s->os->ctx, job->id);
                uint64_t id = job->id;
                drop_job(s, i);
                reply(s, c, rq, 0, 0, id, 0, TX_RULE_NONE, NULL, -1);
                return;
            }
        return;
    }
    reply(s, c, rq, 0, 0, job->id, 0, TX_RULE_NONE, NULL, -1);
    ts_tick(s);
}

static size_t size_of(uint16_t type)
{
    switch (type) {
    case TX_HELLO:
    case TX_GOODBYE:
    case TX_LIST:       return sizeof(struct tx_header);
    case TX_JOB_NEW:    return sizeof(struct tx_job_new);
    case TX_ITEMS:
    case TX_PATHS:
    case TX_PAUSE:
    case TX_RESUME:
    case TX_CANCEL:
    case TX_FORGET:
    case TX_UNDO:
    case TX_CANCEL_REMOVE:
    case TX_SUMS:
    case TX_LEFT:
    case TX_ALLOW:
    case TX_DENY:       return sizeof(struct tx_job_ref);
    case TX_DECIDE:
    case TX_DECIDE_ALL: return sizeof(struct tx_decide);
    case TX_WATCH:      return sizeof(struct tx_watch);
    case TX_FILES:      return sizeof(struct tx_files);
    case TX_FILE_ACT:   return sizeof(struct tx_file_act);
    default:            return 0;
    }
}

static bool reads_only(uint16_t type)
{
    return type == TX_HELLO || type == TX_LIST || type == TX_ITEMS || type == TX_PATHS ||
           type == TX_WATCH || type == TX_GOODBYE || type == TX_FILES || type == TX_SUMS ||
           type == TX_LEFT;
}

/* What an agent may send beyond reading (TR6): ask for a job, and pause,
 * resume, cancel or forget its own. Deciding a file, allowing, undoing
 * are the person's. */
static bool agent_may_send(uint16_t type)
{
    /* Not TX_FORGET: what an agent did stays on record, with its undo,
     * until the person forgets it (docs/AI.md 3.1; fresh review of TR6). */
    return type == TX_JOB_NEW || type == TX_PAUSE || type == TX_RESUME || type == TX_CANCEL;
}

/* Has agent `agent` room for one more connection: fewer than
 * TX_CONNS_AGENT_ALL of its own and TX_CONNS_AGENTS of all agents'?
 * Agents' connections whose program is gone give their place back first
 * (a send to them fails). */
static bool agent_place(struct ts_service *s, uint32_t agent)
{
    for (int pass = 0; pass < 2; pass++) {
        unsigned own = 0, all = 0;
        for (int i = 0; i < TX_CLIENTS_MAX; i++) {
            if (!s->clients[i].used || s->clients[i].agent == 0)
                continue;
            all++;
            own += s->clients[i].agent == agent;
        }
        if (own < TX_CONNS_AGENT_ALL && all < TX_CONNS_AGENTS)
            return true;
        if (pass == 1)
            break;
        struct tx_header alive = { .type = TX_EV_ALIVE, .version = TX_VERSION };
        for (int i = 0; i < TX_CLIENTS_MAX; i++)
            if (s->clients[i].used && s->clients[i].agent != 0)
                send_to(s, &s->clients[i], &alive, sizeof alive, -1);
    }
    return false;
}

static void message(struct ts_service *s, const void *msg, size_t size, const struct ts_who *who,
                    int attach);

void ts_message(struct ts_service *s, const void *msg, size_t size, const struct ts_who *who,
                int attach)
{
    s->asking = *who;
    uint16_t type = 0;
    if (size >= sizeof type)
        memcpy(&type, msg, sizeof type);    /* type is the first field of every header */
    s->asking_type = type;
    message(s, msg, size, who, attach);
    memset(&s->asking, 0, sizeof s->asking);
    s->asking_type = 0;
}

static void message(struct ts_service *s, const void *msg, size_t size, const struct ts_who *who,
                    int attach)
{
    s->round++;                         /* grants read afresh (agent_sees) */
    struct tx_header h;
    if (size < sizeof h) {
        /* A shorter header: an older protocol (version 1's was 8 bytes).
         * type, version and request are the first 8 bytes in every
         * version, so a hello is told it speaks another version rather
         * than left to time out. */
        struct { uint16_t type, version; uint32_t request; } old;
        if (size >= sizeof old && attach >= 0) {
            memcpy(&old, msg, sizeof old);
            if (old.type == TX_HELLO && old.version != TX_VERSION) {
                struct ts_client tmp = { .used = true, .pid = who->pid, .port = attach };
                reply(s, &tmp, old.request, -EPROTO, 0, 0, 0, TX_RULE_BAD_MESSAGE,
                      "Another protocol version.", -1);
                if (tmp.used)
                    s->os->close(s->os->ctx, attach);
                return;
            }
        }
        s->refused++;
        goto out;
    }
    memcpy(&h, msg, sizeof h);
    if (h.reserved != 0) {
        s->refused++;                           /* malformed: no answer    */
        goto out;
    }
    if (h.type == TX_HELLO) {
        /* The program's port: the only way to answer it. */
        if (attach < 0 || size != sizeof h) {
            s->refused++;
            goto out;
        }
        struct ts_client tmp = { .used = true, .pid = who->pid, .conn = h.conn, .port = attach };
        if (who->uid != s->uid) {
            reply(s, &tmp, h.request, -EPERM, 0, 0, 0, TX_RULE_NOT_YOURS,
                  "This is another person's transfer service.", -1);
            if (tmp.used)
                s->os->close(s->os->ctx, attach);
            return;
        }
        if (h.version != TX_VERSION) {
            reply(s, &tmp, h.request, -EPROTO, 0, 0, 0, TX_RULE_BAD_MESSAGE,
                  "Another protocol version.", -1);
            if (tmp.used)
                s->os->close(s->os->ctx, attach);
            return;
        }
        struct ts_client *c = client_of(s, who->pid, h.conn);
        if (c != NULL) {
            s->os->close(s->os->ctx, c->port);  /* a new port for the same connection */
        } else {
            /* One program may have a few connections (a worker each), not
             * every place: an agent's fewer. */
            unsigned mine = 0, most = who->agent != 0 ? TX_CONNS_PER_AGENT
                                                      : TX_CONNS_PER_PROGRAM;
            for (int pass = 0; pass < 2; pass++) {
                mine = 0;
                for (int i = 0; i < TX_CLIENTS_MAX; i++)
                    mine += s->clients[i].used && s->clients[i].pid == who->pid;
                if (mine < most || pass == 1)
                    break;
                /* Its connections whose port is gone give their place
                 * back (a send to them fails), then count again. */
                struct tx_header alive = { .type = TX_EV_ALIVE, .version = TX_VERSION };
                for (int i = 0; i < TX_CLIENTS_MAX; i++)
                    if (s->clients[i].used && s->clients[i].pid == who->pid)
                        send_to(s, &s->clients[i], &alive, sizeof alive, -1);
            }
            if (mine >= most) {
                reply(s, &tmp, h.request, -EBUSY, 0, 0, 0, TX_RULE_TOO_MANY,
                      "This program has too many connections.", -1);
                if (tmp.used)
                    s->os->close(s->os->ctx, attach);
                return;
            }
            /* An agent's programs together, and all agents together, have
             * a few places only (audit 16, r3 M6): an agent with many
             * programs can't take the table from the person's Files,
             * desktop and Transfers window. */
            if (who->agent != 0 && !agent_place(s, who->agent)) {
                reply(s, &tmp, h.request, -EBUSY, 0, 0, 0, TX_RULE_TOO_MANY,
                      "Agents have too many connections to the transfer service.", -1);
                if (tmp.used)
                    s->os->close(s->os->ctx, attach);
                return;
            }
            for (int i = 0; i < TX_CLIENTS_MAX && c == NULL; i++)
                if (!s->clients[i].used)
                    c = &s->clients[i];
        }
        if (c == NULL) {
            /* Full: programs that ended without a goodbye give their
             * place back (a send to them fails). */
            struct tx_header alive = { .type = TX_EV_ALIVE, .version = TX_VERSION };
            for (int i = 0; i < TX_CLIENTS_MAX; i++)
                if (s->clients[i].used)
                    send_to(s, &s->clients[i], &alive, sizeof alive, -1);
            for (int i = 0; i < TX_CLIENTS_MAX && c == NULL; i++)
                if (!s->clients[i].used)
                    c = &s->clients[i];
            /* Still full, and the person's own program: the oldest
             * agent's connection makes way (the person always gets in). */
            if (c == NULL && who->agent == 0) {
                struct ts_client *oldest = NULL;
                for (int i = 0; i < TX_CLIENTS_MAX; i++)
                    if (s->clients[i].used && s->clients[i].agent != 0 &&
                        (oldest == NULL || s->clients[i].since < oldest->since))
                        oldest = &s->clients[i];
                if (oldest != NULL) {
                    client_drop(s, oldest);
                    c = oldest;
                }
            }
        }
        if (c == NULL) {
            reply(s, &tmp, h.request, -EBUSY, 0, 0, 0, TX_RULE_TOO_MANY,
                  "Too many programs are connected.", -1);
            if (tmp.used)
                s->os->close(s->os->ctx, attach);
            return;
        }
        *c = (struct ts_client){ .used = true, .pid = who->pid, .conn = h.conn, .port = attach,
                                 .agent = who->agent, .since = ++s->hellos };
        reply(s, c, h.request, 0, TX_VERSION, 0, 0, TX_RULE_NONE, NULL, -1);
        return;
    }
    struct ts_client *c = client_of(s, who->pid, h.conn);
    if (c == NULL) {
        s->refused++;                           /* nowhere to answer       */
        goto out;
    }
    if (who->uid != s->uid) {
        refuse(s, c, h.request, -EPERM, TX_RULE_NOT_YOURS,
               "This is another person's transfer service.");
        goto out;
    }
    size_t want = size_of(h.type);
    if (want == 0 || size != want || h.version != TX_VERSION) {
        refuse(s, c, h.request, -EINVAL, TX_RULE_BAD_MESSAGE, "Unknown or malformed request.");
        goto out;
    }
    if (who->agent != 0 && !reads_only(h.type) && !agent_may_send(h.type)) {
        refuse(s, c, h.request, -EPERM, TX_RULE_AGENT,
               "Only the person may do that (an agent may ask for a job and pause, "
               "resume or cancel its own).");
        goto out;
    }
    if (h.type == TX_GOODBYE) {
        client_drop(s, c);
        goto out;
    }
    if (h.type == TX_JOB_NEW) {
        struct tx_job_new m;
        memcpy(&m, msg, sizeof m);
        do_job_new(s, c, &m, attach, who->agent);
        goto out;
    }
    /* Who looks (K1452): the agent the kernel recorded for this message,
     * or the one its connection said hello as. */
    uint32_t looker = who->agent != 0 ? who->agent : c->agent;
    if (h.type == TX_LIST) {
        do_list(s, c, h.request, looker);
        goto out;
    }
    if (h.type == TX_WATCH) {
        struct tx_watch m;
        memcpy(&m, msg, sizeof m);
        if (m.on > TX_WATCH_MODE_MAX || m.reserved != 0) {
            refuse(s, c, h.request, -EINVAL, TX_RULE_BAD_MESSAGE, "Watch is 0, 1 or 2.");
            goto out;
        }
        c->watching = (uint8_t)m.on;
        /* Where things stand first, then the answer with how many were
         * told of how many: the watcher knows every job once the answer
         * comes, if none was lost to its full port (protocol.h). A states
         * watch is told only of jobs that haven't ended: fewer messages
         * at once. (send_to may drop c: then the rest finds it unused.) */
        uint32_t told = 0, there = 0;
        for (uint32_t i = 0; i < s->job_count && m.on != TX_WATCH_OFF && c->used; i++) {
            if ((m.on == TX_WATCH_STATES && ended(s->jobs[i])) ||
                !agent_sees(s, looker, s->jobs[i]))
                continue;
            there++;
            told += send_progress(s, s->jobs[i], c);
        }
        if (c->used)
            reply(s, c, h.request, 0, told, 0, there, TX_RULE_NONE, NULL, -1);
        goto out;
    }
    if (h.type == TX_DECIDE || h.type == TX_DECIDE_ALL) {
        struct tx_decide m;
        memcpy(&m, msg, sizeof m);
        struct ts_job *job = find_job(s, m.job);
        if (job == NULL)
            refuse(s, c, h.request, -ENOENT, TX_RULE_NO_JOB, "No such job.");
        else if (job->state == TX_ASKING)
            refuse(s, c, h.request, -EINVAL, TX_RULE_NOT_NOW, "It waits for the person's yes.");
        else
            do_decide(s, c, &m, job, h.type == TX_DECIDE_ALL);
        goto out;
    }
    if (h.type == TX_FILES || h.type == TX_FILE_ACT) {
        uint64_t id;
        memcpy(&id, (const uint8_t *)msg + sizeof h, sizeof id);
        struct ts_job *job = find_job(s, id);
        if (job == NULL) {
            refuse(s, c, h.request, -ENOENT, TX_RULE_NO_JOB, "No such job.");
        } else if (!agent_sees(s, looker, job)) {
            refuse(s, c, h.request, -EPERM, TX_RULE_GRANTS, NOT_IN_SIGHT);
        } else if (h.type == TX_FILES) {
            struct tx_files m;
            memcpy(&m, msg, sizeof m);
            do_files(s, c, &m, job);
        } else if (job->state == TX_ASKING) {
            refuse(s, c, h.request, -EINVAL, TX_RULE_NOT_NOW, "It waits for the person's yes.");
        } else {
            struct tx_file_act m;
            memcpy(&m, msg, sizeof m);
            do_file_act(s, c, &m, job);
        }
        goto out;
    }
    struct tx_job_ref m;
    memcpy(&m, msg, sizeof m);
    struct ts_job *job = find_job(s, m.job);
    if (job == NULL || m.reserved != 0) {
        refuse(s, c, h.request, job == NULL ? -ENOENT : -EINVAL,
               job == NULL ? TX_RULE_NO_JOB : TX_RULE_BAD_MESSAGE,
               job == NULL ? "No such job." : "Malformed request.");
        goto out;
    }
    /* An agent reads only what it may see (K1452) and changes only its
     * own jobs. */
    if (!agent_sees(s, looker, job)) {
        refuse(s, c, h.request, -EPERM, TX_RULE_GRANTS, NOT_IN_SIGHT);
        goto out;
    }
    if (who->agent != 0 && !reads_only(h.type) && (job->agent != who->agent || job->reloaded)) {
        refuse(s, c, h.request, -EPERM, TX_RULE_AGENT, "That job isn't this agent's.");
        goto out;
    }
    if (h.type == TX_ITEMS)
        do_items(s, c, &m, job);
    else if (h.type == TX_ALLOW || h.type == TX_DENY)
        do_answer(s, c, h.type, &m, job);
    else if (job->state == TX_ASKING && (h.type == TX_SUMS || h.type == TX_LEFT))
        refuse(s, c, h.request, -EINVAL, TX_RULE_NOT_NOW, "It waits for the person's yes.");
    else if (h.type == TX_SUMS)
        do_sums(s, c, &m, job);
    else if (h.type == TX_LEFT)
        do_left(s, c, &m, job);
    else if (h.type == TX_PATHS)
        do_paths(s, c, h.request, job);
    else
        do_control(s, c, h.type, &m, job, who->agent);
out:
    if (attach >= 0)
        s->os->close(s->os->ctx, attach);
}

/* ------------------------------------------------------------ ticks -- */

/* The person can pause or stop an agent (`agents pause`, Ctrl+Alt+Pause):
 * its programs stop in the kernel, and its jobs here with them, a few
 * times a second (TR6). A held job waits for the person to resume it. */
/* K818: do the agent's grants, as they are now, still cover its job by
 * name - every source (written, for a move or a delete), the destination
 * written (a check's list read)? The rule agent_grants_cover applies at
 * the ask, the yes and a resume, without its lookups (those cost a
 * system call per path, and run here a few times a second): a grant
 * taken away or narrowed is what this catches; a path's links and disks
 * were judged when the job was allowed. */
static bool grants_cover_by_name(const struct ts_job *job, const struct ts_grant *g,
                                 size_t count)
{
    /* (The job's own copies of its paths: the worker never changes them.) */
    bool goes = job->op == TJ_MOVE || job->op == TJ_DELETE;
    for (uint32_t i = 0; i < job->source_count; i++)
        if (!covered_by_any(g, count, job->sources[i], goes))
            return false;
    if (job->op == TJ_DELETE)
        return true;
    if (job->op != TJ_CHECK)
        return covered_by_any(g, count, job->dest, true);
    char folder[TJ_PATH_MAX];
    folder_of(job->dest, folder, sizeof folder);
    return covered_by_any(g, count, folder, false) || covered_by_any(g, count, job->dest, false);
}

/* The person can pause or stop an agent (`agents pause`, Ctrl+Alt+Pause):
 * its programs stop in the kernel, and its jobs here with them, a few
 * times a second (TR6). A held job waits for the person to resume it.
 * So does one whose grants no longer cover it (K818): the person took a
 * grant back while the job ran - the job stops at its next file, never
 * waiting for its end. */
static void hold_agents_jobs(struct ts_service *s)
{
    if (s->os->agent_folders == NULL)
        return;
    for (uint32_t i = 0; i < s->job_count; i++) {
        struct ts_job *job = s->jobs[i];
        if (job->agent == 0 || job->reloaded ||
            (job->state != TX_QUEUED && !running(s, job)))
            continue;
        static struct ts_grant grants[TS_GRANTS_MAX];   /* (main thread only) */
        size_t count = 0;
        int err = s->os->agent_folders(s->os->ctx, job->agent, grants, TS_GRANTS_MAX, &count);
        if (count > TS_GRANTS_MAX)
            count = TS_GRANTS_MAX;
        const char *why = err < 0 ? "Paused: its agent was paused or stopped."
                        : job->sources == NULL || grants_cover_by_name(job, grants, count) ? NULL
                        : "Paused: the agent's grants no longer cover this job.";
        if (why != NULL && pause_job(s, job, why))
            job->person_paused = true;
    }
}

void ts_tick(struct ts_service *s)
{
    s->round++;                         /* grants read afresh (agent_sees) */
    uint64_t now = s->os->now_ms(s->os->ctx);
    /* Threads that ended. */
    for (uint32_t i = 0; i < s->job_count; i++) {
        struct ts_job *job = s->jobs[i];
        lock(s);
        bool done = job->running && job->worker_done;
        unlock(s);
        if (done) {
            reap(s, job);
            /* reap may have dropped older ended jobs: start over. */
            i = (uint32_t)-1;
        }
    }
    /* Self-paused jobs whose disk is back or has room again. */
    if (now - s->last_resume_ms >= AUTO_RESUME_MS) {
        s->last_resume_ms = now;
        resume_when_back(s);
    }
    /* Queued jobs whose disks are free, oldest first. */
    for (uint32_t i = 0; i < s->job_count; i++) {
        struct ts_job *job = s->jobs[i];
        if (job->state != TX_QUEUED)
            continue;
        bool free_disks = true;
        for (uint32_t k = 0; k < s->job_count && free_disks; k++)
            if (s->jobs[k] != job && running(s, s->jobs[k]) && shares_disk(job, s->jobs[k]) &&
                trash_class(job) == trash_class(s->jobs[k]))
                free_disks = false;
        if (free_disks)
            start(s, job);
    }
    /* Speed, once a second, and progress to watchers: at most
     * TX_PROGRESS_HZ times a second (timed from the last paced round, so
     * ticks that messages cause can't hold it back), but a change of
     * state (waiting, paused, ended...) at once. */
    bool due = now - s->last_tick_ms >= TICK_MS - TICK_MS / 4;
    for (uint32_t i = 0; i < s->job_count; i++) {
        struct ts_job *job = s->jobs[i];
        lock(s);
        if (now - job->rate_ms >= 1000) {
            uint64_t dt = now - job->rate_ms;
            uint64_t moved = job->prog.bytes_done >= job->rate_bytes
                                 ? job->prog.bytes_done - job->rate_bytes : 0;
            uint64_t r = dt > 0 && job->rate_ms != 0 ? moved * 1000 / dt : 0;
            job->rate = job->rate == 0 ? r : (job->rate + r) / 2;
            job->rate_bytes = job->prog.bytes_done;
            job->rate_ms = now;
        }
        bool news = job->gen != job->sent_gen;
        unlock(s);
        if (job->state != job->sent_state || (news && due))
            send_progress(s, job, NULL);
    }
    if (due) {
        s->last_tick_ms = now;
        hold_agents_jobs(s);
    }
}

bool ts_busy(struct ts_service *s)
{
    for (uint32_t i = 0; i < s->job_count; i++)
        if (running(s, s->jobs[i]))
            return true;
    return false;
}

/* -------------------------------------------------------------- start -- */

static bool journal_rules_ok(const struct ts_service *s, const struct tj_job *j)
{
    uint32_t n = j->source_count;
    if (n == 0 || n > TJ_SOURCES_MAX)
        return false;
    const char *sources[TJ_SOURCES_MAX], *names[TJ_SOURCES_MAX];
    for (uint32_t i = 0; i < n; i++) {
        sources[i] = j->sources[i];
        names[i] = j->source_as != NULL ? j->source_as[i] : "";
    }
    bool to_trash = j->op == TJ_MOVE && (j->flags & TJ_TRASH);
    if ((j->flags & (TJ_TRASH | TJ_RESTORE)) && s->trash_files[0] == '\0')
        return false;
    if (to_trash && strcmp(j->dest, s->trash_files) != 0)
        return false;
    if (source_folders(sources, n) > TX_SOURCE_FOLDERS_MAX)
        return false;
    struct tx_job_new m = { .op = j->op, .conflict = j->conflict, .flags = j->flags };
    if (trash_rules(s, &m, j->dest, sources, names, n) != NULL)
        return false;
    for (uint32_t i = 0; i < n; i++)
        if (j->op != TJ_DELETE && j->op != TJ_CHECK && !to_trash &&
            at_or_below(j->dest, sources[i]))
            return false;                   /* (a check's list may be inside) */
    return true;
}

static int load(struct ts_service *s, uint64_t id, bool paused)
{
    char *data = NULL;
    size_t size = 0;
    int err = s->os->journal_read(s->os->ctx, id, &data, &size);
    if (err < 0)
        return err;
    struct ts_job *job = job_new(s, id);
    if (job == NULL) {
        free(data);
        return -ENOMEM;
    }
    bool truncated;
    uint32_t bad;
    err = tj_replay(&job->job, data, size, &truncated, &bad);
    free(data);
    if (err < 0) {
        free(job);
        return err;
    }
    job->job_live = true;
    /* The journal is in the person's own folder: one that names another
     * job or another account is not this service's. */
    if (job->job.id != id || !job->job.who_set || job->job.who_uid != s->uid) {
        job_free(s, job);
        return -EINVAL;
    }
    /* The rules a request meets, again: the journal may have been
     * planted, and a job read back runs without the person (TR4 review):
     * a Move to Trash only into the Trash, Restore and Empty Trash only
     * of items in it, nothing else into it, sources from at most 8
     * folders, no folder into itself. */
    if (!journal_rules_ok(s, &job->job)) {
        job_free(s, job);
        return -EINVAL;
    }
    /* The Trash's auto-delete, cut short: dropped, not paused (see
     * ts_trash_expire). What it deleted is gone; its stale notes go with
     * the next Trash delete (trash_tidy), and what is left is looked at
     * again - by its date, now - at the next sweep. */
    if (job->job.ended == 0 && (job->job.flags & TJ_SWEEP)) {
        if (paused)
            s->os->mark_paused(s->os->ctx, id, false);
        (void)s->os->journal_remove(s->os->ctx, id);
        if (id >= s->next_id)
            s->next_id = id + 1;        /* its number is not given again */
        job_free(s, job);
        return 0;
    }
    job->job.recording = true;
    err = job_describe(s, job);
    if (err < 0) {
        job_free(s, job);
        return err;
    }
    if (job->job.ended != 0) {
        /* A pause asked as it finished leaves a mark: an ended job has
         * nothing to pause. */
        if (paused)
            s->os->mark_paused(s->os->ctx, id, false);
        job->state = job->job.ended == TJ_END_CANCELLED ? TX_CANCELLED
                   : job->job.ended == TJ_END_FAILED    ? TX_FAILED : TX_FINISHED;
        if (job->state == TX_FAILED) {
            /* K1455: a job that failed before the restart stays failed,
             * with its error; it is not run again. */
            job->pause_error = job->job.end_error;
            copy_text(job->text, sizeof job->text,
                      "The job stopped with an error before the last restart.");
        }
        /* An agent's, ended or not, is no agent's after a restart: agent
         * numbers come again each boot (fresh review of TR6). */
        job->reloaded = job->job.who_agent != 0;
        /* An undo that ended before a restart took its put-back (TR5):
         * done now; its `undone` record says when it was done already.
         * The job is listed first, so the put-back's room counts it (the
         * fresh review: the list could take one job past TX_JOBS_MAX). */
        job->left = left_count(&job->job);
        s->jobs[s->job_count++] = job;
        if (id >= s->next_id)
            s->next_id = id + 1;
        put_back(s, job, &job->job);
        tops_keep(job);
        tj_free(&job->job);
        job->job_live = false;
        return 0;
    } else {
        job->job.on_change = mirror_change;
        job->job.change_arg = job;
        mirror_rebuild(job);
        /* A delete never goes on by itself after a restart: the person
         * resumes it (TRANSFERS.md, C4). */
        /* Nor does an agent's (TR6): the person allowed it in this
         * transferk's life, and agents last the boot (their numbers come
         * again); the person resumes it. */
        bool agents = job->job.who_agent != 0;
        job->reloaded = agents;
        if (!paused && (job->job.op == TJ_DELETE || agents)) {
            paused = true;
            s->os->mark_paused(s->os->ctx, id, true);
        }
        job->state = paused ? TX_PAUSED : TX_QUEUED;
        if (paused)
            copy_text(job->text, sizeof job->text,
                      agents ? "Paused; an agent's job waits for you after a restart."
                      : job->job.op == TJ_DELETE ? "Paused; a delete waits for you after a restart."
                                                 : "Paused.");
    }
    s->jobs[s->job_count++] = job;
    if (id >= s->next_id)
        s->next_id = id + 1;
    return 0;
}

int ts_init(struct ts_service *s, const struct ts_os *os, uint32_t uid, const char *trash_files)
{
    memset(s, 0, sizeof *s);
    s->os = os;
    s->uid = uid;
    /* The Trash's files folder ("" or NULL: none) and the Trash above it
     * (its notes are there too: nothing goes into it but by the rules). */
    if (trash_files != NULL && trash_files[0] != '\0') {
        if (!tj_path_ok(trash_files) || strcmp(trash_files, "/") == 0 ||
            strlen(trash_files) >= sizeof s->trash_files)
            return -EINVAL;
        copy_text(s->trash_files, sizeof s->trash_files, trash_files);
        copy_text(s->trash_root, sizeof s->trash_root, trash_files);
        char *slash = strrchr(s->trash_root, '/');
        if (slash == s->trash_root)
            slash[1] = '\0';
        else
            *slash = '\0';
    }
    s->next_id = 1;
    uint64_t ids[TX_JOBS_MAX];
    bool paused[TX_JOBS_MAX];
    size_t count = 0;
    uint64_t highest = 0;
    int err = os->journals(os->ctx, ids, paused, TX_JOBS_MAX, &count, &highest);
    if (err < 0)
        return err;
    if (highest >= s->next_id)
        s->next_id = highest + 1;       /* never a kept journal's number */
    /* Oldest first: the queue keeps the order they came in. */
    for (size_t i = 1; i < count; i++)
        for (size_t k = i; k > 0 && ids[k] < ids[k - 1]; k--) {
            uint64_t t = ids[k];
            ids[k] = ids[k - 1];
            ids[k - 1] = t;
            bool b = paused[k];
            paused[k] = paused[k - 1];
            paused[k - 1] = b;
        }
    for (size_t i = 0; i < count && s->job_count < TX_JOBS_MAX; i++)
        if (load(s, ids[i], paused[i]) < 0)
            s->refused++;                       /* a journal kept, not used */
    return 0;
}

void ts_stop(struct ts_service *s)
{
    for (uint32_t i = 0; i < s->job_count; i++)
        if (running(s, s->jobs[i])) {
            lock(s);
            s->jobs[i]->pause_wanted = true;    /* also one still opening */
            unlock(s);
            te_request_pause(&s->jobs[i]->e);
        }
    for (uint32_t i = 0; i < s->job_count; i++) {
        struct ts_job *job = s->jobs[i];
        if (running(s, job)) {
            s->os->thread_join(s->os->ctx, job->thread);
            lock(s);
            job->running = false;
            unlock(s);
        }
    }
    while (s->job_count > 0)
        drop_job(s, s->job_count - 1);
    if (s->sums_job != 0)
        tj_free(&s->sums);
    s->sums_job = 0;
    for (int i = 0; i < TX_CLIENTS_MAX; i++)
        if (s->clients[i].used)
            client_drop(s, &s->clients[i]);
}
