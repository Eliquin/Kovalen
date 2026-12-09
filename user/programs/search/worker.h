/*
 * worker.h - the index's loading and walking on a thread (worker.c).
 */
#ifndef SEARCH_WORKER_H
#define SEARCH_WORKER_H

#include "search.h"

enum worker_phase {
    WORKER_IDLE,
    WORKER_LOADING,             /* reading the saved index                */
    WORKER_WALKING,             /* walking the disks                      */
    WORKER_FINISHING,           /* putting the new index in order         */
    WORKER_SAVING,              /* writing it to ~/.search                */
};

struct worker_result {
    enum worker_phase job;      /* WORKER_LOADING or WORKER_WALKING       */
    int      error;             /* 0: the index is in worker_take's *out  */
    char     why[128];          /* the error, in words                    */
    uint32_t options_hash;      /* of the index's walk                    */
    int      save_error;        /* a walk: whether the save worked        */
};

/* Start a job; false if one is running (or no thread could be made). */
bool worker_load(void);
bool worker_walk(const struct index_options *options);
bool worker_busy(void);
enum worker_phase worker_phase(void);
enum worker_phase worker_job(void);
/* The job has finished: worker_take will return true. */
bool worker_done(void);
/* The finished job's index (moved into *out, which must be free) and
 * how it went; false while it is still running. */
bool worker_take(struct index *out, struct worker_result *result);
/* Stop the job and wait for the thread (closing the window). */
void worker_cancel(void);
/* The index being walked, to show while it grows - with the lock held
 * until worker_view_end() - or NULL (no walk, or it is being finished). */
struct index *worker_view_begin(void);
void worker_view_end(void);
/* How many entries the walk found so far, and the folder it reads. */
void worker_progress(size_t *found, char *now, size_t size);

#endif
