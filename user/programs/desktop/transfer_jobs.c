/*
 * transfer_jobs.c - the panel's list of transferk's jobs (transfer_jobs.h).
 *
 * transferk keeps at most TX_JOBS_MAX jobs and drops an ended one, without
 * a word, to make room; its events can also be lost when the desktop's
 * port is full. So the list is only ever an approximation put right by
 * each watch turned on (a "seed"): every job that hasn't ended is told
 * again, then the answer says how many were sent of how many. The rules
 * here keep a new job from being lost to a full list (TR3 review,
 * finding 2) and never forget a job because its message was lost.
 */
#include <string.h>
#ifdef TRANSFER_JOBS_HOST
#include <stdio.h>                      /* (the host test's snprintf)  */
#else
#include "kovalen.h"                    /* (Kovalen's snprintf)        */
#endif
#include "transfer_jobs.h"

bool tjobs_active_state(uint8_t state)
{
    return state == TX_QUEUED || state == TX_RUNNING || state == TX_PAUSED ||
           state == TX_WAITING || state == TX_ASKING;
}

void tjobs_seed_begin(struct tjobs *t)
{
    t->gen++;
}

static bool ended_state(uint8_t state)
{
    return state == TX_FINISHED || state == TX_FAILED || state == TX_CANCELLED;
}

/* A job told as ended that wasn't known as ended: counted once. */
static void count_end(struct tjobs *t, uint8_t state)
{
    if (state == TX_FINISHED)
        t->done.finished++;
    else if (state == TX_FAILED)
        t->done.failed++;
    else if (state == TX_CANCELLED)
        t->done.cancelled++;
}

void tjobs_told(struct tjobs *t, uint64_t job, uint8_t state)
{
    for (uint32_t i = 0; i < t->count; i++)
        if (t->jobs[i].job == job) {
            if (ended_state(state) && !ended_state(t->jobs[i].state))
                count_end(t, state);
            t->jobs[i].state = state;
            t->jobs[i].gen = t->gen;
            return;
        }
    uint32_t at = t->count;
    if (at == TX_JOBS_MAX) {
        /* An ended job's place first; else the one heard of longest ago
         * (gens only grow: the smallest is the oldest). */
        at = 0;
        for (uint32_t i = 0; i < t->count; i++) {
            if (!tjobs_active_state(t->jobs[i].state)) {
                at = i;
                break;
            }
            if (t->jobs[i].gen < t->jobs[at].gen)
                at = i;
        }
    } else {
        t->count++;
    }
    t->jobs[at].job = job;
    t->jobs[at].state = state;
    t->jobs[at].gen = t->gen;
    count_end(t, state);                /* (a job heard of only as ended) */
}

bool tjobs_seed_end(struct tjobs *t, uint32_t told, uint32_t there)
{
    if (told != there)
        return false;                   /* some were lost: forget nothing */
    uint32_t kept = 0;
    for (uint32_t i = 0; i < t->count; i++) {
        if (t->jobs[i].gen == t->gen)
            t->jobs[kept++] = t->jobs[i];
        else if (tjobs_active_state(t->jobs[i].state))
            t->done.unknown++;          /* ended, its last word lost */
    }
    bool changed = kept != t->count;
    t->count = kept;
    return changed;
}

uint32_t tjobs_active(const struct tjobs *t)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < t->count; i++)
        n += tjobs_active_state(t->jobs[i].state);
    return n;
}

bool tjobs_waiting(const struct tjobs *t)
{
    for (uint32_t i = 0; i < t->count; i++)
        if (t->jobs[i].state == TX_WAITING || t->jobs[i].state == TX_ASKING)
            return true;                /* (an agent's job waits for a yes, TR6) */
    return false;
}

void tjobs_clear(struct tjobs *t)
{
    t->count = 0;
    t->busy = false;
    memset(&t->done, 0, sizeof t->done);
}

bool tjobs_all_done(struct tjobs *t, struct tjobs_done *out)
{
    bool active = tjobs_active(t) > 0;
    const struct tjobs_done *d = &t->done;
    bool any = d->finished + d->failed + d->cancelled + d->unknown > 0;
    bool now = !active && (t->busy || any);
    if (now) {
        *out = *d;
        memset(&t->done, 0, sizeof t->done);
    }
    t->busy = active;
    /* (A job that ended while others still run is counted for the time
     * none is left.) */
    return now;
}

void tjobs_done_text(const struct tjobs_done *d, char *out, size_t size)
{
    if (size == 0)
        return;
    uint32_t all = d->finished + d->failed + d->cancelled + d->unknown;
    if (all == 0 || all == d->finished) {
        if (all <= 1)
            snprintf(out, size, "Your transfer has finished.");
        else
            snprintf(out, size, "%u transfers finished.", (unsigned)all);
        return;
    }
    const struct { uint32_t n; const char *what; } parts[] = {
        { d->finished, "finished" }, { d->failed, "failed" },
        { d->cancelled, "cancelled" }, { d->unknown, "ended" },
    };
    size_t at = 0;
    out[0] = '\0';
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        if (parts[i].n == 0 || at >= size)
            continue;
        int n = snprintf(out + at, size - at, "%s%u %s", at > 0 ? ", " : "",
                         (unsigned)parts[i].n, parts[i].what);
        if (n < 0)
            return;
        at += (size_t)n;
    }
    if (at < size)
        snprintf(out + at, size - at, d->failed > 0 ? ". Open Transfers to see why." : ".");
}
