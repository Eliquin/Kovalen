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
 *       the waking CPU's flush: it must flush again (G3 review);
 *   tlb_a_programs_space_changed_under_sleeping_and_moving_readers
 *       a program's address space unmapped, moved, made read-only, unmapped
 *       in a batch and emptied of its tables while readers on every CPU
 *       (moving between them, some asleep with the space loaded) and a
 *       second changer use it; destroyed at the end while CPUs hold it
 *       (K1734).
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
#include "arch/x86_64/user_mode.h"
#include "mm/pmm.h"
#include "lib/string.h"
#include "lib/errno.h"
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

/* ------------------------------ a program's space, changed under load -- */

/*
 * PLAN.md K1734 (the outside review's ARCH-02): the tests above change
 * KERNEL memory. A program's memory goes through other paths - only the
 * CPUs in its space's active_cpus are told, a CPU keeps the last space
 * loaded while a kernel thread or its idle thread runs (sched.c, lazy
 * switching) and so may sleep, lazily, holding a program's translations,
 * and a space is left by every CPU before it is destroyed (vmm.c,
 * smp_leave_space). This test drives all of that at once, on an address
 * space of its own:
 *
 *   - readers (kernel threads, one more than the other CPUs, so the
 *     scheduler keeps moving them) load the space on whatever CPU they are
 *     on, read and write its pages (caching writable translations), and in
 *     half the rounds sleep with the space still loaded (their CPU idles
 *     lazily: tlb.h) while the pages change;
 *   - the changer unmaps the pages (the tables stay: an anchor page holds
 *     them), moves them to other frames (copy-on-write's replace), makes
 *     them read-only, unmaps them in a batch (K830), or unmaps everything
 *     so the page tables are freed too (never deferred to a lazy CPU);
 *     then it writes POISON into the old frames through the direct map,
 *     as their next owner would;
 *   - a churner maps, checks and unmaps a page of its own in the next
 *     2 MiB stretch of the same space without a break, so page tables of
 *     the space are made and freed, and shootdowns for it sent, from
 *     another CPU at the same moment;
 *   - at the end the space is destroyed while CPUs still hold it.
 *
 * After each change a reader may see only the new state: a fault where the
 * page went, the new frame's data where it moved, a fault on a write where
 * it became read-only. The old data or POISON is a stale translation - a
 * shootdown or a lazy CPU's note that did not arrive - and fails the test.
 * (QEMU's emulator keeps a TLB per CPU that only invlpg, CR3 and CR4
 * writes empty, so a missing invalidation is seen there as on hardware.
 * What it does not model are the paging-structure caches, so a walk
 * through a freed TABLE is only proven not to happen on real processors
 * by the rule that table frees are never deferred, which the counts at the
 * end check.)
 */
#define USPACE_VA       0x0000600000000000ull   /* a 2 MiB stretch of its own */
#define USPACE_CHURN_VA (USPACE_VA + 0x200000ull)
#define USPACE_PAGES    4                       /* changed every round        */
#define USPACE_ROUNDS   250
#define USPACE_READERS  8
#define USPACE_MAGIC    0x55535041434554ull     /* "USPACET"                  */
#define USPACE_POISON   0xDEADF00DDEADF00Dull

enum uspace_kind { US_UNMAP, US_REPLACE, US_READ_ONLY, US_BATCHED, US_TABLES, US_KINDS };

static struct {
    struct address_space *space;
    phys_addr_t frames[2][USPACE_PAGES];        /* two sets, used by turns */
    phys_addr_t anchor;
    uint64_t round;                             /* atomic: published last  */
    uint64_t changed;                           /* atomic: round whose change is done */
    uint32_t cached, checked;                   /* atomic                  */
    bool stop;                                  /* atomic                  */
    uint32_t kind;                              /* this round's change     */
    uint64_t stale;                             /* atomic: THE failure     */
    uint64_t bad_live;                          /* atomic: wrong data before the change */
    uint64_t moves, loads;                      /* atomic                  */
    uint64_t lazy_sleeps;                       /* atomic                  */
    uint64_t churn_rounds, churn_bad;           /* the churner's           */
    bool quiet;                                 /* atomic: every 4th round */
    uint32_t churn_parked;                      /* atomic: churner asleep  */
} us;

