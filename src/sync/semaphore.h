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
 * FAIRNESS: NONE PROMISED (G2c, outside review)
 * up() adds the permit and wakes the thread that has waited longest, but
 * does not reserve the permit for it. Until that thread runs, anyone may
 * take the permit - a thread calling down() or trydown() just then, or
 * the thread that called up() coming straight back ("barging"). The woken
 * thread looks again, and if the permit is gone it waits again, at the
 * END of the queue (with the same deadline: a timeout is never extended).
 * So there is no first-come-first-served order and no bound on how often
 * one waiter can lose: under a steady stream of downs and ups a waiter can
 * wait much longer than the others. That is the right trade for what
 * semaphores do here - counting free slots and signalling an event, where
 * any taker is as good as another and a reserved permit would leave it
 * idle while the woken thread is still being scheduled. The KTEST
 * semaphore_longest_wait_under_sustained_arrivals_is_bounded measures the
 * longest wait with six threads on two permits (QEMU, December 2026: 4-5
 * ms on 4 CPUs, 140-290 ms on 2, 320-400 ms on 1 CPU, where the thread
 * giving a permit back takes it again for the rest of its time slice);
 * `cpus locks` shows the longest since boot. A semaphore that must
 * be fair (a waiter that must not be overtaken) would hand the permit to
 * the woken thread, as mutex.h's handoff does: make one when something
 * needs it, with a test showing the need - not before.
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
