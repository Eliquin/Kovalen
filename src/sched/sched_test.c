/*
 * sched_test.c - tests for threads, the scheduler and wait queues.
 *
 * A RULE FOR THESE TESTS: a failed KCHECK returns from the test at once.
 * If threads were still running at that point, they would keep using the
 * test's data after it is gone. So every test first joins all its threads,
 * and only THEN checks the results. Shared data is `static`.
 */
#include <stdint.h>
#include "sched/thread.h"
#include "sched/wait.h"
#include "drivers/timer.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "mm/leakcheck.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"
#include "sched/clock.h"
#include "arch/x86_64/percpu.h"
#include "sync/spinlock.h"
#include "lib/kprintf.h"

static int return_double(void *argument)
{
    return (int)(uintptr_t)argument * 2;
}

static int exit_early(void *argument)
{
    thread_exit((int)(uintptr_t)argument);
}

KTEST(thread_runs_and_join_returns_its_exit_code)
{
    struct thread *a = thread_create("double", return_double, (void *)21);
    struct thread *b = thread_create("exit early", exit_early, (void *)7);
    KCHECK(a != NULL && b != NULL);
    int code_a = thread_join(a);
    int code_b = thread_join(b);
    KCHECK_EQ(code_a, 42);
    KCHECK_EQ(code_b, 7);
}

KTEST(thread_join_after_the_thread_already_finished)
{
    struct thread *t = thread_create("quick", return_double, (void *)5);
    KCHECK(t != NULL);
    thread_sleep_ms(20);              /* it has long finished by now */
    KCHECK_EQ(thread_join(t), 10);
}

static uint64_t free_pages(void)
{
    struct pmm_stats s;
    pmm_get_stats(&s);
    return s.free_pages;
}

static uint64_t live_allocations(void)
{
    struct kheap_stats s;
    kheap_get_stats(&s);
    return s.live_allocations;
}

KTEST(threads_give_back_all_their_memory)
{
    /* Warm up once, so caches inside the heap are already filled and
     * don't count as a "leak". */
    struct thread *warmup = thread_create("warmup", return_double, NULL);
    KCHECK(warmup != NULL);           /* thread_join(NULL) would panic (K591) */
    if (warmup == NULL)
        return;
    thread_join(warmup);
    /* Measured with mm/leakcheck.h: the number of free pages alone also
     * moves with how many kernel page tables the stacks' addresses happen
     * to need, which depends on what earlier tests left where. */
    struct mem_snapshot mem_before, mem_after;
    mem_snapshot_now(&mem_before);
    struct sched_stats stats_before;
    sched_get_stats(&stats_before);

    enum { BATCH = 20, ROUNDS = 5 };
    static struct thread *batch[BATCH];
    int sum = 0;
    for (int round = 0; round < ROUNDS; round++) {
        for (int i = 0; i < BATCH; i++)
            batch[i] = thread_create("batch", return_double, (void *)(uintptr_t)i);
        for (int i = 0; i < BATCH; i++)
            if (batch[i] != NULL)
                sum += thread_join(batch[i]);
    }
    /* Detached threads must clean up after themselves too. */
    for (int i = 0; i < BATCH; i++) {
        struct thread *t = thread_create("detached", return_double, NULL);
        if (t != NULL)
            thread_detach(t);
    }
    bool settled = mem_settle_like(&mem_before, 5000, &mem_after);   /* they run and exit */

    struct sched_stats stats_after;
    sched_get_stats(&stats_after);
    KCHECK_EQ(sum, ROUNDS * (BATCH * (BATCH - 1)));   /* 2 * (0+1+...+19) per round */
    KCHECK_EQ(stats_after.threads, stats_before.threads);
    KCHECK(stats_after.context_switches > stats_before.context_switches);
    KCHECK(settled);
    KCHECK_EQ(mem_after.heap_allocations, mem_before.heap_allocations);
    KCHECK_EQ(mem_after.comparable_pages, mem_before.comparable_pages);
    KCHECK_EQ(mem_after.empty_kernel_tables, 0);
}

