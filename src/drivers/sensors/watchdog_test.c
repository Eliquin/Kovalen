/*
 * watchdog_test.c - the kernel watchdog (watchdog.h).
 *
 *   - the event ring keeps the newest, oldest first, when it wraps;
 *   - the answers: HWINFO_WATCHDOG, and HWINFO_INTERRUPTS version 2 with
 *     every source (and version 1 for a program that asks for less);
 *   - who sees what: interrupt and wake-up counts coarse for anyone but
 *     root (K473, K494), the idle times a kept copy (K494);
 *   - an interrupt storm, faked with self-IPIs on a pool vector;
 *   - a hung kernel thread, made here, reported once with its wait;
 *   - a soft lockup: this thread spinning with preemption off;
 *   - a hard lockup: this thread spinning with interrupts off (SMP only).
 *
 * The thresholds are lowered for a test and put back after it. The
 * checking thread keeps running meanwhile: whichever of it and the test
 * finds the trouble first records it, and the tests look in the ring.
 */
#include "test/ktest.h"
#include "drivers/sensors/watchdog.h"
#include "drivers/sensors/sensors.h"
#include "arch/x86_64/irq_vector.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/tsc.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "proc/syscall_hwinfo.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sched/preempt.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "lib/string.h"

/* ---------------------------------------------------------------- ring -- */

KTEST(watchdog_ring_wraps_keeping_the_newest)
{
    static struct hwinfo_wd_event slots[8], out[16];
    struct wd_ring r;
    wd_ring_init(&r, slots, 8);
    KCHECK_EQ(wd_ring_copy(&r, out, 16), 0);

    struct hwinfo_wd_event e;
    memset(&e, 0, sizeof e);
    for (uint32_t i = 1; i <= 20; i++) {
        e.kind = HWINFO_WD_STORM;
        e.value = i;
        memset(e.text, 'x', sizeof e.text);         /* not terminated: the ring does */
        KCHECK_EQ(wd_ring_push(&r, &e), i);
        if (i == 5) {
            KCHECK_EQ(wd_ring_copy(&r, out, 16), 5);  /* not full yet */
            KCHECK_EQ(out[0].seq, 1);
            KCHECK_EQ(out[4].value, 5);
        }
    }
    /* Twenty in eight slots: 13..20, oldest first. */
    KCHECK_EQ(wd_ring_copy(&r, out, 16), 8);
    for (uint32_t i = 0; i < 8; i++) {
        KCHECK_EQ(out[i].seq, 13 + i);
        KCHECK_EQ(out[i].value, 13 + i);
        KCHECK_EQ(out[i].text[sizeof out[i].text - 1], 0);
    }
    /* Asking for fewer gives the newest. */
    KCHECK_EQ(wd_ring_copy(&r, out, 3), 3);
    KCHECK_EQ(out[0].seq, 18);
    KCHECK_EQ(out[2].seq, 20);
}

/* ----------------------------------------------------------- the ABI -- */

static void count_call(void *context)
{
    __atomic_add_fetch((uint64_t *)context, 1, __ATOMIC_RELAXED);
}

