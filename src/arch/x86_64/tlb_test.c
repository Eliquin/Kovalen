/*
 * tlb_test.c - TLB shootdowns at idle and lazy CPUs (PLAN.md K254;
 * tlb.h, "LAZY CPUS"). Run with TEST_SMP=4 or more: on one CPU there is
 * nobody to tell, and the tests only say so.
 *
 *   tlb_idle_cpus_are_not_woken_by_kernel_unmaps
 *       the measurement for the record: with kernel memory freed every few
 *       milliseconds (as ACPI and the System Monitor did on the Legion at
 *       idle), how many shootdown interrupts the sleeping CPUs take - first
 *       with lazy CPUs off (as before K254), then on - and that "on" stays
 *       under a bound;
 *   tlb_kernel_unmap_stress_with_readers_on_other_cpus
 *       one thread maps and unmaps kernel memory while threads on the other
 *       CPUs read it - some spinning (they get the interrupt), some
 *       sleeping in between (they are lazy, and catch up on waking). Freed
 *       blocks wait for a batched flush (vmm.c, "DEFERRED FREES", K355):
 *       a read of freed memory may find the old data only until that
 *       flush, never after it; and a live block - whose address may be a
 *       freed one's, reused after a flush - always reads its own data;
 *   tlb_lazy_note_during_the_wake_up_flush_is_not_lost
 *       the lazy word's protocol step by step, with a note arriving during
 *       the waking CPU's flush: it must flush again (G3 review).
 *
 * Like smp_test.c: every test joins its threads before it checks anything.
 */
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/probe.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/tlb.h"
#include "arch/x86_64/cpu_idle.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

static uint32_t online_count(void)
{
    uint32_t n = 0;
    for (uint64_t online = smp_online_cpus(); online != 0; online &= online - 1)
        n++;
    return n;
}

/* Every CPU's counters, summed. */
struct tlb_sample {
    uint64_t served;            /* shootdown requests served (interrupts) */
    uint64_t ipis;              /* every interrupt from another CPU       */
    uint64_t lazy_flushes;
    uint64_t sleeps, slept_ns;  /* idle sleeps of all CPUs (cpu_idle.c)    */
    struct tlb_cause_counts kernel_free;
    uint64_t ms;
};

static void sample(struct tlb_sample *s)
{
    s->served = s->ipis = s->sleeps = s->slept_ns = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !c->online)
            continue;
        s->served += c->shootdowns;
        s->ipis += c->ipis_received;
        uint64_t sleeps, ns;
        cpu_idle_cpu_totals(i, &sleeps, &ns);
        s->sleeps += sleeps;
        s->slept_ns += ns;
    }
    struct tlb_cause_counts all[TLB_CAUSES];
    tlb_stats_total(all, &s->lazy_flushes);
    s->kernel_free = all[TLB_CAUSE_KERNEL_FREE];
    s->ms = timer_uptime_ms();
}

/* Wake every other CPU once, so each goes back to sleep under the lazy
 * setting just chosen (a CPU asleep since before keeps its old state
 * until it wakes, and an idle CPU may sleep for a second). */
static void rewake_others(void)
{
    uint32_t me = this_cpu_index();
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (i != me && ((smp_online_cpus() >> i) & 1))
            smp_kick(i);
    thread_sleep_ms(20);
}

/* ------------------------------------------------- the measurement -- */

struct idle_result {
    uint64_t changes;           /* kernel frees that had others to tell */
    uint64_t served_per_s;      /* shootdown interrupts served, all CPUs */
    uint64_t ipis_per_s;
    uint64_t fanout_x100;       /* CPUs interrupted per change, x100     */
    uint64_t deferred, forced, lazy_flushes;
    uint64_t average_sleep_us;  /* how long idle CPUs really slept       */
};

/*
 * For `ms` milliseconds: free a page of kernel memory every 2 ms (when
 * `churn`), sleeping in between - so this CPU idles too and every other
 * CPU has nothing to do. With churn off: the machine at idle as it is.
 */
