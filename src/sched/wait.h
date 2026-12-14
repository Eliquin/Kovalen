/*
 * wait.h - wait queues: how a thread sleeps until something happens.
 *
 * THE IDEA
 * A thread that needs to wait (for a key press, for a lock, for another
 * thread to finish) should not burn CPU time checking again and again.
 * Instead it puts itself on a WAIT QUEUE and goes to sleep; the scheduler
 * runs other threads. When the event happens, whoever caused it (often an
 * interrupt handler) WAKES the queue, and the sleeping thread becomes
 * runnable again.
 *
 * Every other way of waiting in Kovalen - mutexes, semaphores, sleeping
 * for some milliseconds, waiting for a thread to exit, waiting for a key -
 * is built on this one mechanism.
 *
 * THE "LOST WAKE-UP" TRAP
 * The naive version has a race:
 *     if (buffer is empty)          <- thread checks: empty
 *                                   <- INTERRUPT: key arrives, wakes queue
 *                                      (nobody is on it yet!)
 *         sleep on queue            <- thread sleeps... forever
 * The check and going to sleep must be ONE step that no wake-up can come
 * between. So the rules are:
 *
 *   1. Check the condition with interrupts OFF, holding the lock that
 *      protects the condition (or just with interrupts off, if nothing
 *      else protects it).
 *   2. Call wait_queue_wait() still holding it. It queues the thread, THEN
 *      releases the lock, and switches threads - all with interrupts off,
 *      so no wake-up can slip in between.
 *   3. When it returns, the lock is held again and interrupts are still
 *      off (checked there, every time): check the condition again in a
 *      loop (being woken means "something changed", not "it's true").
 *      So the flags the caller saved with spin_lock_irqsave before the
 *      wait are still the right ones for spin_unlock_irqrestore after.
 *
 *     uint64_t flags = spin_lock_irqsave(&lock);
 *     while (buffer_empty())
 *         wait_queue_wait(&queue, &lock, WAIT_FOREVER);
 *     ... use the buffer ...
 *     spin_unlock_irqrestore(&lock, flags);
 *
 * Waking (wait_queue_wake_one/all) also requires interrupts off; interrupt
 * handlers already have them off, so they can wake queues directly.
 */
#ifndef SCHED_WAIT_H
#define SCHED_WAIT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lib/list.h"
#include "sync/spinlock.h"

struct thread;

struct wait_queue {
    struct list_node waiters;   /* threads, in the order they started waiting */
    const char      *name;      /* for debugging                              */
};

#define WAIT_QUEUE_INIT(var, queue_name) \
    { .waiters = LIST_INIT((var).waiters), .name = (queue_name) }

/* A deadline that never comes (for both kinds of deadline below). */
#define WAIT_FOREVER UINT64_MAX

void wait_queue_init(struct wait_queue *queue, const char *name);

/*
 * Sleep on `queue` until woken, or until the timer reaches the absolute
 * tick `deadline` (see timer_deadline_ms()), whichever comes first.
 * Interrupts must be OFF. If `lock` is not NULL it must be held; it is
 * released while sleeping and held again on return.
 * Returns 0 if woken, -ETIMEDOUT if the deadline passed.
 * `queue` may be NULL for a plain timed sleep (then a deadline is required).
 */
int wait_queue_wait(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline);

/*
 * The same, for a wait that is IDLE (K126, like Linux's TASK_IDLE): a
 * kernel thread sleeping until there is work, or a wait for a person or
 * for another program to finish - as long as it takes, and not hung for
 * that. Nothing but a wake or the deadline ends it, as wait_queue_wait;
 * the watchdog's hung-thread check leaves it out.
 */
int wait_queue_wait_idle(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline);

/*
 * The same, but the wait also ends - with -EINTR - when the thread is
 * asked to stop (thread_interrupt, used to kill processes) or a signal
 * arrives for it (thread_signal; the system call then returns -EINTR and
 * the program's handler runs, proc/signal.h). Use it for
 * waits that can last indefinitely on behalf of a user program: waiting
 * for a message, for a key, for a child process. Short internal waits
 * (a mutex) use the normal one.
 */
int wait_queue_wait_interruptible(struct wait_queue *queue, struct spinlock *lock,
                                  uint64_t deadline);

/*
 * The same two with a deadline in NANOSECONDS of the clock
 * (timer_uptime_ns; timer_deadline_ns() makes one), for waits that need
 * better than the millisecond: the thread is woken at the deadline by a
 * one-shot timer event (drivers/timer.c, PRECISE EVENTS), not at the next
 * tick. The millisecond versions above are these with the tick deadline
 * converted (timer_tick_deadline_to_ns), so both kinds share one timer.
 */
int wait_queue_wait_ns(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline_ns);
int wait_queue_wait_interruptible_ns(struct wait_queue *queue, struct spinlock *lock,
                                     uint64_t deadline_ns);

/*
 * Like wait_queue_wait_interruptible, but only a stop request ends it
 * early, not a signal
 * (proc/signal.h): for waits a signal must not cut short, such as a
 * suspended program waiting to be resumed.
 */
int wait_queue_wait_killable(struct wait_queue *queue, struct spinlock *lock,
                             uint64_t deadline);

/* Wake the thread that has waited longest. Returns it, or NULL if the
 * queue was empty. Interrupts must be off. */
struct thread *wait_queue_wake_one(struct wait_queue *queue);

/*
 * The same, for a waker that WAITS ITSELF right after (a request and its
 * answer, a hand-over between two threads): the woken thread is queued on
 * the waker's CPU, to run there as soon as the waker blocks - no
 * inter-processor interrupt, no CPU woken from its idle sleep (Linux's
 * WF_SYNC; PLAN.md K364). Only for that pattern: a waker that goes on
 * running keeps it waiting for its time slice to end (or until an idle
 * CPU is told at the next tick).
 */
struct thread *wait_queue_wake_one_sync(struct wait_queue *queue);

/* Wake every waiting thread; returns how many. Interrupts must be off. */
size_t wait_queue_wake_all(struct wait_queue *queue);

static inline bool wait_queue_empty(const struct wait_queue *queue)
{
    return list_empty(&queue->waiters);
}

#endif
