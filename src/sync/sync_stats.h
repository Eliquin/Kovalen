/*
 * sync_stats.h - how often the locks are contended, and what it costs
 * (G2c, PLAN.md). Read spinlock.h, mutex.h, semaphore.h and futex.h first.
 *
 * WHAT IS COUNTED
 *   spinlocks   acquisitions that found the lock taken (the slow path,
 *               spin_lock_contended), the time they waited (TSC counts:
 *               converted with the TSC's rate when shown; one wait in
 *               SYNC_TIME_EVERY is timed) and the longest of those
 *   mutexes     spins begun and spins that got the mutex (mutex.h,
 *               SPINNING), how long such a spin took (TSC counts, one in
 *               SYNC_TIME_EVERY timed: total and longest),
 *               spins given up because MUTEX_SPIN_NS ran out while the
 *               owner still ran, threads that went to sleep in the queue,
 *               and unlocks that handed the mutex straight to the first
 *               waiter (FAIRNESS)
 *   futexes     waiters queued in a bucket where a waiter on ANOTHER futex
 *               already slept (a collision: the two share a lock and a
 *               walk; exact since K458, futex.c), the longest bucket seen,
 *               and requeues that moved a waiter to another bucket
 *   semaphores  downs that slept and then got a permit, their time (ns)
 *               and the longest (not semaphore_down_idle: a worker
 *               waiting for work); apart (K458), timed downs that ran out
 *               with no permit, counted without their time. A semaphore
 *               can't tell a permit someone holds from an event not yet
 *               signalled (both are "count 0"), so the first count is
 *               "slept until a permit came" - contention, or an event
 *               that came - and is named so; a timed "wait for news, at
 *               most N s" that heard none is the second
 *
 * Spin and wait times are wall-clock from the start of the wait: a
 * spinning mutex waiter runs with preemption on, so a spin interrupted
 * or put aside (or, under QEMU, a host that paused the virtual CPU)
 * shows up as a long one - the mean is the useful figure.
 *
 * COST
 * Only slow paths count - a lock that was free costs nothing extra, so
 * the uncontended benchmarks (sched.locks) cannot move. Each CPU has its
 * own counters in its struct cpu (percpu.h), written by that CPU alone
 * with one instruction each (an interrupt on the same CPU can't fall in
 * the middle), so no cache line is shared and no atomic is needed. A
 * reader sums every CPU's with relaxed loads: a moment old, never torn.
 */
#ifndef SYNC_SYNC_STATS_H
#define SYNC_SYNC_STATS_H

#include <stdint.h>

/* Spin waits are timed one in this many (the TSC read twice, an lfence
 * each, is not free on the contended path: measured, G2c); the rest are
 * only counted. The means come from the timed ones. */
#define SYNC_TIME_EVERY 16

/* One CPU's counts (struct cpu.sync). Kept free of other headers:
 * percpu.h includes it. */
struct sync_cpu_counts {
    uint64_t spin_contended;        /* spin_lock_contended calls            */
    uint64_t spin_timed;            /* of them, timed (1 in SYNC_TIME_EVERY) */
    uint64_t spin_wait_tsc;         /* the timed ones' wait, TSC counts     */
    uint64_t spin_wait_tsc_max;     /* the longest timed one                */
    uint64_t mutex_spins;           /* spins begun (mutex.h, SPINNING)      */
    uint64_t mutex_spin_taken;      /* spun, then got it                    */
    uint64_t mutex_spin_timed;      /* of them, timed (1 in SYNC_TIME_EVERY) */
    uint64_t mutex_spin_tsc;        /* the timed ones' spin, TSC counts     */
    uint64_t mutex_spin_tsc_max;    /* ... and the longest timed one        */
    uint64_t mutex_spin_budget_out; /* gave up: MUTEX_SPIN_NS ran out       */
    uint64_t mutex_sleeps;          /* queued and slept                     */
    uint64_t mutex_handoffs;        /* unlock gave it to the first waiter   */
    uint64_t futex_waits;           /* waiters queued                       */
    uint64_t futex_collisions;      /* ... beside another futex's waiter    */
    uint64_t futex_bucket_max;      /* the longest bucket seen (waiters)    */
    uint64_t futex_requeue_moves;   /* waiters moved by FUTEX_REQUEUE       */
    uint64_t futex_requeue_cross;   /* ... of them, to another bucket       */
    uint64_t sem_waits;             /* downs that slept, then got a permit  */
    uint64_t sem_wait_ns;           /* their total wait                     */
    uint64_t sem_wait_ns_max;       /* the longest                          */
    uint64_t sem_timeouts;          /* timed downs that ran out (K458)      */
};

/* All CPUs summed (the maxima: the largest of any CPU's), with the waits
 * in nanoseconds where the TSC's rate is known (else in TSC counts:
 * tsc_hz is 0 then). */
struct sync_stats {
    struct sync_cpu_counts total;
    uint64_t tsc_hz;
    uint64_t spin_wait_ns, spin_wait_ns_max;            /* timed ones     */
    uint64_t mutex_spin_ns, mutex_spin_ns_max;          /* timed ones     */
};

void sync_stats_get(struct sync_stats *out);

/*
 * THE LONGEST SPINLOCK WAIT since boot (K527), with what made it: the
 * lock's name, where the waiter waited (a code address in the function
 * that called spin_lock), the CPU that held it when the wait began and
 * where that holder had taken it (struct spinlock's `taken_at`). The
 * Legion once showed a 4.35 ms wait with no clue whose; this names the
 * holder's code, which is what to fix or move out of the lock.
 *
 * Every wait longer than LONG_FROM_SPINS spins (spinlock.c) is a
 * candidate, timed from that point (a little short), plus the timed ones
 * in full.
 * The holder is sampled as the wait begins: with several holders in turn
 * (the lock is not fair) the first is named. Holds themselves are not
 * timed (an rdtsc on every lock and unlock); the longest wait's holder is
 * the long hold to look at.
 *
 * sync_note_spin_wait: the slow path's report (a new record is rare: a
 * relaxed compare first, then a writer flag with interrupts off and a
 * sequence count, so a reader never sees half of one).
 * sync_spin_longest_get: a copy, consistent (retried while it changes);
 * wait_ns in ns where the TSC rate is known (else TSC counts).
 * sync_spin_longest_reset: for tests only, to start from nothing.
 */
struct sync_spin_longest {
    uint64_t    wait_tsc;           /* 0: no wait recorded yet              */
    uint64_t    wait_ns;
    const char *lock_name;
    const void *waiter_at;
    const void *holder_at;          /* NULL: not known                       */
    uint32_t    waiter_cpu;
    uint32_t    holder_cpu;         /* CPU index + 1 (0: not recorded)       */
    uint64_t    at_tsc;             /* the TSC when it was recorded          */
    uint64_t    at_ms;              /* ...as uptime in ms (by _get; 0 when the
                                     * TSC rate is not known)                */
};
void sync_note_spin_wait(const char *lock_name, uint64_t wait_tsc, const void *waiter_at,
                         uint32_t holder, const void *holder_at);
void sync_spin_longest_get(struct sync_spin_longest *out);
void sync_spin_longest_reset(void);

/* TSC counts to ns at `hz` (0: returned unchanged), without overflow
 * (timer_muldiv). */
uint64_t sync_tsc_to_ns(uint64_t counts, uint64_t hz);

/* Print them (the shell's `cpus locks`, and the tests): `print` is
 * kprintf or a test's collector. Only the differences from `since`
 * when it is not NULL (a test's own share). */
void sync_stats_print(void (*print)(const char *format, ...), const struct sync_stats *since);

#endif