/* --- preemption: a thread that never gives up the CPU voluntarily --- */

static volatile bool spin_stop;
static volatile uint64_t spin_counts[3];

static int spin_forever(void *argument)
{
    volatile uint64_t *counter = argument;
    while (!spin_stop)
        (*counter)++;                 /* no sleeping, no yielding */
    return 0;
}

KTEST(preemption_shares_the_cpu_between_busy_threads)
{
    spin_stop = false;
    struct thread *spinners[3];
    for (int i = 0; i < 3; i++) {
        spin_counts[i] = 0;
        spinners[i] = thread_create("spinner", spin_forever, (void *)&spin_counts[i]);
    }

    /* If preemption didn't work, the first spinner would keep the CPU
     * forever and this sleep would never end. */
    uint64_t start = timer_uptime_ms();
    thread_sleep_ms(200);
    uint64_t slept = timer_uptime_ms() - start;
    spin_stop = true;
    for (int i = 0; i < 3; i++)
        if (spinners[i] != NULL)
            thread_join(spinners[i]);

    for (int i = 0; i < 3; i++) {
        KCHECK(spinners[i] != NULL);
        KCHECK(spin_counts[i] > 0);   /* every spinner got CPU time */
    }
    KCHECK(slept >= 200 && slept < 400);
}

KTEST(sleep_lasts_at_least_as_long_as_asked)
{
    static const uint64_t durations[] = { 1, 10, 55 };
    for (size_t i = 0; i < 3; i++) {
        uint64_t start = timer_ticks();
        thread_sleep_ms(durations[i]);
        uint64_t elapsed = timer_ticks_to_ms(timer_ticks() - start);
        KCHECK(elapsed >= durations[i]);
        KCHECK(elapsed <= durations[i] + 20);
    }
}

KTEST(timer_conversions_round_correctly)
{
    KCHECK_EQ(timer_ms_to_ticks(0), 0);
    KCHECK(timer_ticks_to_ms(timer_ms_to_ticks(1)) >= 1);
    KCHECK(timer_ticks_to_ms(timer_ms_to_ticks(1000)) >= 1000);
    KCHECK(timer_ms_to_ticks(1000) <= 1001);
    /* An hour of ticks is an hour (within the crystal's rounding). */
    uint64_t hour = timer_ticks_to_ms(timer_ms_to_ticks(3600000));
    KCHECK(hour >= 3600000 && hour <= 3600001);
    /* Absurd values don't overflow into tiny ones. */
    KCHECK(timer_ms_to_ticks(UINT64_MAX) > timer_ms_to_ticks(1000000000));
}

/* --- wait queues --- */

/* The event and the counter are protected by a lock, as wait.h demands:
 * with several CPUs, interrupts off alone would not keep the waker from
 * setting the event between a waiter's check and its sleep. */
static struct wait_queue test_queue = WAIT_QUEUE_INIT(test_queue, "test");
static struct spinlock test_lock = SPINLOCK_INIT("wait test");
static bool test_event;
static int woken_count;

static int wait_for_event(void *argument)
{
    (void)argument;
    uint64_t flags = spin_lock_irqsave(&test_lock);
    while (!test_event)
        wait_queue_wait(&test_queue, &test_lock, WAIT_FOREVER);
    woken_count++;
    spin_unlock_irqrestore(&test_lock, flags);
    return 0;
}

KTEST(wait_queue_wakes_every_waiter)
{
    test_event = false;
    woken_count = 0;
    enum { N = 5 };
    struct thread *waiters[N];
    for (int i = 0; i < N; i++)
        waiters[i] = thread_create("waiter", wait_for_event, NULL);
    thread_sleep_ms(20);              /* all of them are asleep by now */

    uint64_t flags = spin_lock_irqsave(&test_lock);
    int asleep = woken_count;
    test_event = true;
    size_t woken = wait_queue_wake_all(&test_queue);
    spin_unlock_irqrestore(&test_lock, flags);
    for (int i = 0; i < N; i++)
        if (waiters[i] != NULL)
            thread_join(waiters[i]);

    KCHECK_EQ(asleep, 0);
    KCHECK_EQ(woken, N);
    KCHECK_EQ(woken_count, N);
    KCHECK(wait_queue_empty(&test_queue));
}

