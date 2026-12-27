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

void tjobs_told(struct tjobs *t, uint64_t job, uint8_t state)
{
    for (uint32_t i = 0; i < t->count; i++)
        if (t->jobs[i].job == job) {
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
}

bool tjobs_seed_end(struct tjobs *t, uint32_t told, uint32_t there)
{
    if (told != there)
        return false;                   /* some were lost: forget nothing */
    uint32_t kept = 0;
    for (uint32_t i = 0; i < t->count; i++)
        if (t->jobs[i].gen == t->gen)
            t->jobs[kept++] = t->jobs[i];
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
