/*
 * loader.c - reading a folder on a thread of its own.
 *
 * Listing a folder is one system call per entry; on a USB stick or a
 * folder of thousands of entries that adds up to seconds, and a window
 * that doesn't paint for seconds looks dead. So main.c starts the read
 * here and, if it isn't done within a moment, keeps the event loop going
 * (painting "Reading... 1200 items", Esc to stop) until it is.
 *
 * THE JOB is shared by the two threads. Each holds one reference; the
 * last to let go frees it (and the listing, if nobody took it). So the
 * window can give up on a read that hangs on a slow disk and go on at
 * once: the reader finishes (or notices `cancel` at its next entry) and
 * cleans up after itself. The reader is detached: nobody joins it.
 *
 * `state` is also the futex the window waits on, so a finished read
 * wakes it at once instead of at its next poll.
 */
#include "files.h"

enum { JOB_RUNNING = 0, JOB_DONE = 1 };

struct folder_job {
    volatile uint32_t state;            /* JOB_RUNNING, then JOB_DONE    */
    volatile uint32_t cancel;           /* set by the window             */
    volatile uint32_t progress;         /* entries read so far           */
    uint32_t          references;       /* 2, then 1, then freed         */
    int               result;           /* listing_load's answer         */
    struct listing    listing;
    char              path[FILE_PATH_MAX];
};

static volatile uint32_t jobs_alive;

unsigned folder_jobs_alive(void)
{
    return __atomic_load_n(&jobs_alive, __ATOMIC_SEQ_CST);
}

static void release(struct folder_job *job)
{
    if (__atomic_sub_fetch(&job->references, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    listing_free(&job->listing);
    free(job);
    __atomic_sub_fetch(&jobs_alive, 1, __ATOMIC_SEQ_CST);
}

static int reader(void *argument)
{
    struct folder_job *job = argument;
    job->result = listing_load_ex(&job->listing, job->path, &job->cancel, &job->progress);
    __atomic_store_n(&job->state, JOB_DONE, __ATOMIC_RELEASE);
    futex_wake(&job->state, 1);
    release(job);
    return 0;
}

int folder_job_start(struct folder_job **out, const char *path)
{
    *out = NULL;
    struct folder_job *job = calloc(1, sizeof *job);
    if (job == NULL)
        return -ENOMEM;
    if (strlen(path) >= sizeof job->path) {
        free(job);
        return -ENAMETOOLONG;
    }
    strlcpy(job->path, path, sizeof job->path);
    job->references = 2;
    __atomic_add_fetch(&jobs_alive, 1, __ATOMIC_SEQ_CST);
    thread_t thread;
    int err = thread_create(&thread, reader, job);
    if (err < 0) {
        __atomic_sub_fetch(&jobs_alive, 1, __ATOMIC_SEQ_CST);
        free(job);
        return err;
    }
    thread_detach(thread);
    *out = job;
    return 0;
}

bool folder_job_wait(struct folder_job *job, uint64_t timeout_ms)
{
    uint64_t start = uptime_ms();
    uint64_t until = timeout_ms > UINT64_MAX - start ? UINT64_MAX : start + timeout_ms;
    while (__atomic_load_n(&job->state, __ATOMIC_ACQUIRE) == JOB_RUNNING) {
        uint64_t now = uptime_ms();
        if (now >= until)
            return false;
        /* Woken by the reader; a spurious wake or a signal just loops. */
        futex_wait(&job->state, JOB_RUNNING, until - now);
    }
    return true;
}

uint32_t folder_job_progress(const struct folder_job *job)
{
    return job->progress;
}

int folder_job_finish(struct folder_job *job, struct listing *out)
{
    folder_job_wait(job, TIMEOUT_FOREVER);
    int result = job->result;
    if (result == 0) {
        *out = job->listing;
        memset(&job->listing, 0, sizeof job->listing);
    } else {
        memset(out, 0, sizeof *out);
    }
    release(job);
    return result;
}

void folder_job_abandon(struct folder_job *job)
{
    if (job == NULL)
        return;
    __atomic_store_n(&job->cancel, 1, __ATOMIC_RELEASE);
    release(job);
}
