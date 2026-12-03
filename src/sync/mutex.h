/*
 * mutex.h - a sleeping lock ("MUTual EXclusion").
 *
 * SPINLOCK OR MUTEX?
 * Both make sure only one thread at a time is inside a piece of code. The
 * difference is what a thread does when the lock is taken:
 *   spinlock: keeps checking ("spinning") - burns CPU, but reacts instantly.
 *             Must be held only briefly; the holder may not sleep.
 *   mutex:    goes to sleep; the CPU runs other threads. The holder MAY
 *             sleep while holding it (e.g. wait for the disk).
 * Rule of thumb: spinlocks for a few instructions or for data shared with
 * interrupt handlers; mutexes for everything longer (file systems, ...).
 * Interrupt handlers can't use mutexes: they can't sleep.
 *
 * FAIRNESS
 * Waiting threads get the mutex in the order they asked (FIFO): on unlock,
 * ownership is HANDED directly to the longest waiter. A thread can never
 * "barge in" and starve the others.
 *
 * BUGS IT CATCHES (with a panic and a clear message)
 *   - locking a mutex you already hold (would wait for yourself forever)
 *   - unlocking a mutex you don't hold
 *   - locking in a place that can't sleep (interrupt handler, spinlock held)
 */
#ifndef SYNC_MUTEX_H
#define SYNC_MUTEX_H

#include <stdbool.h>
#include "sync/spinlock.h"
#include "sched/wait.h"

struct thread;

struct mutex {
    struct spinlock   lock;     /* protects the two fields below       */
    struct thread    *owner;    /* NULL when free                      */
    struct wait_queue waiters;
    const char       *name;
};

#define MUTEX_INIT(var, mutex_name) {                                        \
        .lock = SPINLOCK_INIT(mutex_name), .owner = NULL,                    \
        .waiters = WAIT_QUEUE_INIT((var).waiters, mutex_name),               \
        .name = (mutex_name) }

void mutex_init(struct mutex *m, const char *name);
void mutex_lock(struct mutex *m);
bool mutex_trylock(struct mutex *m);     /* true if we got it, never sleeps */
void mutex_unlock(struct mutex *m);
bool mutex_is_held_by_me(struct mutex *m);

#endif