KTEST(watchdog_and_interrupt_sources_answers)
{
    struct hwinfo_watchdog *w = kzalloc(sizeof *w);
    KCHECK(w != NULL);
    if (w == NULL)
        return;
    KCHECK_EQ(hwinfo_fill(HWINFO_WATCHDOG, 0, false, w), 0);
    KCHECK_EQ(w->h.size, sizeof *w);
    KCHECK_EQ(w->h.version, 1);
    KCHECK(w->active & HWINFO_WD_ACTIVE(HWINFO_WD_LOCKUP));
    KCHECK(w->active & HWINFO_WD_ACTIVE(HWINFO_WD_HUNG));
    KCHECK(w->active & HWINFO_WD_ACTIVE(HWINFO_WD_STORM));
    KCHECK(w->period_ms >= 1000);                   /* at most once a second */
    KCHECK(w->hung_s > 0 && w->lockup_s > 0 && w->storm_per_s > 0);
    KCHECK(w->event_count <= HWINFO_WD_EVENTS_MAX);
    KCHECK(w->event_count <= w->total);
    KCHECK(w->mca_banks <= HWINFO_WD_BANKS_MAX);
    for (uint32_t i = 1; i < w->event_count; i++)
        KCHECK(w->events[i].seq > w->events[i - 1].seq);
    kfree(w);

    /* The version follows what the caller asked for. */
    KCHECK_EQ(hwinfo_answer_version(HWINFO_INTERRUPTS, sizeof(struct hwinfo_header)), 1);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_INTERRUPTS, HWINFO_INTERRUPTS_V1_SIZE), 1);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_INTERRUPTS, HWINFO_INTERRUPTS_V2_SIZE - 1), 1);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_INTERRUPTS, HWINFO_INTERRUPTS_V2_SIZE), 2);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_INTERRUPTS, HWINFO_INTERRUPTS_V3_SIZE - 1), 2);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_INTERRUPTS, HWINFO_INTERRUPTS_V3_SIZE), 3);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_INTERRUPTS, sizeof(struct hwinfo_interrupts) - 1), 3);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_INTERRUPTS, sizeof(struct hwinfo_interrupts)), 4);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_WATCHDOG, sizeof(struct hwinfo_watchdog)), 1);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_CPU, sizeof(struct hwinfo_cpu)), 1);

    /* Every source, message vectors included: one of ours shows, named. */
    const char *reason;
    uint8_t vector = 0;
    uint32_t cpu = 0, apic_id = 0;
    static uint64_t calls;
    bool have = irq_vector_usable(&reason) &&
                irq_vector_alloc("watchdog abi test", IRQ_KIND_OTHER, count_call, &calls, -1,
                                 &vector, &cpu, &apic_id) == 0;
    struct hwinfo_interrupts *irq = kzalloc(sizeof *irq);
    KCHECK(irq != NULL);
    if (irq != NULL) {
        KCHECK_EQ(hwinfo_fill(HWINFO_INTERRUPTS, 0, false, irq), 0);
        KCHECK_EQ(irq->h.version, 4);
        KCHECK_EQ(irq->h.size, sizeof *irq);
        KCHECK(irq->source_count <= HWINFO_IRQ_SOURCES_MAX);
        KCHECK(irq->source_count <= irq->source_total);
        bool found = false;
        for (uint32_t i = 0; i < irq->source_count; i++) {
            const struct hwinfo_irq_source *s = &irq->sources[i];
            KCHECK(s->kind >= HWINFO_IRQ_LEGACY && s->kind <= HWINFO_IRQ_OTHER);
            KCHECK(memchr(s->name, 0, sizeof s->name) != NULL);
            if (s->kind == HWINFO_IRQ_LEGACY)
                KCHECK(s->line < 16 && s->vector == 32 + s->line);
            if (have && s->vector == vector && strcmp(s->name, "watchdog abi test") == 0) {
                KCHECK_EQ(s->kind, HWINFO_IRQ_OTHER);
                KCHECK_EQ(s->cpu, cpu);
                KCHECK_EQ(s->line, 0xFF);
                found = true;
            }
        }
        KCHECK(found || !have);
        kfree(irq);
    }
    if (have)
        irq_vector_free(vector);
}

/* K473: HWINFO_INTERRUPTS is exact for root and rounded down to
 * HWINFO_INTERRUPTS_COARSE for anyone else, so nobody but root can time
 * key presses by the keyboard line. A pool vector of our own, fired a
 * known number of times with self-IPIs (one at a time: two sent at once
 * may merge in the APIC), gives a count only this test changes. */