static void measure(bool churn, uint64_t ms, struct idle_result *r)
{
    struct tlb_sample a, b;
    sample(&a);
    uint64_t end = a.ms + ms;
    while (timer_uptime_ms() < end) {
        if (churn) {
            uint64_t *p = vmm_alloc(1, VMM_WRITE);
            if (p != NULL) {
                *p = 1;
                vmm_free(p, 1);
                /* One shootdown per free, as before frees were batched
                 * (K355): this measures how the shootdown reaches
                 * sleeping CPUs, not how often there is one. */
                vmm_kva_purge();
            }
        }
        thread_sleep_ms(2);
    }
    sample(&b);
    uint64_t took = b.ms - a.ms ? b.ms - a.ms : 1;
    r->changes = b.kernel_free.remote - a.kernel_free.remote;
    r->served_per_s = (b.served - a.served) * 1000 / took;
    r->ipis_per_s = (b.ipis - a.ipis) * 1000 / took;
    r->fanout_x100 = r->changes ? (b.kernel_free.ipis - a.kernel_free.ipis) * 100 / r->changes
                                : 0;
    r->deferred = b.kernel_free.deferred - a.kernel_free.deferred;
    r->forced = b.kernel_free.forced - a.kernel_free.forced;
    r->lazy_flushes = b.lazy_flushes - a.lazy_flushes;
    uint64_t sleeps = b.sleeps - a.sleeps;
    r->average_sleep_us = sleeps ? (b.slept_ns - a.slept_ns) / sleeps / 1000 : 0;
}

static void report(const char *what, const struct idle_result *r)
{
    kprintf("\n      %s: %lu shootdown interrupts/s (all interrupts %lu/s); %lu kernel frees "
            "told others, %lu.%02lu CPUs interrupted each; %lu notes to sleeping CPUs, "
            "%lu forced, %lu catch-up flushes; average sleep %lu us", what, r->served_per_s,
            r->ipis_per_s, r->changes, r->fanout_x100 / 100, r->fanout_x100 % 100, r->deferred,
            r->forced, r->lazy_flushes, r->average_sleep_us);
}

KTEST(tlb_idle_cpus_are_not_woken_by_kernel_unmaps)
{
    uint32_t cpus = online_count();
    if (cpus < 2) {
        kprintf("\n      one CPU: no shootdowns to measure (TEST_SMP=4)\n      ");
        return;
    }
    bool was = tlb_lazy_allowed;
    struct idle_result eager_idle, eager, lazy_idle, lazy;

    /* As before K254: every shootdown interrupts every other CPU. */
    tlb_lazy_allow(false);
    rewake_others();
    measure(false, 1000, &eager_idle);
    measure(true, 1000, &eager);

    tlb_lazy_allow(true);
    rewake_others();
    measure(false, 1000, &lazy_idle);
    measure(true, 1000, &lazy);
    tlb_lazy_allow(was);

    kprintf("\n      %u CPUs", cpus);
    report("idle, lazy off", &eager_idle);
    report("idle, lazy on ", &lazy_idle);
    report("a kernel free every 2 ms, lazy off", &eager);
    report("a kernel free every 2 ms, lazy on ", &lazy);
    kprintf("\n      ");

    /* The churn really reached the other CPUs both times. */
    KCHECK(eager.changes >= 50);
    KCHECK(lazy.changes >= 50);
    /* Lazy off: each change interrupts about every other CPU (all are
     * holders of kernel translations). Generous: QEMU may hold one back. */
    KCHECK(eager.fanout_x100 * 2 >= (uint64_t)(cpus - 1) * 100);
    /* Lazy on: the sleeping ones get a note instead. Only a CPU that is
     * awake at that moment (a kernel thread, the timer's work) is
     * interrupted: at most a quarter of the others per change, on
     * average, and far fewer interrupts than without. */
    KCHECK(lazy.deferred > 0);
    KCHECK(lazy.lazy_flushes > 0);
    /* The bounds only where idle CPUs really sleep: QEMU's MWAIT
     * (TEST_CPU=max) returns at once when there are several CPUs, so they
     * spin through the idle loop - awake most of the time, and rightly
     * interrupted then. */
    if (lazy.average_sleep_us < 100) {
        kprintf("(idle CPUs do not really sleep here - average %lu us: bounds not "
                "checked)\n      ", lazy.average_sleep_us);
        return;
    }
    KCHECK(lazy.fanout_x100 * 4 <= (uint64_t)(cpus - 1) * 100);
    KCHECK(lazy.served_per_s * 4 <= eager.served_per_s);
    /* The bound at idle with churn: fewer than 25 shootdown interrupts a
     * second for ~500 changes (lazy off: about 500 x (cpus - 1)). */
    KCHECK(lazy.served_per_s < 25 * (uint64_t)(cpus - 1));
}