/* Every 4th round is QUIET: every reader sleeps through the change and
 * the churner parks, so the other CPUs really go idle (lazily) with the
 * space still loaded - the only way a change meets a sleeping holder.
 * (In the other even rounds half the readers sleep, but the rest spin in
 * their waits and keep every CPU busy: no CPU idles there.) */
static bool uspace_quiet_round(uint64_t round)
{
    return (round & 3) == 0;
}

static uint64_t uspace_value(uint64_t round, uint32_t page)
{
    return USPACE_MAGIC ^ (round << 8) ^ page;
}

/* Read (and with `write`, write back) the word at `va` with the space
 * loaded on this CPU; interrupts off for the access so the CPU and its
 * loaded space are the ones checked. 0 or the probe's error. */
static int uspace_access(uintptr_t va, uint64_t *value, bool write, uint32_t *cpu)
{
    uint64_t flags = irq_save();
    if (vmm_active_space() != us.space) {
        vmm_activate(us.space);
        __atomic_add_fetch(&us.loads, 1, __ATOMIC_RELAXED);
    }
    *cpu = this_cpu_index();
    user_access_begin();
    int err = probe_read_u64((const void *)va, value);
    if (err == 0 && write)
        err = probe_write_u64((void *)va, *value);
    user_access_end();
    irq_restore(flags);
    return err;
}

/* Wait for *word >= want (yielding: on one CPU the other side must run);
 * false after 10 s or when told to stop. */
static bool uspace_wait64(const uint64_t *word, uint64_t want)
{
    uint64_t end = timer_uptime_ms() + 10000;
    while (__atomic_load_n(word, __ATOMIC_ACQUIRE) < want) {
        if (__atomic_load_n(&us.stop, __ATOMIC_ACQUIRE) || timer_uptime_ms() > end)
            return false;
        thread_yield();
    }
    return true;
}

static bool uspace_wait32(const uint32_t *word, uint32_t want)
{
    uint64_t end = timer_uptime_ms() + 10000;
    while (__atomic_load_n(word, __ATOMIC_ACQUIRE) < want) {
        if (timer_uptime_ms() > end)
            return false;
        thread_yield();
    }
    return true;
}

static int uspace_reader(void *argument)
{
    uint32_t id = (uint32_t)(uintptr_t)argument;
    uint32_t last_cpu = UINT32_MAX;
    for (uint64_t round = 1; ; round++) {
        if (!uspace_wait64(&us.round, round))
            break;
        /* Live: this round's data, read and written back (so the CPU
         * holds a writable, dirty translation of every page). */
        for (uint32_t k = 0; k < USPACE_PAGES; k++) {
            uint64_t v = 0;
            uint32_t cpu;
            int err = uspace_access(USPACE_VA + k * PAGE_SIZE, &v, true, &cpu);
            if (err != 0 || v != uspace_value(round, k))
                __atomic_add_fetch(&us.bad_live, 1, __ATOMIC_RELAXED);
            if (last_cpu != UINT32_MAX && cpu != last_cpu)
                __atomic_add_fetch(&us.moves, 1, __ATOMIC_RELAXED);
            last_cpu = cpu;
        }
        __atomic_add_fetch(&us.cached, 1, __ATOMIC_ACQ_REL);
        /* Half the readers, in even rounds: sleep through the change with
         * the space loaded - the CPU idles lazily, with the translations
         * in its TLB, and must catch up on waking. */
        if ((round & 1) == 0 && ((id & 1) == 1 || uspace_quiet_round(round))) {
            thread_sleep_ms(3);
            __atomic_add_fetch(&us.lazy_sleeps, 1, __ATOMIC_RELAXED);
        }
        if (!uspace_wait64(&us.changed, round))
            break;
        uint32_t kind = __atomic_load_n(&us.kind, __ATOMIC_ACQUIRE);
        for (uint32_t k = 0; k < USPACE_PAGES; k++) {
            uint64_t v = 0;
            uint32_t cpu;
            bool stale;
            int err = uspace_access(USPACE_VA + k * PAGE_SIZE, &v, false, &cpu);
            switch (kind) {
            case US_REPLACE:            /* the new frame's data, nothing else */
                stale = err != 0 || v != ~uspace_value(round, k);
                break;
            case US_READ_ONLY: {        /* readable as it was; a write faults */
                uint64_t w = v;
                stale = err != 0 || v != uspace_value(round, k);
                if (!stale) {
                    uint64_t flags = irq_save();
                    if (vmm_active_space() == us.space) {
                        user_access_begin();
                        stale = probe_write_u64((void *)(USPACE_VA + k * PAGE_SIZE), w) == 0;
                        user_access_end();
                    }
                    irq_restore(flags);
                }
                break;
            }
            default:                    /* gone: every read faults */
                stale = err == 0;
                break;
            }
            if (stale)
                __atomic_add_fetch(&us.stale, 1, __ATOMIC_RELAXED);
        }
        __atomic_add_fetch(&us.checked, 1, __ATOMIC_ACQ_REL);
    }
    return 0;
}