static void fire_until(uint32_t apic_id, uint8_t vector, uint64_t *calls, uint64_t want)
{
    for (int tries = 0; tries < 1000 && __atomic_load_n(calls, __ATOMIC_RELAXED) < want;
         tries++) {
        uint64_t before = __atomic_load_n(calls, __ATOMIC_RELAXED);
        lapic_send_ipi(apic_id, vector);
        for (int spin = 0; spin < 1000000 && __atomic_load_n(calls, __ATOMIC_RELAXED) == before;
             spin++)
            cpu_relax();
    }
}

/* Our source's count in an answer, or UINT64_MAX when it is not listed. */
static uint64_t our_count(const struct hwinfo_interrupts *q, uint8_t vector)
{
    for (uint32_t i = 0; i < q->source_count && i < HWINFO_IRQ_SOURCES_MAX; i++)
        if (q->sources[i].vector == vector &&
            strcmp(q->sources[i].name, "hwinfo coarse test") == 0)
            return q->sources[i].count;
    return UINT64_MAX;
}

KTEST(hwinfo_interrupts_is_exact_for_root_and_coarse_for_others)
{
    const char *reason;
    if (!irq_vector_usable(&reason))
        return;                         /* no local APIC: no pool vectors */
    static uint64_t calls;
    calls = 0;
    uint8_t vector;
    uint32_t cpu, apic_id;
    KCHECK_EQ(irq_vector_alloc("hwinfo coarse test", IRQ_KIND_OTHER, count_call, &calls, -1,
                               &vector, &cpu, &apic_id), 0);
    struct hwinfo_interrupts *root = kzalloc(sizeof *root);
    struct hwinfo_interrupts *other = kzalloc(sizeof *other);
    KCHECK(root != NULL && other != NULL);
    if (root == NULL || other == NULL) {
        kfree(root);
        kfree(other);
        irq_vector_free(vector);
        return;
    }
    /* 5 interrupts: root sees 5, anyone else 0; then 21: 21 and 16. (The
     * dispatcher counts before it calls the handler, so once `calls` says
     * N the source's count is N.) */
    static const uint64_t steps[][2] = { { 5, 0 }, { 21, 16 } };
    for (size_t k = 0; k < sizeof steps / sizeof steps[0]; k++) {
        fire_until(apic_id, vector, &calls, steps[k][0]);
        KCHECK_EQ(__atomic_load_n(&calls, __ATOMIC_RELAXED), steps[k][0]);
        KCHECK_EQ(hwinfo_fill(HWINFO_INTERRUPTS, 0, true, root), 0);
        KCHECK_EQ(hwinfo_fill(HWINFO_INTERRUPTS, 0, false, other), 0);
        KCHECK_EQ(our_count(root, vector), steps[k][0]);
        KCHECK_EQ(our_count(other, vector), steps[k][1]);
    }
    /* The flag says which; the header and the layout are the same. */
    KCHECK(!(root->h.flags & HWINFO_FLAG_COARSE));
    KCHECK(other->h.flags & HWINFO_FLAG_COARSE);
    KCHECK_EQ(other->h.version, 4);
    KCHECK_EQ(other->h.size, sizeof *other);
    KCHECK_EQ(other->cpu_count, root->cpu_count);
    /* Every count anyone else gets is a whole number of steps. */
    const uint64_t m = HWINFO_INTERRUPTS_COARSE - 1;
    for (int line = 0; line < 16; line++)
        KCHECK_EQ(other->irq[line] & m, 0);
    KCHECK_EQ(other->spurious & m, 0);
    for (uint32_t i = 0; i < other->source_count && i < HWINFO_IRQ_SOURCES_MAX; i++)
        KCHECK_EQ(other->sources[i].count & m, 0);
    for (uint32_t i = 0; i < other->cpu_count && i < HWINFO_CPUS_MAX; i++) {
        KCHECK_EQ(other->cpus[i].timer_ticks & m, 0);
        KCHECK_EQ(other->cpus[i].ipis & m, 0);
        KCHECK_EQ(other->cpus[i].shootdowns & m, 0);
        KCHECK_EQ(other->cpu_idle[i].ticks & m, 0);
        KCHECK_EQ(other->cpu_idle[i].sleeps & m, 0);
        /* Read after root's and only rounded down: within one step. */
        KCHECK(other->cpus[i].timer_ticks + m >= root->cpus[i].timer_ticks);
    }
    kfree(root);
    kfree(other);
    irq_vector_free(vector);
}