/* --------------------------------------------------- the stress test -- */

#define STRESS_ROUNDS   400
#define STRESS_READERS  7
#define STRESS_MAGIC    0x5354414C45544C42ull  /* "STALETLB" */

static volatile uint64_t *volatile cur_block;
static volatile uint64_t cur_pages;
static volatile uint64_t cur_round;     /* published last                */
static volatile uint64_t freed_round;   /* vmm_free of that round returned */
/* For the round just freed: was it flushed at once (vmm_kva_purge), and
 * how many purges had finished when vmm_free returned. */
static volatile bool     freed_flushed;
static volatile uint64_t freed_purges;
static volatile uint64_t waiting_reads; /* old data before the flush: allowed */
static volatile uint32_t cached, checked;
static volatile bool stress_stop;
static volatile uint64_t stale_reads, bad_live_reads, faulted_reads, other_reads;

/* The word a round's readers read: in one page of the block, chosen by
 * the round, so blocks of many pages are read at different pages. */
static volatile uint64_t *word_of(volatile uint64_t *block, uint64_t pages, uint64_t round)
{
    return (volatile uint64_t *)((uintptr_t)block + (round % pages) * PAGE_SIZE);
}

static uint64_t purges_now(void)
{
    struct vmm_stats stats;
    vmm_get_stats(&stats);
    return stats.kva_purges;
}

static int stress_reader(void *argument)
{
    uintptr_t id = (uintptr_t)argument;
    uint64_t last = 0;
    while (!__atomic_load_n(&stress_stop, __ATOMIC_ACQUIRE)) {
        uint64_t round = __atomic_load_n(&cur_round, __ATOMIC_ACQUIRE);
        if (round == last) {
            cpu_relax();
            continue;
        }
        volatile uint64_t *word = word_of(cur_block, cur_pages, round);
        uint64_t value = 0;
        /* Live: must read this round's magic (and cache the translation). */
        if (probe_read_u64((const void *)word, &value) != 0 || value != (STRESS_MAGIC ^ round))
            __atomic_add_fetch(&bad_live_reads, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&cached, 1, __ATOMIC_ACQ_REL);

        /* Even rounds, and every reader but the first: sleep while the
         * block is freed - this CPU idles, lazily, with the translation
         * in its TLB. Odd rounds: stay awake (the interrupt path). */
        if ((round & 1) == 0 && id != 0)
            thread_sleep_ms(3);
        while (__atomic_load_n(&freed_round, __ATOMIC_ACQUIRE) < round)
            cpu_relax();

        /* Freed: the read must fault, or find whatever is there now (the
         * address given out again) - never the old magic once the block's
         * batched flush has run. Without a flush at once, one has surely
         * covered the block when two more purges have finished: the one
         * running while it was freed may have taken the list before. */
        uint64_t purges_before = purges_now();
        value = 0;
        if (probe_read_u64((const void *)word, &value) != 0)
            __atomic_add_fetch(&faulted_reads, 1, __ATOMIC_RELAXED);
        else if (value != (STRESS_MAGIC ^ round))
            __atomic_add_fetch(&other_reads, 1, __ATOMIC_RELAXED);
        else if (!freed_flushed && purges_before < freed_purges + 2)
            __atomic_add_fetch(&waiting_reads, 1, __ATOMIC_RELAXED);
        else
            __atomic_add_fetch(&stale_reads, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&checked, 1, __ATOMIC_ACQ_REL);
        last = round;
    }
    return 0;
}