KTEST(wait_queue_timeout_and_early_wakeup)
{
    struct wait_queue queue;
    wait_queue_init(&queue, "local");

    /* Nobody wakes us: times out after the deadline. */
    uint64_t start = timer_uptime_ms();
    uint64_t flags = irq_save();
    int result = wait_queue_wait(&queue, NULL, timer_deadline_ms(30));
    irq_restore(flags);
    uint64_t waited = timer_uptime_ms() - start;
    KCHECK_EQ(result, -ETIMEDOUT);
    KCHECK(waited >= 30);
    KCHECK(wait_queue_empty(&queue));     /* we were taken off the queue */

    /* A deadline in the past doesn't sleep at all. */
    flags = irq_save();
    result = wait_queue_wait(&queue, NULL, timer_ticks());
    irq_restore(flags);
    KCHECK_EQ(result, -ETIMEDOUT);
}

KTEST(thread_create_fails_cleanly_without_memory)
{
    /* (The page cache gives nothing back meanwhile: the counts are exact.) */
    pmm_shortage_handler saved = pmm_set_shortage_handler(NULL);
    uint64_t allocations_before = live_allocations();
    uint64_t pages_before = free_pages();

    /* Take every free page, then try to create a thread. */
    phys_addr_t list = PHYS_NULL;
    for (;;) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = list;
        list = page;
    }
    struct thread *t = thread_create("doomed", return_double, NULL);
    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    pmm_set_shortage_handler(saved);
    if (t != NULL)
        thread_join(t);

    KCHECK(t == NULL);
    KCHECK_EQ(live_allocations(), allocations_before);
    /* Page tables created on the way may stay (kernel-half tables are
     * kept), and the heap may keep one cached slab page. */
    KCHECK(pages_before - free_pages() <= 3);
}

/*
 * The step that keeps the wall clock inside the date chip's second
 * (clock.c, KEEPING CLOCK_REALTIME INSIDE THE SECOND), on made-up times:
 * inside the second nothing moves; behind it the offset grows to the
 * second's first nanosecond; past it the offset shrinks to its last and
 * the clock stands there; across many readings it never goes back.
 */
KTEST(realtime_clamp_keeps_the_wall_clock_inside_the_chips_second)
{
    const int64_t S = 1000000000;
    const int64_t low = 1700000000 * S;         /* the chip says this second */
    int64_t offset = low - 5 * S;               /* realtime = mono + offset */

    /* Inside the second: returned as is, offset untouched. */
    KCHECK_EQ(clock_realtime_clamp_for_tests(5 * S + 123, low, &offset), low + 123);
    KCHECK_EQ(offset, low - 5 * S);

    /* Behind the second (the clock ran slow): moved up to its start. */
    int64_t behind = low - 5 * S - 40;
    offset = behind;
    KCHECK_EQ(clock_realtime_clamp_for_tests(5 * S, low, &offset), low);
    KCHECK_EQ(offset, low - 5 * S);

    /* Past the second (the clock runs fast): held at its last ns... */
    offset = low - 5 * S;
    KCHECK_EQ(clock_realtime_clamp_for_tests(6 * S + 7, low, &offset), low + S - 1);
    KCHECK_EQ(offset, low - 5 * S - 8);
    /* ...and it stands there while the chip still says this second... */
    KCHECK_EQ(clock_realtime_clamp_for_tests(6 * S + 500, low, &offset), low + S - 1);
    /* ...then moves on smoothly when the chip's next second begins. */
    int64_t next = clock_realtime_clamp_for_tests(6 * S + 600, low + S, &offset);
    KCHECK(next >= low + S && next < low + 2 * S);

    /* Many readings, the chip's second stepping now and then, the
     * monotonic clock 2 % fast: never backwards, never outside. */
    offset = low;
    int64_t chip = low, last = 0;
    bool ok = true;
    for (int64_t mono = 0; mono < 10 * S && ok; mono += 3333333) {
        if ((mono * 100 / 102) / S > (chip - low) / S)
            chip += S;                          /* the chip ticks */
        int64_t t = clock_realtime_clamp_for_tests(mono, chip, &offset);
        ok = t >= last && t >= chip && t < chip + S;
        last = t;
    }
    KCHECK(ok);
}