/* K494: cpu_idle[] for anyone but root is one kept copy, read again at
 * most once every HWINFO_IDLE_KEPT_MS, with the moment it was read; for
 * root it is read now. A key press ends an idle processor's sleep, and
 * its sleep_us steps by the whole sleep then, so an exact live answer
 * timed every press however it was rounded. */
static uint64_t slept_us(const struct hwinfo_interrupts *q)
{
    uint64_t us = 0;
    for (uint32_t i = 0; i < q->cpu_count && i < HWINFO_CPUS_MAX; i++)
        us += q->cpu_idle[i].sleep_us;
    return us;
}

KTEST(hwinfo_idle_times_are_a_kept_copy_for_others_and_live_for_root)
{
    struct hwinfo_interrupts *a = kzalloc(sizeof *a), *b = kzalloc(sizeof *b);
    struct hwinfo_interrupts *r = kzalloc(sizeof *r);
    KCHECK(a != NULL && b != NULL && r != NULL);
    if (a == NULL || b == NULL || r == NULL) {
        kfree(a);
        kfree(b);
        kfree(r);
        return;
    }
    hwinfo_idle_kept_forget();
    KCHECK_EQ(hwinfo_fill(HWINFO_INTERRUPTS, 0, false, a), 0);
    /* This thread sleeps: the processors idle meanwhile (on one CPU as
     * on four), so their live sleep times grow. */
    thread_sleep_ms(200);
    KCHECK_EQ(hwinfo_fill(HWINFO_INTERRUPTS, 0, false, b), 0);
    KCHECK_EQ(hwinfo_fill(HWINFO_INTERRUPTS, 0, true, r), 0);
    KCHECK_EQ(b->h.version, 4);
    /* Anyone else: the same copy, the same moment, every entry alike -
     * as long as b was read within HWINFO_IDLE_KEPT_MS of a. Root's r was
     * read after b, so r's moment bounds b's (a host that stalled this
     * thread for most of a second would otherwise fail the test). */
    if (r->idle_sampled_us - a->idle_sampled_us < (uint64_t)HWINFO_IDLE_KEPT_MS * 1000) {
        KCHECK_EQ(b->idle_sampled_us, a->idle_sampled_us);
        KCHECK_EQ(b->cpu_count, a->cpu_count);
        KCHECK(memcmp(b->cpu_idle, a->cpu_idle, sizeof a->cpu_idle) == 0);
    } else {
        kprintf("      (this thread slept past the kept copy's second: not compared)\n");
    }
    /* The copy lines up with cpus[] (its index is the CPU's). */
    for (uint32_t i = 0; i < b->cpu_count && i < HWINFO_CPUS_MAX; i++)
        KCHECK_EQ(b->cpu_idle[i].index, r->cpu_idle[i].index);
    /* Root: read now, so later, and the sleeps since are in it. */
    KCHECK(r->idle_sampled_us >= a->idle_sampled_us + 200 * 1000);
    KCHECK(slept_us(r) > slept_us(a));
    KCHECK(!(r->h.flags & HWINFO_FLAG_COARSE));
    /* Once the copy is HWINFO_IDLE_KEPT_MS old, the next answer is a new
     * one: later, and never behind the old one. */
    thread_sleep_ms(HWINFO_IDLE_KEPT_MS);
    KCHECK_EQ(hwinfo_fill(HWINFO_INTERRUPTS, 0, false, b), 0);
    KCHECK(b->idle_sampled_us >= a->idle_sampled_us + (uint64_t)HWINFO_IDLE_KEPT_MS * 1000);
    KCHECK(slept_us(b) >= slept_us(r));
    for (uint32_t i = 0; i < b->cpu_count && i < HWINFO_CPUS_MAX; i++) {
        KCHECK(b->cpu_idle[i].sleep_us >= a->cpu_idle[i].sleep_us);
        KCHECK(b->cpu_idle[i].tickless_us >= a->cpu_idle[i].tickless_us);
        KCHECK(b->cpu_idle[i].sleeps >= a->cpu_idle[i].sleeps);
    }
    kfree(a);
    kfree(b);
    kfree(r);
}

