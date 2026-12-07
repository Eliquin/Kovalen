/*
 * semaphore.h - a counter that threads can wait on.
 *
 * A semaphore holds a number of "permits".
 *   semaphore_down(): take a permit; if there are none, sleep until one
 *                     becomes available.
 *   semaphore_up():   give a permit back (or add a new one), waking a
 *                     waiting thread if there is one.
 *
 * TYPICAL USES
 *   - "N of these at most": start with N permits, e.g. 4 for "at most 4
 *     threads may use the network card at once".
 *   - Signalling between threads: start with 0. A producer calls up()
 *     each time it has made something; a consumer calls down() and sleeps
 *     until there is something. Interrupt handlers may call up() - that's
 *     how a driver tells a thread "your data has arrived".
 */
#ifndef SYNC_SEMAPHORE_H
#define SYNC_SEMAPHORE_H

#include <stdint.h>
#include <stdbool.h>
#include "sync/spinlock.h"
#include "sched/wait.h"

struct semaphore {
    struct spinlock   lock;
    uint64_t          count;
    struct wait_queue waiters;
};

#define SEMAPHORE_INIT(var, initial, sem_name) {                             \
        .lock = SPINLOCK_INIT(sem_name), .count = (initial),                 \
        .waiters = WAIT_QUEUE_INIT((var).waiters, sem_name) }

void semaphore_init(struct semaphore *s, uint64_t initial_count, const char *name);

/* Take a permit, sleeping as long as needed. */
void semaphore_down(struct semaphore *s);

/* The same for a thread that sleeps until there is work: an idle wait
 * (sched/wait.h, wait_queue_wait_idle), never reported as hung. */
void semaphore_down_idle(struct semaphore *s);

/* Take a permit, sleeping at most `timeout_ms`. 0 or -ETIMEDOUT. */
int  semaphore_down_timeout(struct semaphore *s, uint64_t timeout_ms);

/* Take a permit only if one is available now. Never sleeps. */
bool semaphore_trydown(struct semaphore *s);

/* Add a permit. Never sleeps: also allowed in interrupt handlers. */
void semaphore_up(struct semaphore *s);

uint64_t semaphore_count(struct semaphore *s);

#endif
