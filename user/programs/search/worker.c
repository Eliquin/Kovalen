/*
 * worker.c - the index's slow work on a thread of its own, so the window
 * never waits for it (search.h, worker.h).
 *
 * Two jobs, one at a time:
 *   LOAD   read the saved index (persist_load) - tens of megabytes on a
 *          big disk, checked byte by byte;
 *   WALK   walk the disks into a NEW index, put it in order
 *          (index_finish) and save it (persist_save).
 * The window keeps searching the index it has meanwhile; when the job is
 * done it takes the new one (worker_take) and lets the old one go. Only
 * when it has none at all (the very first walk) does it show the one
 * being built, as it grows: then it reads it with worker_lock() held, and
 * the walk adds each batch of entries with the same lock held - the
 * reading of the disks, nearly all the time, needs no lock. While the
 * index is put in order the window doesn't look at it (the phase says
 * so, under the lock).
 */
#include "search.h"
#include "worker.h"

static struct {
    mutex_t  lock;
    thread_t thread;
    bool     started;               /* a thread to join                    */
    volatile uint32_t done;         /* the thread has finished its job     */
    volatile uint32_t cancel;
    enum worker_phase phase;        /* changed with the lock held          */
    enum worker_phase job;
    struct index building;
    struct index_options options;
    uint32_t options_hash;
    struct worker_result result;
} w = { .lock = MUTEX_INIT };

static void set_phase(enum worker_phase p)
{
    mutex_lock(&w.lock);
    w.phase = p;
    mutex_unlock(&w.lock);
}

static int run(void *unused)
{
    (void)unused;
    struct worker_result *r = &w.result;
    if (w.job == WORKER_LOADING) {
        uint32_t hash = 0;
        r->error = persist_load(&w.building, &hash, r->why, sizeof r->why);
        r->options_hash = hash;
    } else {
        w.building.lock = &w.lock;
        w.building.cancel = &w.cancel;
        index_begin(&w.building, &w.options);
        while (index_step(&w.building, 1000))
            ;
        if (__atomic_load_n(&w.cancel, __ATOMIC_RELAXED)) {
            r->error = -EINTR;
            snprintf(r->why, sizeof r->why, "stopped");
        } else {
            set_phase(WORKER_FINISHING);
            if (!index_finish(&w.building)) {
                r->error = -ENOMEM;
                snprintf(r->why, sizeof r->why, "not enough memory to put it in order");
            } else {
                set_phase(WORKER_SAVING);
                r->options_hash = w.options_hash;
                r->save_error = persist_save(&w.building, w.options_hash);
            }
        }
    }
    __atomic_store_n(&w.done, 1, __ATOMIC_RELEASE);
    return 0;
}

static bool start(enum worker_phase job)
{
    if (w.started)
        return false;
    index_free(&w.building);
    index_init(&w.building);
    memset(&w.result, 0, sizeof w.result);
    w.result.job = job;
    w.job = job;
    w.done = 0;
    w.cancel = 0;
    set_phase(job);
    /* The walk's batch of directory entries is on its stack (walk.c). */
    if (thread_create_sized(&w.thread, run, NULL, 256 * 1024) < 0) {
        set_phase(WORKER_IDLE);
        return false;
    }
    w.started = true;
    return true;
}

bool worker_load(void)
{
    return start(WORKER_LOADING);
}

bool worker_walk(const struct index_options *options)
{
    if (w.started)
        return false;
    w.options = *options;
    w.options_hash = index_options_hash(options);
    return start(WORKER_WALKING);
}

bool worker_busy(void)
{
    return w.started;
}

enum worker_phase worker_phase(void)
{
    mutex_lock(&w.lock);
    enum worker_phase p = w.started ? w.phase : WORKER_IDLE;
    mutex_unlock(&w.lock);
    return p;
}

enum worker_phase worker_job(void)
{
    return w.started ? w.job : WORKER_IDLE;
}

bool worker_done(void)
{
    return w.started && __atomic_load_n(&w.done, __ATOMIC_ACQUIRE);
}

bool worker_take(struct index *out, struct worker_result *result)
{
    if (!worker_done())
        return false;
    thread_join(w.thread, NULL);
    w.started = false;
    set_phase(WORKER_IDLE);
    *result = w.result;
    if (w.result.error == 0) {
        *out = w.building;
        out->lock = NULL;
        out->cancel = NULL;
        index_init(&w.building);
    } else {
        walk_stop(&w.building);
        index_free(&w.building);
    }
    return true;
}

void worker_cancel(void)
{
    if (!w.started)
        return;
    __atomic_store_n(&w.cancel, 1, __ATOMIC_RELAXED);
    thread_join(w.thread, NULL);
    w.started = false;
    set_phase(WORKER_IDLE);
    walk_stop(&w.building);
    index_free(&w.building);
}

struct index *worker_view_begin(void)
{
    mutex_lock(&w.lock);
    if (w.started && w.phase == WORKER_WALKING)
        return &w.building;
    mutex_unlock(&w.lock);
    return NULL;
}

void worker_view_end(void)
{
    mutex_unlock(&w.lock);
}

void worker_progress(size_t *found, char *now, size_t size)
{
    mutex_lock(&w.lock);
    *found = w.started ? w.building.files + w.building.folders : 0;
    if (now != NULL && size > 0) {
        if (w.started && w.phase == WORKER_WALKING)
            strlcpy(now, w.building.now, size);
        else
            now[0] = '\0';
    }
    mutex_unlock(&w.lock);
}