/* K494: HWINFO_WAKEUPS' per-processor counts are rounded down for anyone
 * but root, as HWINFO_INTERRUPTS' (K473), with HWINFO_FLAG_COARSE. */
KTEST(hwinfo_wakeups_processor_counts_are_coarse_for_others)
{
    struct hwinfo_wakeups *root = kzalloc(sizeof *root), *other = kzalloc(sizeof *other);
    KCHECK(root != NULL && other != NULL);
    if (root == NULL || other == NULL) {
        kfree(root);
        kfree(other);
        return;
    }
    KCHECK_EQ(hwinfo_fill(HWINFO_WAKEUPS, 0, true, root), 0);
    KCHECK_EQ(hwinfo_fill(HWINFO_WAKEUPS, 0, false, other), 0);
    KCHECK(!(root->h.flags & HWINFO_FLAG_COARSE));
    KCHECK(other->h.flags & HWINFO_FLAG_COARSE);
    KCHECK(other->cpu_count >= 1);
    KCHECK_EQ(other->cpu_count, root->cpu_count);
    const uint64_t m = HWINFO_INTERRUPTS_COARSE - 1;
    for (uint32_t i = 0; i < other->cpu_count && i < HWINFO_CPUS_MAX; i++) {
        const struct hwinfo_wakeup_cpu *o = &other->cpus[i], *r = &root->cpus[i];
        KCHECK_EQ(o->index, r->index);
        KCHECK_EQ(o->timer_interrupts & m, 0);
        KCHECK_EQ(o->resched_ipis & m, 0);
        KCHECK_EQ(o->tlb_ipis & m, 0);
        KCHECK_EQ(o->shootdowns & m, 0);
        KCHECK_EQ(o->lazy_tlb_flushes & m, 0);
        KCHECK_EQ(o->idle_sleeps & m, 0);
        /* Read after root's and only rounded down: within one step of it
         * or above it, never more than a step below. */
        KCHECK(o->timer_interrupts + m >= r->timer_interrupts);
        KCHECK(o->idle_sleeps + m >= r->idle_sleeps);
    }
    kfree(root);
    kfree(other);
}

/* --------------------------------------------------------------- storm -- */

KTEST(watchdog_notices_an_interrupt_storm)
{
    const char *reason;
    if (!irq_vector_usable(&reason))
        return;                         /* no local APIC: no pool vectors */
    static uint64_t calls;
    calls = 0;
    uint8_t vector;
    uint32_t cpu, apic_id;
    KCHECK_EQ(irq_vector_alloc("watchdog storm test", IRQ_KIND_OTHER, count_call, &calls, -1,
                               &vector, &cpu, &apic_id), 0);
    struct watchdog_limits saved = watchdog_get_limits(), low = saved;
    low.storm_per_s = 4000;
    watchdog_set_limits(&low);
    watchdog_check_now();               /* the counts before                */

    /* Self-IPIs as fast as they are taken: one at a time (two sent at
     * once may merge in the APIC), for 400 ms. */
    uint64_t start = timer_uptime_ms(), sent = 0;
    while (timer_uptime_ms() - start < 400) {
        uint64_t before = __atomic_load_n(&calls, __ATOMIC_RELAXED);
        lapic_send_ipi(apic_id, vector);
        sent++;
        for (int spin = 0; spin < 1000000 && __atomic_load_n(&calls, __ATOMIC_RELAXED) == before;
             spin++)
            cpu_relax();
    }
    uint64_t took = timer_uptime_ms() - start;
    watchdog_check_now();
    uint64_t rate = took ? calls * 1000 / took : 0;
    kprintf("    (%lu self-IPIs in %lu ms: %lu a second)\n", calls, took, rate);
    KCHECK(rate > 2 * low.storm_per_s);         /* the test made a storm */

    struct hwinfo_wd_event e;
    KCHECK(watchdog_find_events(HWINFO_WD_STORM, "watchdog storm test", &e) >= 1);
    KCHECK_EQ(e.kind, HWINFO_WD_STORM);
    KCHECK(e.value > low.storm_per_s);
    KCHECK_EQ(e.cpu, cpu);

    watchdog_set_limits(&saved);
    irq_vector_free(vector);
}

