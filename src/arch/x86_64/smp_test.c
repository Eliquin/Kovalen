/*
 * smp_test.c - tests for running on several CPUs at once.
 *
 * On a machine with one CPU these tests have nothing to show and pass at
 * once (`make test` runs on one CPU; `make test TEST_SMP=4` on four).
 *
 * Like sched_test.c: every test joins all its threads BEFORE it checks
 * anything (a failed KCHECK returns at once, and the threads would keep
 * using the test's data).
 */
#include <stdint.h>
#include <stdbool.h>
#include "sched/thread.h"
#include "sched/preempt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/probe.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "mm/vmm.h"
#include "test/ktest.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/tsc.h"
#include "arch/x86_64/vectors.h"
#include "lib/kprintf.h"

/* How many CPUs schedule threads right now. */
static uint32_t online_cpus(void)
{
    struct sched_stats stats;
    sched_get_stats(&stats);
    return stats.cpus;
}

/* Spin (without giving up the CPU) until `*flag` reaches `value` or
 * `timeout_ms` passed. Returns whether it did. */
static bool spin_until(const volatile int *flag, int value, uint64_t timeout_ms)
{
    uint64_t end = timer_uptime_ms() + timeout_ms;
    while (__atomic_load_n(flag, __ATOMIC_ACQUIRE) != value) {
        if (timer_uptime_ms() > end)
            return false;
        cpu_relax();
    }
    return true;
}

/* --- threads really run at the same time --------------------------------- */

static volatile uint32_t inside;      /* threads on a CPU right now      */
static volatile uint32_t arrived;     /* threads that got this far       */
static volatile uint32_t peak;        /* the most `inside` ever seen     */
static uint32_t expected;

