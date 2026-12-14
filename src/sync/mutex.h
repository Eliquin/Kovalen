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
 * "barge in" past a waiting thread and starve it.
 *
 * SPINNING FIRST (G2, December 2026)
 * Handing over to a sleeping waiter costs a wake-up and a switch - tens of
 * microseconds - during which the mutex belongs to a thread that isn't
 * running yet. With a short critical section and two threads, that made
 * the mutex 70 times slower than with one (measured: `make bench
 * KBENCH=sched`, mutex_2_threads). So a thread that finds the mutex taken
 * by a thread RUNNING on another processor first spins for a moment: the
 * owner will most likely let go within nanoseconds. It takes the mutex
 * only if it is free AND nobody is queued (the hand-over above still goes
 * to a queued waiter), and it spins at most MUTEX_SPIN_NS, or until the
 * owner stops running, before it queues like everyone else. So a queued
 * waiter is still never overtaken, and a spinner waits at most a spin
 * before it is in the queue too. Linux's mutexes spin the same way
 * ("optimistic spinning", kernel/locking/mutex.c); ours is simpler: no
 * queue of spinners, and only the owner's processor is looked at, never
 * the owner itself (it may have ended and its memory been reused).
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

/* How long a thread spins on a mutex held by a running thread before it
 * sleeps in the queue (see SPINNING FIRST). */
#define MUTEX_SPIN_NS 50000ull

/* owner_cpu when the owner's processor isn't known (handed over to a
 * waiter that hasn't run yet): nobody spins then. */
#define MUTEX_NO_CPU 0xFFFFFFFFu

struct mutex {
    struct spinlock   lock;     /* protects the fields below (spinners
                                 * read owner and owner_cpu without it,
                                 * so both are accessed atomically)   */
    struct thread    *owner;    /* NULL when free                      */
    uint32_t          owner_cpu;/* where the owner took it, or MUTEX_NO_CPU */
    uint32_t          queued;   /* threads asleep in `waiters` (atomic:
                                 * spinners read it without the lock) */
    struct wait_queue waiters;
    const char       *name;
};

#define MUTEX_INIT(var, mutex_name) {                                        \
        .lock = SPINLOCK_INIT(mutex_name), .owner = NULL,                    \
        .owner_cpu = MUTEX_NO_CPU, .queued = 0,                              \
        .waiters = WAIT_QUEUE_INIT((var).waiters, mutex_name),               \
        .name = (mutex_name) }

void mutex_init(struct mutex *m, const char *name);
void mutex_lock(struct mutex *m);
bool mutex_trylock(struct mutex *m);     /* true if we got it, never sleeps */
void mutex_unlock(struct mutex *m);
bool mutex_is_held_by_me(struct mutex *m);

#endif