/* --------------------------------------------------------- hung thread -- */

static struct spinlock hang_lock = SPINLOCK_INIT("watchdog test");
static struct wait_queue hang_queue = WAIT_QUEUE_INIT(hang_queue, "watchdog test wait");
static volatile bool hang_release;

static int hang_main(void *argument)
{
    bool idle = argument != NULL;
    uint64_t flags = spin_lock_irqsave(&hang_lock);
    while (!hang_release) {
        if (idle)       /* the same wait, saying it is idle (K126) */
            wait_queue_wait_idle(&hang_queue, &hang_lock, WAIT_FOREVER);
        else
            wait_queue_wait(&hang_queue, &hang_lock, WAIT_FOREVER); /* uninterruptible */
    }
    spin_unlock_irqrestore(&hang_lock, flags);
    return 0;
}

KTEST(watchdog_notices_a_hung_kernel_thread_once)
{
    struct watchdog_limits saved = watchdog_get_limits(), low = saved;
    low.hung_s = 2;
    watchdog_set_limits(&low);
    hang_release = false;
    struct thread *t = thread_create("wd-hung-test", hang_main, NULL);
    struct thread *idle = thread_create("wd-idle-test", hang_main, (void *)1);
    KCHECK(t != NULL);
    KCHECK(idle != NULL);
    if (t == NULL || idle == NULL) {
        hang_release = true;
        uint64_t flags = spin_lock_irqsave(&hang_lock);
        wait_queue_wake_all(&hang_queue);
        spin_unlock_irqrestore(&hang_lock, flags);
        if (t != NULL)
            thread_join(t);
        if (idle != NULL)
            thread_join(idle);
        watchdog_set_limits(&saved);
        return;
    }
    struct hwinfo_wd_event e;
    uint64_t deadline = timer_uptime_ms() + 8000;
    while (watchdog_find_events(HWINFO_WD_HUNG, "'wd-hung-test'", &e) == 0 &&
           timer_uptime_ms() < deadline) {
        watchdog_check_now();
        thread_sleep_ms(250);
    }
    KCHECK_EQ(watchdog_find_events(HWINFO_WD_HUNG, "'wd-hung-test'", &e), 1);
    KCHECK(strstr(e.text, "watchdog test wait") != NULL);       /* the wait site */
    KCHECK(strstr(e.text, "kernel") != NULL);
    KCHECK(e.value >= 2);
    /* Still waiting, a few rounds later: still logged once. */
    for (int i = 0; i < 3; i++) {
        thread_sleep_ms(300);
        watchdog_check_now();
    }
    KCHECK_EQ(watchdog_find_events(HWINFO_WD_HUNG, "'wd-hung-test'", NULL), 1);
    /* The idle one waited as long on the same queue: never reported, and
     * the snapshot says why. */
    KCHECK_EQ(watchdog_find_events(HWINFO_WD_HUNG, "'wd-idle-test'", NULL), 0);
    struct thread_wait_info *snap = kzalloc(64 * sizeof *snap);
    if (snap != NULL) {
        size_t n = thread_wait_snapshot(snap, 64);
        int seen = 0;
        for (size_t i = 0; i < n && i < 64; i++) {
            if (strcmp(snap[i].name, "wd-idle-test") == 0) {
                KCHECK(snap[i].idle);
                seen |= 1;
            } else if (strcmp(snap[i].name, "wd-hung-test") == 0) {
                KCHECK(!snap[i].idle);
                seen |= 2;
            }
        }
        KCHECK_EQ(seen, 3);
        kfree(snap);
    }

    /* Anything else that looked hung with a 2 s limit (for the record:
     * a long but normal wait not marked idle with wait_queue_wait_idle). */
    struct hwinfo_watchdog *w = kzalloc(sizeof *w);
    if (w != NULL) {
        watchdog_read(w);
        for (uint32_t i = 0; i < w->event_count; i++)
            if (w->events[i].kind == HWINFO_WD_HUNG &&
                strstr(w->events[i].text, "'wd-hung-test'") == NULL)
                kprintf("    (also: %s)\n", w->events[i].text);
        kfree(w);
    }

    uint64_t flags = spin_lock_irqsave(&hang_lock);
    hang_release = true;
    wait_queue_wake_all(&hang_queue);
    spin_unlock_irqrestore(&hang_lock, flags);
    KCHECK_EQ(thread_join(t), 0);
    KCHECK_EQ(thread_join(idle), 0);
    watchdog_set_limits(&saved);
}