static int meet(void *argument)
{
    (void)argument;
    /* With preemption off this thread can't be switched out, so `inside`
     * counts threads that are on a CPU at this very moment - not ones
     * that merely started and were put aside. */
    preempt_disable();
    uint32_t now = __atomic_add_fetch(&inside, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&arrived, 1, __ATOMIC_SEQ_CST);
    uint64_t end = timer_uptime_ms() + 2000;
    while (__atomic_load_n(&arrived, __ATOMIC_ACQUIRE) < expected && timer_uptime_ms() < end) {
        now = __atomic_load_n(&inside, __ATOMIC_ACQUIRE);
        uint32_t seen = peak;
        while (now > seen && !__atomic_compare_exchange_n(&peak, &seen, now, false,
                                                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            ;
        cpu_relax();
    }
    uint32_t seen = peak;
    while (now > seen && !__atomic_compare_exchange_n(&peak, &seen, now, false,
                                                      __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        ;
    __atomic_sub_fetch(&inside, 1, __ATOMIC_SEQ_CST);
    preempt_enable();
    return 0;
}

KTEST(smp_threads_run_on_every_cpu_at_once)
{
    uint32_t cpus = online_cpus();
    if (cpus < 2)
        return;                         /* one CPU: nothing to show */
    enum { MAX = 16 };
    expected = cpus < MAX ? cpus : MAX;
    inside = arrived = peak = 0;
    struct thread *threads[MAX];
    for (uint32_t i = 0; i < expected; i++)
        threads[i] = thread_create("meet", meet, NULL);
    for (uint32_t i = 0; i < expected; i++)
        if (threads[i] != NULL)
            thread_join(threads[i]);
    for (uint32_t i = 0; i < expected; i++)
        KCHECK(threads[i] != NULL);
    /* Every CPU ran one of them, all at the same moment. */
    KCHECK_EQ(peak, expected);
}

/* --- an idle CPU takes new work at once ----------------------------------- */

static volatile int started;
static volatile int started_cpu;

static int note_start(void *argument)
{
    (void)argument;
    started_cpu = (int)this_cpu_index();
    __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
    return 0;
}

KTEST(smp_idle_cpu_starts_a_new_thread_at_once)
{
    if (online_cpus() < 2)
        return;
    started = 0;
    /* Keep THIS CPU: the new thread can only run if another CPU picks it
     * up - which an idle one must do right away (kicked by an IPI), not
     * at its next timer tick or never. */
    preempt_disable();
    int me = (int)this_cpu_index();
    uint64_t before = timer_uptime_ms();
    struct thread *t = thread_create("note start", note_start, NULL);
    bool ran = t != NULL && spin_until(&started, 1, 1000);
    uint64_t latency = timer_uptime_ms() - before;
    preempt_enable();
    if (t != NULL)
        thread_join(t);

    KCHECK(t != NULL);
    KCHECK(ran);
    KCHECK(started_cpu != me);
    /* An IPI arrives in microseconds; allow for a slow emulator. */
    KCHECK(latency <= 20);
}

/* --- memory freed on one CPU is gone on all ------------------------------- */

#define STALE_MAGIC 0x5354414c45544c42ull   /* "STALETLB" */

static volatile uint64_t *test_page;
static volatile int phase;
static volatile int reader_cpu;
static volatile int read_result;
static volatile uint64_t read_value;

static int read_before_and_after(void *argument)
{
    (void)argument;
    preempt_disable();                  /* stay on this CPU, TLB and all */
    reader_cpu = (int)this_cpu_index();
    read_value = *test_page;            /* the translation is now cached */
    __atomic_store_n(&phase, 1, __ATOMIC_RELEASE);
    if (spin_until(&phase, 2, 2000)) {
        uint64_t value = 0;
        read_result = probe_read_u64((const void *)test_page, &value);
        read_value = value;
    }
    __atomic_store_n(&phase, 3, __ATOMIC_RELEASE);
    preempt_enable();
    return 0;
}

static uint64_t shootdowns_elsewhere(uint32_t me)
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c != NULL && i != me && c->online)
            sum += c->shootdowns;
    }
    return sum;
}

KTEST(smp_freed_memory_is_gone_on_every_cpu)
{
    if (online_cpus() < 2)
        return;
    /* The reader must run on ANOTHER CPU than the one that frees; the
     * scheduler decides where it runs, so try a few times. */
    bool checked = false, stale = false, counted = true;
    for (int attempt = 0; attempt < 8 && !checked; attempt++) {
        uint64_t *page = vmm_alloc(1, VMM_WRITE);
        KCHECK(page != NULL);
        *page = STALE_MAGIC;
        test_page = page;
        phase = 0;
        read_result = 0;
        struct thread *t = thread_create("tlb reader", read_before_and_after, NULL);
        if (t == NULL) {
            vmm_free(page, 1);
            KCHECK(t != NULL);
        }
        while (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) == 0)
            thread_sleep_ms(1);

        preempt_disable();
        uint32_t me = this_cpu_index();
        uint64_t before = shootdowns_elsewhere(me);
        /* vmm_free alone only defers the other CPUs' part to a batched
         * flush (vmm.c, "DEFERRED FREES"); the flush is what must reach
         * them. */
        vmm_free(page, 1);
        vmm_kva_purge();
        uint64_t after = shootdowns_elsewhere(me);
        preempt_enable();
        __atomic_store_n(&phase, 2, __ATOMIC_RELEASE);
        thread_join(t);

        if (reader_cpu == (int)me)
            continue;                   /* same CPU: proves nothing, again */
        checked = true;
        /* Through a stale translation the reader would still see the old
         * page and its magic. (If the address was given out again in
         * between, it reads something else - also fine.) */
        stale = read_result == 0 && read_value == STALE_MAGIC;
        counted = after > before;
    }
    KCHECK(checked);
    KCHECK(!stale);
    KCHECK(counted);                    /* the other CPUs were asked */
}

/* --- pausing the others really stops them ---------------------------------- */

static volatile bool counting_stop;
static volatile uint64_t counts[MAX_CPUS];

static int count_forever(void *argument)
{
    volatile uint64_t *counter = argument;
    while (!counting_stop)
        (*counter)++;
    return 0;
}

static uint64_t total_count(uint32_t n)
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < n; i++)
        sum += counts[i];
    return sum;
}

KTEST(smp_pause_stops_every_other_cpu)
{
    uint32_t cpus = online_cpus();
    if (cpus < 2)
        return;
    uint32_t n = cpus - 1 < 8 ? cpus - 1 : 8;
    counting_stop = false;
    struct thread *threads[8];
    for (uint32_t i = 0; i < n; i++) {
        counts[i] = 0;
        threads[i] = thread_create("counter", count_forever, (void *)&counts[i]);
    }
    thread_sleep_ms(20);                /* they are counting now */

    smp_pause_others();
    uint64_t at_pause = total_count(n);
    for (int i = 0; i < (1 << 20); i++)  /* a while (the timer may not tick) */
        cpu_relax();
    uint64_t while_paused = total_count(n);
    smp_resume_others();

    thread_sleep_ms(20);
    uint64_t after_resume = total_count(n);
    counting_stop = true;
    for (uint32_t i = 0; i < n; i++)
        if (threads[i] != NULL)
            thread_join(threads[i]);

    for (uint32_t i = 0; i < n; i++)
        KCHECK(threads[i] != NULL);
    KCHECK_EQ(while_paused, at_pause);   /* nobody counted while paused */
    KCHECK(after_resume > while_paused); /* and everybody goes on after */
}