/* Map, check and unmap one page of the next 2 MiB stretch over and over:
 * its page table is made and freed each time, with shootdowns for the
 * same space from this CPU while the changer sends its own. */
static int uspace_churner(void *argument)
{
    (void)argument;
    phys_addr_t frame = pmm_alloc_page();
    if (frame == PHYS_NULL) {
        __atomic_add_fetch(&us.churn_bad, 1, __ATOMIC_RELAXED);
        return 0;
    }
    volatile uint64_t *direct = phys_to_virt(frame);
    for (uint64_t n = 1; !__atomic_load_n(&us.stop, __ATOMIC_ACQUIRE); n++) {
        if (__atomic_load_n(&us.quiet, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&us.churn_parked, 1, __ATOMIC_RELEASE);
            while (__atomic_load_n(&us.quiet, __ATOMIC_ACQUIRE) &&
                   !__atomic_load_n(&us.stop, __ATOMIC_ACQUIRE))
                thread_sleep_ms(1);
            __atomic_store_n(&us.churn_parked, 0, __ATOMIC_RELEASE);
        }
        *direct = USPACE_MAGIC ^ n;
        uint64_t v = 0;
        uint32_t cpu;
        bool bad = vmm_map_page(us.space, USPACE_CHURN_VA, frame,
                                VMM_USER | VMM_WRITE | VMM_SHARED) != 0;
        bad |= !bad && (uspace_access(USPACE_CHURN_VA, &v, true, &cpu) != 0 ||
                        v != (USPACE_MAGIC ^ n));
        bad |= vmm_unmap_if(us.space, USPACE_CHURN_VA, frame, NULL) != 0;
        /* Gone for this CPU at once (its own invlpg) - and the frame now
         * gets new data, which only a stale translation could read. */
        *direct = USPACE_POISON;
        bad |= uspace_access(USPACE_CHURN_VA, &v, false, &cpu) == 0;
        if (bad)
            __atomic_add_fetch(&us.churn_bad, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&us.churn_rounds, 1, __ATOMIC_RELAXED);
        if ((n & 7) == 0)
            thread_yield();
    }
    pmm_free_page(frame);
    return 0;
}

/* Map the round's pages (and the anchor, which keeps the page table when
 * only the round's pages go); 0 or an error. */
static int uspace_map_round(uint64_t round)
{
    phys_addr_t *set = us.frames[round & 1];
    for (uint32_t k = 0; k < USPACE_PAGES; k++) {
        *(volatile uint64_t *)phys_to_virt(set[k]) = uspace_value(round, k);
        int err = vmm_map_page(us.space, USPACE_VA + k * PAGE_SIZE, set[k],
                               VMM_USER | VMM_WRITE | VMM_SHARED);
        if (err != 0)
            return err;
    }
    phys_addr_t pa;
    unsigned flags;
    if (!vmm_query(us.space, USPACE_VA + USPACE_PAGES * PAGE_SIZE, &pa, &flags))
        return vmm_map_page(us.space, USPACE_VA + USPACE_PAGES * PAGE_SIZE, us.anchor,
                            VMM_USER | VMM_SHARED);
    return 0;
}

