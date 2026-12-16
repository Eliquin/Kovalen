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
 * HOW IT IS FAST (G2, December 2026, measured with `make bench
 * KBENCH=sched`, sched.parallel/mutex_*)
 * Handing the mutex to a sleeping waiter at every unlock costs a wake-up
 * and a switch - tens of microseconds - during which it belongs to a
 * thread that isn't running yet: two threads on one mutex with a short
 * critical section ran 60 times slower than one. So, as Linux's mutexes
 * do (kernel/locking/mutex.c: optimistic spinning, the handoff flag):
 *  - SPINNING: a thread that finds the mutex held by a thread RUNNING on
 *    another processor spins for up to MUTEX_SPIN_NS instead of sleeping
 *    at once: the owner most likely lets go within nanoseconds. Only the
 *    owner's processor is looked at, never the owner itself (it may have
 *    ended and its memory been reused).
 *  - UNLOCK FREES, IT DOESN'T HAND OVER (with several processors):
 *    unlocking makes the mutex free and wakes the first waiter; whoever
 *    gets there first - the waiter, a spinner, the unlocking thread
 *    itself coming back - takes it. With ONE processor unlock still
 *    hands over: a woken thread of the same level doesn't preempt the
 *    running one, so the waiter couldn't even try before the unlocker's
 *    time slice ended, and freeing would only let the unlocker take it
 *    back again and again (measured: threadtest's exiting threads fell
 *    behind until it hit its thread limit).
 *
 * FAIRNESS: BOUNDED, NOT STRICT
 * Waiters wait in order (FIFO) and stay in the list, in their place,
 * until they own the mutex. The first waiter, once woken and beaten to
 * the mutex by someone else, asks for a HANDOFF: the next unlock then
 * gives the mutex straight to it, and nobody else may take it meanwhile
 * (spinners, mutex_trylock and the unlocking thread itself see the
 * request and keep off). So taking the mutex ahead of a waiter costs that
 * waiter one round at most, never more; every later waiter gets its turn
 * as first after that. (Linux's rule is the same.)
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
#include "lib/list.h"

struct thread;

/* How long a thread spins on a mutex held by a running thread before it
 * sleeps in the queue (see SPINNING). Measured with the lock counters
 * (G2c, sync/sync_stats.h; `make bench KBENCH=sched`, sched.parallel's
 * mutex runs on 4 CPUs of QEMU, 5 boots): 96-98 % of spins got the mutex,
 * after 1.7-2.2 us on average; 0.06 % ran out of this budget. So it is
 * not what limits the mutex; it stays until a measurement on the Legion
 * says otherwise. */
#define MUTEX_SPIN_NS 50000ull

/* owner_cpu when the owner's processor isn't known: nobody spins then. */
#define MUTEX_NO_CPU 0xFFFFFFFFu

struct mutex {
    struct spinlock   lock;     /* protects the fields below (spinners
                                 * read owner, owner_cpu and handoff
                                 * without it: all accessed atomically) */
    struct thread    *owner;    /* NULL when free                      */
    uint32_t          owner_cpu;/* where the owner took it, or MUTEX_NO_CPU */
    bool              handoff;  /* the first waiter asked for it next   */
    struct list_node  waiters;  /* struct mutex_waiter, first come first */
    const char       *name;
};

#define MUTEX_INIT(var, mutex_name) {                                        \
        .lock = SPINLOCK_INIT(mutex_name), .owner = NULL,                    \
        .owner_cpu = MUTEX_NO_CPU, .handoff = false,                         \
        .waiters = LIST_INIT((var).waiters),                                 \
        .name = (mutex_name) }

void mutex_init(struct mutex *m, const char *name);
void mutex_lock(struct mutex *m);
bool mutex_trylock(struct mutex *m);     /* true if we got it, never sleeps */
void mutex_unlock(struct mutex *m);
bool mutex_is_held_by_me(struct mutex *m);

#endif