/* --- every CPU can be kicked, the boot CPU too ------------------------------ */

/*
 * smp_kick from another CPU reaches CPU 0 (the boot CPU). It used to be
 * refused there: CPU 0 never marked itself `online` (G2, December 2026),
 * so a thread woken onto an idle CPU 0 from elsewhere waited for its next
 * tick. A thread that runs on some other CPU kicks CPU 0 and every other
 * CPU, and each must count a reschedule interrupt (kicks_received: TLB
 * shootdowns, which reached CPU 0 all along, are not counted there).
 */
static volatile int kicker_cpu = -1;
static volatile uint64_t kicked_before[MAX_CPUS];

static int kick_everyone(void *argument)
{
    (void)argument;
    preempt_disable();                  /* stay where we are */
    uint32_t me = this_cpu_index();
    kicker_cpu = (int)me;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || i == me || !(smp_online_cpus() & (1ull << i)))
            continue;
        kicked_before[i] = __atomic_load_n(&c->kicks_received, __ATOMIC_ACQUIRE);
        smp_kick(i);
    }
    preempt_enable();
    return 0;
}

KTEST(smp_kick_reaches_every_cpu_the_boot_cpu_too)
{
    if (!smp_active())
        return;                         /* one CPU: nobody to kick */
    /* Until the kicker runs on a CPU other than 0 (it may start anywhere). */
    for (int attempt = 0; attempt < 50; attempt++) {
        kicker_cpu = -1;
        struct thread *t = thread_create("kicker", kick_everyone, NULL);
        KCHECK(t != NULL);
        if (t == NULL)
            return;
        thread_join(t);
        if (kicker_cpu > 0)
            break;
    }
    KCHECK(kicker_cpu > 0);
    /* Each kicked CPU counts the interrupt when it takes it: give them a
     * moment (an emulated CPU may not run at once). */
    uint64_t deadline = timer_uptime_ms() + 2000;
    bool all = false;
    while (!all && timer_uptime_ms() < deadline) {
        all = true;
        for (uint32_t i = 0; i < MAX_CPUS; i++) {
            struct cpu *c = cpu_at(i);
            if (c == NULL || (int)i == kicker_cpu || !(smp_online_cpus() & (1ull << i)))
                continue;
            if (__atomic_load_n(&c->kicks_received, __ATOMIC_ACQUIRE) <= kicked_before[i])
                all = false;
        }
        if (!all)
            thread_sleep_ms(1);
    }
    KCHECK(all);
    KCHECK(cpu_at(0)->online);
}

/*
 * K876: in xAPIC mode an IPI waits for the previous one to leave the ICR
 * (its "pending" bit). If it never does, the old code wrote the ICR all
 * the same after its time-out, over a command still being sent. Now
 * nothing is written: the send says false and the time-out is counted.
 * The test makes this CPU's ICR look busy, sends itself a reschedule
 * interrupt (which must NOT arrive), then sends one with the ICR free
 * (which must). Another CPU may kick this one in the moment the test
 * waits, so a round with an unexplained interrupt is tried again; the
 * old code delivered the refused one in every round.
 */
static uint64_t ipis_here_after(uint32_t wait_us)
{
    uint64_t before = this_cpu()->ipis_received;
    uint64_t end = timer_uptime_ns() + wait_us * 1000ull;
    while (timer_uptime_ns() < end)
        cpu_relax();
    return this_cpu()->ipis_received - before;
}