/* --------------------------------------------------------- soft lockup -- */

KTEST(watchdog_notices_a_soft_lockup)
{
    struct watchdog_limits saved = watchdog_get_limits(), low = saved;
    low.lockup_s = 2;
    watchdog_set_limits(&low);
    uint64_t before = watchdog_count(HWINFO_WD_LOCKUP);

    /* This thread keeps its CPU with preemption off - interrupts on, so
     * the CPU's tick keeps running and sees it - until the watchdog has
     * seen it, at most 5 s. */
    preempt_disable();
    uint64_t start = timer_uptime_ms();
    while (watchdog_count(HWINFO_WD_LOCKUP) == before && timer_uptime_ms() - start < 5000)
        cpu_relax();
    preempt_enable();
    uint64_t took = timer_uptime_ms() - start;
    watchdog_check_now();               /* logs it */

    KCHECK(watchdog_count(HWINFO_WD_LOCKUP) > before);
    KCHECK(took >= 900);                /* not long before the limit */
    struct hwinfo_wd_event e;
    char needle[48];
    ksnprintf(needle, sizeof needle, "'%s'", thread_current_name());
    KCHECK(watchdog_find_events(HWINFO_WD_LOCKUP, needle, &e) >= 1);
    KCHECK(strstr(e.text, "preemption off") != NULL);
    KCHECK(e.value >= 2);
    watchdog_set_limits(&saved);
}

/* --------------------------------------------------------- hard lockup -- */

/*
 * One try: this CPU spins with interrupts off until a hard lockup is
 * recorded (or about 40 s). Returns this CPU's index; *found gets the
 * newest hard lockup recorded for it during the try, if any.
 *
 * NO OTHER CPU WAITS FOR US (K370). A CPU that changes kernel mappings
 * meanwhile asks every other CPU for a TLB shootdown and waits for the
 * answers in post_and_wait (arch/x86_64/smp.c) with its own interrupts
 * off - holding the kernel page tables' lock. Were this CPU not to
 * answer, that CPU would stop ticking too and be reported instead, at
 * post_and_wait (K370, seen once in a full run; provoked here with an
 * unmap during the spin: "cpu2 ... at post_and_wait+0x52"), and a third
 * CPU wanting the page tables' lock would wait past the spinlock
 * deadlock limit of 5 s and panic (provoked too). So the spin answers
 * those requests by polling, as a contended spinlock's wait does
 * (smp_service_requests): interrupts stay off, the tick stays stopped -
 * the hard lockup the watchdog must find - but nobody else is held up.
 *
 * Any other wait for this CPU (a pause of the others) could still get its
 * waiter reported first: such a try proves nothing about this test's
 * loop, so the caller repeats it. This CPU's own report is the one
 * checked, found by its "cpuN" in the text.
 */
