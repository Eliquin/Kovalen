/*
 * sync_stats.c - the lock contention counters summed and shown. See
 * sync_stats.h; the counting itself is in spinlock.c, mutex.c, futex.c
 * and semaphore.c, on their slow paths.
 */
#include "sync/sync_stats.h"
#include "arch/x86_64/percpu.h"
#include "drivers/timer.h"
#include "lib/string.h"

uint64_t sync_tsc_to_ns(uint64_t counts, uint64_t hz)
{
    if (hz == 0)
        return counts;
    return timer_muldiv(counts, 1000000000u, hz);
}

/* Add one CPU's counts to `sum` (maxima: the larger). */
static void add_counts(struct sync_cpu_counts *sum, const struct sync_cpu_counts *c)
{
    const uint64_t *from = (const uint64_t *)c;
    uint64_t *to = (uint64_t *)sum;
    /* The fields are all uint64_t, in the struct's order; the maxima are
     * named so they are taken, not added. */
    _Static_assert(sizeof *c % sizeof(uint64_t) == 0, "sync counters are 64-bit words");
    for (size_t i = 0; i < sizeof *c / sizeof(uint64_t); i++) {
        uint64_t v = __atomic_load_n(&from[i], __ATOMIC_RELAXED);
        size_t at = i * sizeof(uint64_t);
        bool is_max = at == offsetof(struct sync_cpu_counts, spin_wait_tsc_max) ||
                      at == offsetof(struct sync_cpu_counts, mutex_spin_tsc_max) ||
                      at == offsetof(struct sync_cpu_counts, futex_bucket_max) ||
                      at == offsetof(struct sync_cpu_counts, sem_wait_ns_max);
        if (is_max)
            to[i] = v > to[i] ? v : to[i];
        else
            to[i] += v;
    }
}

void sync_stats_get(struct sync_stats *out)
{
    memset(out, 0, sizeof *out);
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        const struct cpu *c = cpu_at(i);
        if (c != NULL)
            add_counts(&out->total, &c->sync);
    }
    out->tsc_hz = timer_tsc_hz();
    out->spin_wait_ns = sync_tsc_to_ns(out->total.spin_wait_tsc, out->tsc_hz);
    out->spin_wait_ns_max = sync_tsc_to_ns(out->total.spin_wait_tsc_max, out->tsc_hz);
    out->mutex_spin_ns = sync_tsc_to_ns(out->total.mutex_spin_tsc, out->tsc_hz);
    out->mutex_spin_ns_max = sync_tsc_to_ns(out->total.mutex_spin_tsc_max, out->tsc_hz);
}

static uint64_t minus(uint64_t now, uint64_t then)
{
    return now >= then ? now - then : 0;
}

static uint64_t mean(uint64_t total, uint64_t count)
{
    return count != 0 ? total / count : 0;
}

void sync_stats_print(void (*print)(const char *format, ...), const struct sync_stats *since)
{
    struct sync_stats now;
    sync_stats_get(&now);
    struct sync_stats zero;
    memset(&zero, 0, sizeof zero);
    const struct sync_stats *b = since != NULL ? since : &zero;
    const struct sync_cpu_counts *n = &now.total, *o = &b->total;
    const char *unit = now.tsc_hz != 0 ? "ns" : "TSC counts";

    uint64_t spin = minus(n->spin_contended, o->spin_contended);
    uint64_t spin_timed = minus(n->spin_timed, o->spin_timed);
    uint64_t spin_wait = minus(now.spin_wait_ns, b->spin_wait_ns);
    print("Lock contention %s(sync/sync_stats.h; waits timed 1 in %u; longest: since "
          "boot):\n", since != NULL ? "in this run " : "since boot ", SYNC_TIME_EVERY);
    print("  spinlocks:  %lu contended, waited %lu %s on average, longest %lu\n", spin,
          mean(spin_wait, spin_timed), unit, now.spin_wait_ns_max);

    uint64_t taken = minus(n->mutex_spin_taken, o->mutex_spin_taken);
    uint64_t timed = minus(n->mutex_spin_timed, o->mutex_spin_timed);
    uint64_t spun = minus(now.mutex_spin_ns, b->mutex_spin_ns);
    print("  mutexes:    %lu spins, %lu took it (%lu %s on average, longest %lu), "
          "%lu out of budget (MUTEX_SPIN_NS), %lu slept, %lu handed over\n",
          minus(n->mutex_spins, o->mutex_spins), taken, mean(spun, timed), unit,
          now.mutex_spin_ns_max,
          minus(n->mutex_spin_budget_out, o->mutex_spin_budget_out),
          minus(n->mutex_sleeps, o->mutex_sleeps),
          minus(n->mutex_handoffs, o->mutex_handoffs));

    print("  futexes:    %lu waits, %lu beside another futex's waiter in a bucket, "
          "longest bucket %lu; %lu requeued (%lu to another bucket)\n",
          minus(n->futex_waits, o->futex_waits),
          minus(n->futex_collisions, o->futex_collisions), n->futex_bucket_max,
          minus(n->futex_requeue_moves, o->futex_requeue_moves),
          minus(n->futex_requeue_cross, o->futex_requeue_cross));

    uint64_t sem = minus(n->sem_waits, o->sem_waits);
    uint64_t sem_ns = minus(n->sem_wait_ns, o->sem_wait_ns);
    print("  semaphores: %lu downs slept until a permit came (held by another, or an event "
          "not yet signalled), %lu ns on average, longest %lu ns; %lu timed waits ran out\n",
          sem, mean(sem_ns, sem), n->sem_wait_ns_max,
          minus(n->sem_timeouts, o->sem_timeouts));
}
