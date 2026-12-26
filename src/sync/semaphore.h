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
 *
 * FAIRNESS: FIRST COME, FIRST SERVED (K455)
 * up() with threads waiting does not add a permit anyone could take: it
 * HANDS it to the thread that has waited longest, which is taken out of
 * the line and woken already owning it (Linux's semaphore does the same,
 * kernel/locking/semaphore.c: up() sets the first waiter's `up`). So a
 * thread calling down() or trydown() while others wait - or the thread
 * that called up() coming straight back - goes to the END of the line,
 * and every waiter is served in arrival order. A timed wait that runs
 * out leaves the line; if the permit was handed to it at the same
 * moment, it keeps the permit and returns 0 (the permit is never lost).
 *
 * Before K455 the permit was only counted and the first waiter woken;
 * until it ran, anyone could take it ("barging"), and the woken thread
 * went back to the end of the queue. Measured with six threads on two
 * permits (QEMU, December 2026): the longest wait was 320-400 ms on one
 * CPU and 140-290 ms on two, and one thread got up to 7 times the turns
 * of another; the KTEST
 * semaphore_longest_wait_under_sustained_arrivals_is_bounded shows the
 * numbers now (PLAN.md K455 has both). What fairness costs: a handed
 * permit is reserved while its thread is still being scheduled, so a
 * newcomer on another CPU can't use it meanwhile. The uses here are
 * signalling (one waiter: no difference) and ACPICA's semaphores (AML
 * `Acquire`/`Wait` with time-outs, where being overtaken without bound
 * could make a wait time out). The fast paths are unchanged: a down()
 * with a permit there and an up() with nobody waiting take the lock once
 * and touch nothing else.
 */
#ifndef SYNC_SEMAPHORE_H
#define SYNC_SEMAPHORE_H

#include <stdint.h>
#include <stdbool.h>
#include "sync/spinlock.h"
#include "sched/wait.h"
#include "lib/list.h"

/* While `waiters` is not empty, `count` is 0: up() hands its permit to
 * the first waiter instead of counting it (FAIRNESS). */
struct semaphore {
    struct spinlock   lock;
    uint64_t          count;
    struct list_node  waiters;      /* struct sem_waiter, arrival order */
    const char       *name;
};

#define SEMAPHORE_INIT(var, initial, sem_name) {                             \
        .lock = SPINLOCK_INIT(sem_name), .count = (initial),                 \
        .waiters = LIST_INIT((var).waiters), .name = (sem_name) }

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