static uint32_t hard_lockup_try(uint64_t after_seq, bool *found, struct hwinfo_wd_event *e)
{
    uint64_t before = watchdog_count(HWINFO_WD_LOCKUP);
    /* Interrupts off: this CPU's tick stops, and its buddy's watcher
     * notices, NMIs us and records where we were. The clock does not
     * run here meanwhile (no tick), so the limit is counted in TSC:
     * at most 40 s at 1 GHz, less on a faster CPU. */
    bool was_on = interrupts_enabled();
    interrupts_disable();
    uint32_t me = this_cpu_index();
    uint64_t start = tsc_read_raw();
    while (watchdog_count(HWINFO_WD_LOCKUP) == before &&
           tsc_read_raw() - start < 40000000000ull) {
        smp_service_requests();         /* see the top */
        cpu_relax();
    }
    if (was_on)
        interrupts_enable();
    watchdog_check_now();               /* logs it */
    char needle[40];
    ksnprintf(needle, sizeof needle, "hard lockup: cpu%u ", me);
    *found = watchdog_find_events(HWINFO_WD_LOCKUP, needle, e) >= 1 && e->seq > after_seq;
    return me;
}

KTEST(watchdog_notices_a_hard_lockup_and_finds_where)
{
    /* It takes another CPU to see one: with a single CPU there is no
     * buddy, and nothing to test (`make test` runs with one; run with
     * TEST_SMP=4 to exercise this). */
    uint32_t online = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (cpu_at(i) != NULL && (i == 0 || cpu_at(i)->online))
            online++;
    if (online < 2) {
        kprintf("(one CPU: skipped) ");
        return;
    }
    struct watchdog_limits saved = watchdog_get_limits(), low = saved;
    low.hard_s = 2;
    /* Every report logged: past log_per_min lockups in a minute (this
     * test repeated, `make test-one REPEAT=N`) they are only counted, and
     * the check below needs this try's own report in the ring. */
    low.log_per_min = UINT32_MAX;
    watchdog_set_limits(&low);
    uint64_t before = watchdog_count(HWINFO_WD_LOCKUP);

    /* Where the ring stands: only reports newer than this count. */
    struct hwinfo_wd_event e;
    uint64_t last_seq = watchdog_find_events(HWINFO_WD_LOCKUP, NULL, &e) >= 1 ? e.seq : 0;
    bool found = false;
    uint32_t me = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        me = hard_lockup_try(last_seq, &found, &e);
        if (found)
            break;
        /* Not this CPU's report: what was recorded instead? Only another
         * CPU's hard lockup (one that waited for this CPU meanwhile) is a
         * reason to try again; nothing at all fails below. */
        struct hwinfo_wd_event other;
        if (watchdog_find_events(HWINFO_WD_LOCKUP, "hard lockup", &other) == 0 ||
            other.seq <= last_seq)
            break;
        kprintf("(try %d: another CPU was caught instead: %s) ", attempt + 1, other.text);
        last_seq = other.seq;
    }
    watchdog_set_limits(&saved);

    KCHECK(watchdog_count(HWINFO_WD_LOCKUP) > before);
    /* This CPU's own report. */
    KCHECK(found);
    if (!found)
        return;
    KCHECK_EQ(e.cpu, me);
    KCHECK(strstr(e.text, "interrupts off") != NULL);
    /* The NMI caught us in this test's loop (not, as K370 once saw for
     * another CPU, in a shootdown's wait): the loop, or what it calls. */
    bool in_loop = strstr(e.text, "hard_lockup_try") != NULL ||
                   strstr(e.text, "watchdog_notices_a_hard_lockup") != NULL ||
                   strstr(e.text, "tsc_read") != NULL || strstr(e.text, "watchdog_count") != NULL ||
                   strstr(e.text, "smp_handle_requests") != NULL;
    if (!in_loop)
        kprintf("(cpu%u's report: %s) ", me, e.text);
    KCHECK(in_loop);
    KCHECK(e.value >= 2);
}