/* This round's change; 0 or an error. The old frames get POISON after. */
static int uspace_change(uint64_t round, enum uspace_kind kind)
{
    phys_addr_t *set = us.frames[round & 1], *other = us.frames[(round + 1) & 1];
    int err = 0;
    switch (kind) {
    case US_UNMAP:
        for (uint32_t k = 0; k < USPACE_PAGES && err == 0; k++)
            err = vmm_unmap_if(us.space, USPACE_VA + k * PAGE_SIZE, set[k], NULL);
        break;
    case US_REPLACE:
        for (uint32_t k = 0; k < USPACE_PAGES && err == 0; k++) {
            *(volatile uint64_t *)phys_to_virt(other[k]) = ~uspace_value(round, k);
            err = vmm_replace_page(us.space, USPACE_VA + k * PAGE_SIZE, set[k], other[k],
                                   VMM_USER | VMM_WRITE | VMM_SHARED, NULL);
        }
        break;
    case US_READ_ONLY: {
        int64_t n = vmm_protect_range(us.space, USPACE_VA, USPACE_PAGES, VMM_USER,
                                      VMM_USER);
        err = n == USPACE_PAGES ? 0 : (n < 0 ? (int)n : -EIO);
        break;
    }
    case US_BATCHED: {
        struct vmm_unmap_batch batch = { 0 };
        for (uint32_t k = 0; k < USPACE_PAGES && err == 0; k++)
            err = vmm_unmap_if_batched(us.space, USPACE_VA + k * PAGE_SIZE, set[k], NULL,
                                       &batch);
        vmm_unmap_batch_flush(&batch);
        break;
    }
    case US_TABLES: {
        int64_t n = vmm_unmap_range(us.space, USPACE_VA, USPACE_PAGES + 1, NULL, NULL);
        err = n == USPACE_PAGES + 1 ? 0 : (n < 0 ? (int)n : -EIO);
        break;
    }
    default:
        err = -EINVAL;
    }
    if (err != 0)
        return err;
    /* The old frames' next owner writes (the read-only kind keeps its
     * frames: their data must stay, and a stale write would change it). */
    if (kind != US_READ_ONLY)
        for (uint32_t k = 0; k < USPACE_PAGES; k++)
            *(volatile uint64_t *)phys_to_virt(set[k]) = USPACE_POISON;
    return 0;
}

/* Back to "nothing mapped" for the next round's map (the round's frames
 * are wherever the change left them). */
static int uspace_clear(uint64_t round, enum uspace_kind kind)
{
    if (kind == US_UNMAP || kind == US_BATCHED || kind == US_TABLES)
        return 0;
    phys_addr_t *now = kind == US_REPLACE ? us.frames[(round + 1) & 1] : us.frames[round & 1];
    /* The read-only kind: its frames still hold the round's data (the
     * readers' writes after the change write the same value, so this only
     * catches a write of anything else; the refused write itself is what
     * the readers check). */
    for (uint32_t k = 0; k < USPACE_PAGES; k++) {
        if (kind == US_READ_ONLY &&
            *(volatile uint64_t *)phys_to_virt(now[k]) != uspace_value(round, k))
            __atomic_add_fetch(&us.stale, 1, __ATOMIC_RELAXED);
        int err = vmm_unmap_if(us.space, USPACE_VA + k * PAGE_SIZE, now[k], NULL);
        if (err != 0)
            return err;
    }
    return 0;
}

static void uspace_counts(uint64_t *lazy_notes, uint64_t *forced)
{
    struct tlb_cause_counts all[TLB_CAUSES];
    uint64_t lazy_flushes;
    tlb_stats_total(all, &lazy_flushes);
    *lazy_notes = all[TLB_CAUSE_USER_UNMAP].deferred + all[TLB_CAUSE_USER_REPLACE].deferred +
                  all[TLB_CAUSE_USER_PROTECT].deferred;
    *forced = all[TLB_CAUSE_USER_UNMAP].forced;
}