KTEST(an_ipi_is_not_written_over_a_busy_icr)
{
    if (lapic_x2apic_mode()) {
        kprintf("(x2APIC: the ICR has no busy bit) ");
        return;
    }
    bool quiet_refusal = false, delivered = false;
    for (int round = 0; round < 5 && !quiet_refusal; round++) {
        preempt_disable();              /* this CPU throughout */
        uint64_t timeouts = lapic_ipi_timeouts();
        uint64_t flags = irq_save();
        uint64_t before = this_cpu()->ipis_received;
        lapic_test_icr_busy(true);
        bool sent = lapic_send_ipi(lapic_id(), VECTOR_RESCHEDULE);
        lapic_test_icr_busy(false);
        irq_restore(flags);             /* a written IPI arrives now */
        uint64_t arrived = (this_cpu()->ipis_received - before) + ipis_here_after(5000);
        quiet_refusal = !sent && arrived == 0 && lapic_ipi_timeouts() == timeouts + 1;
        preempt_enable();
        KCHECK(!sent);                  /* (a failed check returns: preemption on first) */
    }
    KCHECK(quiet_refusal);
    /* And with the ICR free it is sent and arrives. */
    preempt_disable();
    uint64_t before = this_cpu()->ipis_received;
    bool sent = lapic_send_ipi(lapic_id(), VECTOR_RESCHEDULE);
    for (int i = 0; i < 100 && sent && !delivered; i++)
        delivered = this_cpu()->ipis_received != before || ipis_here_after(1000) > 0;
    preempt_enable();
    KCHECK(sent);
    KCHECK(delivered);
}

/*
 * K1733 (the outside review's ARCH-05): a busy ICR is waited for a TIME,
 * not a number of polls - LAPIC_ICR_WAIT_US (10 ms) by the TSC, with
 * interrupts off - and then the send gives up. The old bound, 2^24 polls
 * of an uncached register, was near a second on real hardware; the test
 * hook gave up after 16 polls, so nothing checked the real bound at all.
 * Now the hook goes through the same wait: it must take at least the
 * bound (by the TSC that measures it, and about as long by the clock) and
 * not much more. Without a TSC rate (the early boot) the wait is a poll
 * count: it ends too, and counts the time-out.
 */
KTEST(a_busy_icr_is_given_up_after_a_bounded_time)
{
    if (lapic_x2apic_mode()) {
        kprintf("(x2APIC: the ICR has no busy bit) ");
        return;
    }
    uint64_t hz = timer_tsc_hz();
    KCHECK(hz >= 1000000u);             /* the bound needs it */
    uint64_t timeouts = lapic_ipi_timeouts();
    preempt_disable();
    uint64_t flags = irq_save();
    lapic_test_icr_busy(true);
    uint64_t t0 = tsc_read_raw(), n0 = timer_uptime_ns();
    bool sent = lapic_send_ipi(lapic_id(), VECTOR_RESCHEDULE);
    uint64_t t1 = tsc_read_raw(), n1 = timer_uptime_ns();
    lapic_test_icr_busy_no_clock(true);
    uint64_t p0 = timer_uptime_ns();
    bool sent_no_clock = lapic_send_ipi(lapic_id(), VECTOR_RESCHEDULE);
    uint64_t p1 = timer_uptime_ns();
    lapic_test_icr_busy(false);
    irq_restore(flags);
    preempt_enable();
    uint64_t tsc_us = (t1 - t0) / (hz / 1000000u);
    uint64_t clock_us = (n1 - n0) / 1000u, polls_us = (p1 - p0) / 1000u;
    kprintf("(busy: given up after %lu us by the TSC, %lu us by the clock; without a TSC "
            "rate after %lu us) ", tsc_us, clock_us, polls_us);
    KCHECK(!sent);
    KCHECK(!sent_no_clock);
    KCHECK_EQ(lapic_ipi_timeouts(), timeouts + 2);
    KCHECK(tsc_us >= LAPIC_ICR_WAIT_US);            /* the whole bound */
    KCHECK(clock_us >= LAPIC_ICR_WAIT_US * 9 / 10); /* (the clock's own rate) */
    KCHECK(tsc_us < 250000);                        /* and not much more */
    KCHECK(polls_us < 1000000);
    /* With the ICR free the usual send works at once. */
    preempt_disable();
    uint64_t f0 = tsc_read_raw();
    bool sent_free = lapic_send_ipi(lapic_id(), VECTOR_RESCHEDULE);
    uint64_t free_us = (tsc_read_raw() - f0) / (hz / 1000000u);
    preempt_enable();
    kprintf("(free: %lu us) ", free_us);
    KCHECK(sent_free);
    KCHECK_EQ(lapic_ipi_timeouts(), timeouts + 2);  /* no wait timed out */
}