/* Wait (sleeping a little) until *counter == want; false after 5 s. */
static bool wait_for(volatile uint32_t *counter, uint32_t want)
{
    uint64_t end = timer_uptime_ms() + 5000;
    while (__atomic_load_n(counter, __ATOMIC_ACQUIRE) < want) {
        if (timer_uptime_ms() > end)
            return false;
        cpu_relax();
    }
    return true;
}

KTEST(tlb_kernel_unmap_stress_with_readers_on_other_cpus)
{
    uint32_t cpus = online_count();
    if (cpus < 2) {
        kprintf("\n      one CPU: nobody to read on another one (TEST_SMP=4)\n      ");
        return;
    }
    uint32_t readers = cpus - 1 < STRESS_READERS ? cpus - 1 : STRESS_READERS;
    /* 1 page; 3; 40 (more than TLB_FULL_FLUSH_PAGES: whole flushes); 70
     * (more than one unmap batch: two shootdowns). */
    static const uint64_t sizes[] = { 1, 3, 1, 40, 1, 70 };
    struct tlb_sample a, b;
    sample(&a);

    cur_round = freed_round = 0;
    cached = checked = 0;
    stress_stop = false;
    stale_reads = bad_live_reads = faulted_reads = other_reads = waiting_reads = 0;
    struct thread *threads[STRESS_READERS] = { NULL };
    for (uint32_t i = 0; i < readers; i++)
        threads[i] = thread_create("tlb stress reader", stress_reader, (void *)(uintptr_t)i);

    bool timely = true, allocated = true;
    for (uint64_t round = 1; round <= STRESS_ROUNDS && timely && allocated; round++) {
        uint64_t pages = sizes[round % (sizeof sizes / sizeof sizes[0])];
        volatile uint64_t *block = vmm_alloc(pages, VMM_WRITE);
        if (block == NULL) {
            allocated = false;
            break;
        }
        for (uint64_t p = 0; p < pages; p++)
            *(volatile uint64_t *)((uintptr_t)block + p * PAGE_SIZE) = STRESS_MAGIC ^ round;
        __atomic_store_n(&cached, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&checked, 0, __ATOMIC_RELAXED);
        cur_block = block;
        cur_pages = pages;
        __atomic_store_n(&cur_round, round, __ATOMIC_RELEASE);

        timely = wait_for(&cached, readers);
        /* Even rounds: give the sleepers a moment to be asleep. */
        if ((round & 1) == 0)
            thread_sleep_ms(1);
        vmm_free((void *)block, pages);
        /* Two rounds in three: flushed at once, so the strict check holds
         * right away. The third: left to the batch. */
        bool flush = round % 3 != 0;
        if (flush)
            vmm_kva_purge();
        freed_flushed = flush;
        freed_purges = purges_now();
        __atomic_store_n(&freed_round, round, __ATOMIC_RELEASE);
        timely = timely && wait_for(&checked, readers);
    }
    __atomic_store_n(&stress_stop, true, __ATOMIC_RELEASE);
    __atomic_store_n(&freed_round, UINT64_MAX, __ATOMIC_RELEASE);  /* free any waiter */
    for (uint32_t i = 0; i < readers; i++)
        if (threads[i] != NULL)
            thread_join(threads[i]);
    sample(&b);

    kprintf("\n      %u readers, %d rounds: after the free %lu reads faulted, %lu found "
            "other data, %lu the old data before its flush, %lu stale; %lu notes to "
            "sleeping CPUs, %lu catch-up flushes, %lu interrupts\n      ", readers,
            STRESS_ROUNDS, faulted_reads, other_reads, waiting_reads, stale_reads,
            b.kernel_free.deferred - a.kernel_free.deferred,
            b.lazy_flushes - a.lazy_flushes, b.kernel_free.ipis - a.kernel_free.ipis);
    for (uint32_t i = 0; i < readers; i++)
        KCHECK(threads[i] != NULL);
    KCHECK(allocated);
    KCHECK(timely);
    KCHECK_EQ(bad_live_reads, 0);
    KCHECK_EQ(stale_reads, 0);          /* THE check: no stale translation used */
    KCHECK_EQ(faulted_reads + other_reads + waiting_reads, (uint64_t)readers * STRESS_ROUNDS);
    /* Both paths were taken: interrupts for the awake readers, notes for
     * the sleeping ones (when lazy CPUs are on). */
    KCHECK(b.kernel_free.ipis > a.kernel_free.ipis);
    if (tlb_lazy_allowed)
        KCHECK(b.kernel_free.deferred > a.kernel_free.deferred);
}