KTEST(tlb_a_programs_space_changed_under_sleeping_and_moving_readers)
{
    uint32_t cpus = online_count();
    uint32_t readers = cpus + 1 < USPACE_READERS ? cpus + 1 : USPACE_READERS;
    memset(&us, 0, sizeof us);
    us.space = vmm_space_create();
    bool frames_ok = us.space != NULL;
    for (int s = 0; s < 2; s++)
        for (uint32_t k = 0; k < USPACE_PAGES; k++) {
            us.frames[s][k] = pmm_alloc_page();
            frames_ok &= us.frames[s][k] != PHYS_NULL;
        }
    us.anchor = pmm_alloc_page();
    frames_ok &= us.anchor != PHYS_NULL;
    uint64_t notes0, forced0;
    uspace_counts(&notes0, &forced0);

    struct thread *t[USPACE_READERS] = { NULL };
    struct thread *churner = NULL;
    bool started = frames_ok;
    for (uint32_t i = 0; i < readers && started; i++) {
        t[i] = thread_create("tlb uspace reader", uspace_reader, (void *)(uintptr_t)i);
        started &= t[i] != NULL;
    }
    if (started) {
        churner = thread_create("tlb uspace churner", uspace_churner, NULL);
        started = churner != NULL;
    }
    /* No KCHECK until every thread is joined. */
    int failed_step = 0, failed_err = 0;
    uint64_t rounds_done = 0;
    for (uint64_t round = 1; round <= USPACE_ROUNDS && started && failed_step == 0; round++) {
        enum uspace_kind kind = (enum uspace_kind)(round % US_KINDS);
        int err = uspace_map_round(round);
        if (err != 0) {
            failed_step = 1, failed_err = err;
            break;
        }
        __atomic_store_n(&us.cached, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&us.checked, 0, __ATOMIC_RELAXED);
        bool quiet = uspace_quiet_round(round);
        if (quiet) {
            __atomic_store_n(&us.quiet, true, __ATOMIC_RELEASE);
            if (churner != NULL && !uspace_wait32(&us.churn_parked, 1)) {
                failed_step = 6;
                break;
            }
        }
        __atomic_store_n(&us.kind, (uint32_t)kind, __ATOMIC_RELEASE);
        __atomic_store_n(&us.round, round, __ATOMIC_RELEASE);
        if (!uspace_wait32(&us.cached, readers)) {
            failed_step = 2;
            break;
        }
        if ((round & 1) == 0)
            thread_sleep_ms(1);         /* the sleepers asleep by now */
        err = uspace_change(round, kind);
        if (err != 0) {
            failed_step = 3, failed_err = err;
            break;
        }
        if (quiet)
            __atomic_store_n(&us.quiet, false, __ATOMIC_RELEASE);
        __atomic_store_n(&us.changed, round, __ATOMIC_RELEASE);
        if (!uspace_wait32(&us.checked, readers)) {
            failed_step = 4;
            break;
        }
        err = uspace_clear(round, kind);
        if (err != 0) {
            failed_step = 5, failed_err = err;
            break;
        }
        rounds_done = round;
    }
    __atomic_store_n(&us.stop, true, __ATOMIC_RELEASE);
    __atomic_store_n(&us.quiet, false, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < readers; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    if (churner != NULL)
        thread_join(churner);
    uint64_t notes1, forced1;
    uspace_counts(&notes1, &forced1);
    /* Destroyed while CPUs (the readers' last ones, asleep or running
     * other threads) still have it loaded: each is made to leave it. */
    if (us.space != NULL)
        vmm_space_destroy(us.space);    /* VMM_SHARED: the frames stay ours */
    for (int s = 0; s < 2; s++)
        for (uint32_t k = 0; k < USPACE_PAGES; k++)
            if (us.frames[s][k] != PHYS_NULL)
                pmm_free_page(us.frames[s][k]);
    if (us.anchor != PHYS_NULL)
        pmm_free_page(us.anchor);

    kprintf("\n      %u readers on %u CPU(s), %lu rounds: %lu stale, %lu bad live reads; "
            "%lu moves between CPUs, %lu loads of the space, %lu lazy sleeps; %lu notes to "
            "sleeping CPUs, %lu forced (tables freed); churner %lu rounds, %lu bad\n      ",
            readers, cpus, rounds_done, us.stale, us.bad_live, us.moves, us.loads,
            us.lazy_sleeps, notes1 - notes0, forced1 - forced0, us.churn_rounds, us.churn_bad);
    if (failed_step != 0)
        kprintf("(stopped at step %d, error %d) ", failed_step, failed_err);
    KCHECK(frames_ok);
    KCHECK(started);
    KCHECK_EQ(failed_step, 0);
    KCHECK_EQ(rounds_done, USPACE_ROUNDS);
    KCHECK_EQ(us.bad_live, 0);
    KCHECK_EQ(us.stale, 0);             /* THE check */
    KCHECK_EQ(us.churn_bad, 0);
    KCHECK(us.churn_rounds > 0);
    if (cpus > 1) {
        KCHECK(us.moves > 0);           /* the readers really moved */
        if (tlb_lazy_allowed)
            KCHECK(notes1 > notes0);    /* sleeping holders got notes */
        KCHECK(forced1 > forced0);      /* table frees reached them anyway */
    }
}
