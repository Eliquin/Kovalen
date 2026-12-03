/*
 * poll.h - waiting for the first of SEVERAL things to happen.
 *
 * THE PROBLEM
 * A wait queue (wait.h) lets a thread sleep until ONE thing happens: a
 * message on one port, or a key. A server - the desktop - must listen to
 * the keyboard AND to every program that has a window, all at once. It
 * can't sleep on twenty queues.
 *
 * THE SOLUTION (the simplest one that is correct)
 * There is one shared "something changed" queue and a counter, the
 * GENERATION. Whenever any object a thread might be waiting for changes
 * state (a message is queued, an input event arrives, a port dies), its
 * code calls poll_notify(): the generation goes up and every poller wakes.
 * A poller then:
 *
 *     1. reads the generation             g = poll_generation()
 *     2. checks all its objects           (anything ready? return it)
 *     3. sleeps - but only if the         poll_wait(g, deadline)
 *        generation is still g
 *
 * If something changes between 1 and 3, the generation is no longer g
 * and step 3 returns at once: no wake-up can be lost (wait.h explains
 * that trap). Waking every poller for every event is wasteful in a big
 * system - Linux keeps a list of pollers on each object instead - but
 * here there are only one or two pollers (the desktop), and this is easy
 * to get right.
 */
#ifndef SCHED_POLL_H
#define SCHED_POLL_H

#include <stdint.h>

/* Something changed: wake every poller. Safe in interrupt handlers and
 * while holding any spinlock (it takes only its own, innermost lock). */
void poll_notify(void);

/* The current generation (step 1). */
uint64_t poll_generation(void);

/* Step 3: sleep until the generation is no longer `seen`, or the tick
 * `deadline`, or the thread is killed. 0, -ETIMEDOUT or -EINTR. */
int poll_wait(uint64_t seen, uint64_t deadline);

#endif
