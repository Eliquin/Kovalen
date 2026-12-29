/*
 * poll.h - waiting for the first of SEVERAL things to happen.
 *
 * THE PROBLEM
 * A wait queue (wait.h) lets a thread sleep until ONE thing happens: a
 * message on one port, or a key. A server - the desktop - must listen to
 * the keyboard AND to every program that has a window, all at once. It
 * can't sleep on twenty queues.
 *
 * THE SOLUTION
 * There is one counter, the GENERATION, and a list of sleeping pollers.
 * Whenever an object a thread might be waiting for changes state (a
 * message is queued, an input event arrives, a port dies), its code calls
 * poll_notify(key), naming the object. The generation goes up, and the
 * pollers interested in that object wake. A poller:
 *
 *     1. reads the generation             g = poll_generation()
 *     2. checks all its objects           (anything ready? return it),
 *        building its interest mask       mask |= poll_mask(key) for each
 *     3. sleeps - but only if the         poll_wait(g, mask, deadline)
 *        generation is still g
 *
 * If ANYTHING changes between 1 and 3, the generation is no longer g and
 * step 3 returns at once: no wake-up can be lost (wait.h explains that
 * trap). At worst that is a spurious return, and the poller looks again.
 *
 * WHO IS WOKEN
 * Each key is hashed to one of 64 bits; a sleeping poller wakes only for
 * notifications whose bit is in its mask. So a key press for the desktop
 * no longer wakes every program with a window (each one used to wake,
 * look at all its handles, find nothing and go back to sleep - for every
 * event in the system). Two keys sharing a bit only cause a spurious
 * wake-up, never a missed one.
 */
#ifndef SCHED_POLL_H
#define SCHED_POLL_H

#include <stdint.h>

/* The interest bit of `key` (an object address). */
uint64_t poll_mask(const void *key);

/* `key` changed state: wake the pollers interested in it. NULL: wake all
 * pollers. Safe in interrupt handlers and while holding any lock that
 * ranks above the scheduler's: it takes its own lock, then (to wake)
 * sched_wait_lock and a run queue's lock - never call it holding those. */
void poll_notify(const void *key);

/* The current generation (step 1). */
uint64_t poll_generation(void);

/* Step 3: sleep until a key in `mask` is notified, or (checked first) the
 * generation is no longer `seen`, or the tick `deadline`, or the thread is
 * killed. 0, -ETIMEDOUT or -EINTR. */
int poll_wait(uint64_t seen, uint64_t mask, uint64_t deadline);

#endif