/*
 * wait_queue_wake_one_sync (wait.h, K364): a thread woken by a waker that
 * then waits itself runs on the waker's CPU. Twenty rounds: the helper
 * sleeps; this thread wakes it with the sync call and waits; the helper
 * notes the CPU it runs on and wakes us back. An idle CPU's tick may
 * steal it now and then, so most rounds - not all - must stay put.
 */
static struct spinlock sync_lock = SPINLOCK_INIT("sync wake test");
static struct wait_queue sync_helper_queue = WAIT_QUEUE_INIT(sync_helper_queue, "sync helper");
static struct wait_queue sync_main_queue = WAIT_QUEUE_INIT(sync_main_queue, "sync main");
static volatile int sync_turn, sync_helper_cpu;
static volatile bool sync_quit;

static int sync_helper(void *argument)
{
    (void)argument;
    uint64_t flags = spin_lock_irqsave(&sync_lock);
    for (;;) {
        while (sync_turn != 1 && !sync_quit)
            wait_queue_wait(&sync_helper_queue, &sync_lock, WAIT_FOREVER);
        if (sync_quit)
            break;
        sync_helper_cpu = (int)this_cpu_index();
        sync_turn = 0;
        wait_queue_wake_one(&sync_main_queue);
    }
    spin_unlock_irqrestore(&sync_lock, flags);
    return 0;
}

KTEST(a_sync_wakeup_runs_the_woken_thread_on_the_wakers_cpu)
{
    sync_turn = 0;
    sync_quit = false;
    struct thread *t = thread_create("sync helper", sync_helper, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    thread_sleep_ms(20);                /* it sleeps on its queue */
    int same = 0;
    for (int round = 0; round < 20; round++) {
        uint64_t flags = spin_lock_irqsave(&sync_lock);
        int mine = (int)this_cpu_index();
        sync_turn = 1;
        KCHECK(wait_queue_wake_one_sync(&sync_helper_queue) != NULL);
        while (sync_turn != 0)
            wait_queue_wait(&sync_main_queue, &sync_lock, WAIT_FOREVER);
        same += sync_helper_cpu == mine;
        spin_unlock_irqrestore(&sync_lock, flags);
        thread_sleep_ms(2);             /* the helper is asleep again */
    }
    uint64_t flags = spin_lock_irqsave(&sync_lock);
    sync_quit = true;
    wait_queue_wake_all(&sync_helper_queue);
    spin_unlock_irqrestore(&sync_lock, flags);
    thread_join(t);
    kprintf("(%d of 20 on the waker's CPU) ", same);
    KCHECK(same >= 15);
}

/* Audit 7, K961: a thread that has left its program (process.c
 * leave_locked) runs only kernel code until it is dead, and the exiter
 * frees the program's address space as soon as every other thread has
 * left. Switching such a thread in must not load that space (it could be
 * freed between the read of p->space and the load). The decision
 * switch_hardware makes, on a descriptor of each kind. */
KTEST(a_thread_that_left_its_program_never_loads_its_space)
{
    struct thread *t = kzalloc(sizeof *t);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    KCHECK(!sched_thread_loads_program_space(t));       /* a kernel thread */
    t->process = (struct process *)t;                   /* any program; not read */
    KCHECK(sched_thread_loads_program_space(t));
    __atomic_store_n(&t->left_process, true, __ATOMIC_RELEASE);
    KCHECK(!sched_thread_loads_program_space(t));       /* left: never again */
    kfree(t);
}