/* ---- the lazy word's protocol, step by step (tlb.h, G3 review) ---- */

struct settle_probe {
    volatile uint64_t *word;
    unsigned flushes;
    unsigned notes_during;              /* notes to leave inside the flushes */
    unsigned notes_refused;             /* must stay 0: the CPU is asleep */
};

/* The "flush": a requester's note arrives while the CPU flushes - the
 * window where, with only a STALE bit, the second note was lost. */
static void flush_with_a_note_inside(void *context)
{
    struct settle_probe *p = context;
    p->flushes++;
    if (p->notes_during > 0) {
        p->notes_during--;
        uint64_t seen = __atomic_load_n(p->word, __ATOMIC_SEQ_CST);
        if (!tlb_lazy_note(p->word, seen))          /* still asleep: noted */
            p->notes_refused++;
    }
}

KTEST(tlb_lazy_note_during_the_wake_up_flush_is_not_lost)
{
    volatile uint64_t word;

    /* Awake (0): no note, the requester must interrupt. */
    word = 0;
    KCHECK(!tlb_lazy_note(&word, word));
    KCHECK_EQ(word, 0u);

    /* Asleep, no note: waking clears the word without a flush. */
    struct settle_probe p = { &word, 0, 0, 0 };
    word = TLB_LAZY_ASLEEP;
    KCHECK_EQ(tlb_lazy_settle(&word, flush_with_a_note_inside, &p), 0u);
    KCHECK_EQ(word, 0u);

    /* One note: one flush. */
    word = TLB_LAZY_ASLEEP;
    KCHECK(tlb_lazy_note(&word, word));
    KCHECK(word & TLB_LAZY_STALE);
    p = (struct settle_probe){ &word, 0, 0, 0 };
    KCHECK_EQ(tlb_lazy_settle(&word, flush_with_a_note_inside, &p), 1u);
    KCHECK_EQ(word, 0u);

    /* THE case: the word is STALE already, and another note comes in
     * during the flush. The CPU must flush once more for it. (The old
     * protocol wrote STALE over STALE, its swap after the flush
     * succeeded, and this returned 1.) */
    word = TLB_LAZY_ASLEEP;
    KCHECK(tlb_lazy_note(&word, word));
    p = (struct settle_probe){ &word, 0, 1, 0 };
    KCHECK_EQ(tlb_lazy_settle(&word, flush_with_a_note_inside, &p), 2u);
    KCHECK_EQ(p.flushes, 2u);
    KCHECK_EQ(word, 0u);

    /* Several notes, each during the flush before: one flush each, plus
     * the first. */
    word = TLB_LAZY_ASLEEP;
    KCHECK(tlb_lazy_note(&word, word));
    KCHECK(tlb_lazy_note(&word, word));         /* two before waking: one flush */
    p = (struct settle_probe){ &word, 0, 5, 0 };
    KCHECK_EQ(tlb_lazy_settle(&word, flush_with_a_note_inside, &p), 6u);
    KCHECK_EQ(word, 0u);
    KCHECK_EQ(p.notes_refused, 0u);
}
