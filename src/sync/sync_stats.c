/*
 * sync_stats.c - the lock contention counters summed and shown. See
 * sync_stats.h; the counting itself is in spinlock.c, mutex.c, futex.c
 * and semaphore.c, on their slow paths.
 */
#include "sync/sync_stats.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/tsc.h"
#include "drivers/timer.h"
#include "lib/elf_symbols.h"
#include "lib/kprintf.h"
#include "lib/panic.h"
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

/* The longest spinlock wait (sync_stats.h, K527). `writing` keeps two
 * writers apart (taken with interrupts off, so an interrupt on the same
 * CPU can't spin on its own CPU's flag); `seq` is odd while one writes. */
static struct sync_spin_longest longest;
static uint32_t longest_writing;
static uint64_t longest_seq;

void sync_note_spin_wait(const char *lock_name, uint64_t wait_tsc, const void *waiter_at,
                         uint32_t holder, const void *holder_at)
{
    if (wait_tsc <= __atomic_load_n(&longest.wait_tsc, __ATOMIC_RELAXED))
        return;                             /* the common case: no record */
    uint64_t flags = irq_save();
    /* Another CPU writing a record: let it; if ours is longer, the next
     * long wait will be compared with its record anyway. Losing a near
     * tie is harmless; waiting here, inside a lock's slow path, is not. */
    if (__atomic_exchange_n(&longest_writing, 1, __ATOMIC_ACQUIRE) == 0) {
        if (wait_tsc > longest.wait_tsc) {
            __atomic_add_fetch(&longest_seq, 1, __ATOMIC_RELEASE);     /* odd */
            __atomic_thread_fence(__ATOMIC_RELEASE);
            longest.lock_name = lock_name;
            longest.waiter_at = waiter_at;
            longest.holder_at = holder_at;
            longest.waiter_cpu = this_cpu_index();
            longest.holder_cpu = holder;
            longest.at_tsc = tsc_read_raw();        /* when (printed as uptime) */
            __atomic_store_n(&longest.wait_tsc, wait_tsc, __ATOMIC_RELAXED);
            __atomic_add_fetch(&longest_seq, 1, __ATOMIC_RELEASE);     /* even */
        }
        __atomic_store_n(&longest_writing, 0, __ATOMIC_RELEASE);
    }
    irq_restore(flags);
}

void sync_spin_longest_get(struct sync_spin_longest *out)
{
    for (int attempt = 0;; attempt++) {
        uint64_t seq = __atomic_load_n(&longest_seq, __ATOMIC_ACQUIRE);
        if ((seq & 1) == 0) {
            out->wait_tsc = __atomic_load_n(&longest.wait_tsc, __ATOMIC_RELAXED);
            out->lock_name = __atomic_load_n(&longest.lock_name, __ATOMIC_RELAXED);
            out->waiter_at = __atomic_load_n(&longest.waiter_at, __ATOMIC_RELAXED);
            out->holder_at = __atomic_load_n(&longest.holder_at, __ATOMIC_RELAXED);
            out->waiter_cpu = __atomic_load_n(&longest.waiter_cpu, __ATOMIC_RELAXED);
            out->holder_cpu = __atomic_load_n(&longest.holder_cpu, __ATOMIC_RELAXED);
            out->at_tsc = __atomic_load_n(&longest.at_tsc, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&longest_seq, __ATOMIC_RELAXED) == seq)
                break;
        }
        /* A writer is in the middle (a few stores, interrupts off): a
         * reader retries; it can't starve, records are rare. */
        KASSERT(attempt < 1000000);
        cpu_relax();
    }
    out->wait_ns = sync_tsc_to_ns(out->wait_tsc, timer_tsc_hz());
    /* When: now's uptime minus the time since the record, so the slow path
     * that made the record needed only a TSC read. */
    out->at_ms = 0;
    if (out->wait_tsc != 0 && timer_tsc_hz() != 0) {
        /* The record may come from a CPU whose TSC is a little ahead of
         * this one's (they agree to within a few hundred counts): never
         * a negative "ago". */
        uint64_t now_tsc = tsc_read_raw();
        uint64_t ago = now_tsc > out->at_tsc ? now_tsc - out->at_tsc : 0;
        uint64_t ago_ms = sync_tsc_to_ns(ago, timer_tsc_hz()) / 1000000;
        uint64_t now_ms = timer_uptime_ms();
        out->at_ms = ago_ms < now_ms ? now_ms - ago_ms : 0;
    }
}

void sync_spin_longest_reset(void)
{
    uint64_t flags = irq_save();
    while (__atomic_exchange_n(&longest_writing, 1, __ATOMIC_ACQUIRE) != 0)
        cpu_relax();
    __atomic_add_fetch(&longest_seq, 1, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    longest.lock_name = NULL;
    longest.waiter_at = NULL;
    longest.holder_at = NULL;
    longest.waiter_cpu = 0;
    longest.holder_cpu = 0;
    __atomic_store_n(&longest.wait_tsc, 0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&longest_seq, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&longest_writing, 0, __ATOMIC_RELEASE);
    irq_restore(flags);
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
    print("  spinlocks:  %lu contended, waited %lu %s on average, longest timed %lu\n", spin,
          mean(spin_wait, spin_timed), unit, now.spin_wait_ns_max);
    struct sync_spin_longest l;
    sync_spin_longest_get(&l);
    if (l.wait_tsc != 0) {
        char waiter[96], held[96];
        elf_symbol_format(NULL, 0, (uint64_t)(uintptr_t)l.waiter_at, waiter, sizeof waiter);
        if (l.holder_at != NULL)
            elf_symbol_format(NULL, 0, (uint64_t)(uintptr_t)l.holder_at, held, sizeof held);
        else
            strlcpy(held, "?", sizeof held);
        char holder_cpu[16] = "?";
        if (l.holder_cpu != 0)
            ksnprintf(holder_cpu, sizeof holder_cpu, "%u", l.holder_cpu - 1);
        char when[40] = "";
        if (l.at_ms != 0)
            ksnprintf(when, sizeof when, " at %lu.%03lu s", l.at_ms / 1000, l.at_ms % 1000);
        print("  longest spinlock wait (any): %lu %s on \"%s\"%s: CPU %u waited in %s; "
              "CPU %s held it, taken in %s\n", l.wait_ns, unit,
              l.lock_name != NULL ? l.lock_name : "?", when, l.waiter_cpu, waiter, holder_cpu,
              held);
    }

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
