/*
 * sync_counts_test.c - the lock counters say exactly what they name
 * (K458; sync_stats.h).
 *
 *   futex_collisions_are_counted_exactly
 *        the bucket's lead-key rule (futex.c) against sequences where
 *        G2c's first-and-last compare missed a collision, and after the
 *        lead's last waiter leaves (a new lead elected)
 *   semaphore_timeouts_are_counted_apart_from_waits_for_a_permit
 *        a timed down that runs out counts as a timeout, not as a wait;
 *        one that sleeps and then gets a permit counts as a wait
 *   the_longest_spinlock_wait_names_the_lock_the_waiter_and_the_holder
 *        K527: a thread holds a lock 8 ms while this one waits for it on
 *        another CPU; the record names the lock, both functions and the
 *        holder's CPU, and `cpus locks` prints it
 */
#include "test/ktest.h"
#include "sync/futex.h"
#include "sync/semaphore.h"
#include "sync/sync_stats.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "arch/x86_64/smp.h"
#include "lib/elf_symbols.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "lib/string.h"

#define OPS(...) ((const int[]){ __VA_ARGS__ }), sizeof((const int[]){ __VA_ARGS__ }) / sizeof(int)

KTEST(futex_collisions_are_counted_exactly)
{
    /* One futex only: never a collision, however many sleep. */
    KCHECK_EQ(futex_collision_model(OPS(1, 1, 1, 1)), 0);
    /* A, B, A, then A again: the last joiner's first and last neighbours
     * are both A - G2c's compare counted 2, the truth is 3 (each of the
     * last three lands beside another futex's waiter). */
    KCHECK_EQ(futex_collision_model(OPS(1, 2, 1, 1)), 3);
    /* B beside A (1). The lead's waiter leaves, B's remains and leads
     * now: another B joins it (none), an A beside them (1); both B's
     * leave, the A leads, and a new B lands beside it (1). */
    KCHECK_EQ(futex_collision_model(OPS(1, 2, -1, 2, 1, -2, -2, 2)), 1 + 0 + 1 + 1);
    /* Emptied, the bucket starts clean: no collision for a lone futex. */
    KCHECK_EQ(futex_collision_model(OPS(1, 2, -1, -2, 3, 3)), 1);
    /* Three futexes, interleaved, leaving in another order: the
     * bookkeeping holds after every step (else -2). Every join of the
     * first six but the first lands beside another futex (5); after the
     * A's go, B leads [B, C, B, C]; one C goes and a B joins [B, B, C]:
     * beside the C (6); the rest leave but one B, and a last B joins it
     * alone (none). */
    KCHECK_EQ(futex_collision_model(OPS(1, 2, 3, 1, 2, 3, -1, -1, -3, 2, -2, -2, -3, 2)), 6);
    /* Wrong sequences are refused, never counted. */
    KCHECK_EQ(futex_collision_model(OPS(1, -2)), -1);
    KCHECK_EQ(futex_collision_model(OPS(0)), -1);
}

static struct semaphore permit;

static int give_permit_later(void *argument)
{
    (void)argument;
    thread_sleep_ms(30);
    semaphore_up(&permit);
    return 0;
}

KTEST(semaphore_timeouts_are_counted_apart_from_waits_for_a_permit)
{
    semaphore_init(&permit, 0, "ktest permit");
    struct sync_stats s0, s1, s2;
    sync_stats_get(&s0);
    /* Nobody gives one: the timed down runs out. Other threads' downs
     * may count meanwhile, so: at least ours. */
    KCHECK_EQ(semaphore_down_timeout(&permit, 300), -ETIMEDOUT);
    sync_stats_get(&s1);
    KCHECK(s1.total.sem_timeouts >= s0.total.sem_timeouts + 1);
    /* Its 300 ms did not go into the waits' longest: the longest is a
     * maximum since boot, so a rise to 300 ms or more in this window
     * would be ours (another down sleeping that long for a permit just
     * now is not what a quiet test machine does). */
    KCHECK(s1.total.sem_wait_ns_max == s0.total.sem_wait_ns_max ||
           s1.total.sem_wait_ns_max < 300000000ull);
    /* A thread gives a permit after 30 ms: this down sleeps, then gets
     * it - a wait. */
    struct thread *t = thread_create("ktest permit", give_permit_later, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    KCHECK_EQ(semaphore_down_timeout(&permit, 5000), 0);
    thread_join(t);
    sync_stats_get(&s2);
    KCHECK(s2.total.sem_waits >= s1.total.sem_waits + 1);
    KCHECK(s2.total.sem_wait_ns_max >= 20000000ull);
}

/* ---------------------------------------------- the longest wait (K527) -- */

static struct spinlock longest_lock = SPINLOCK_INIT("ktest longest wait");
static volatile uint32_t longest_held;      /* the holder has it            */
static volatile uint32_t longest_waiting;   /* the waiter is about to spin  */
static volatile uint32_t longest_holder_cpu;
static volatile uint32_t longest_waiter_cpu;

/* Hold the lock until the waiter is spinning (it may share our CPU and
 * then can't run: give up after 200 ms), then 8 ms more. */
static __attribute__((noinline)) void k527_hold_it(void)
{
    spin_lock(&longest_lock);
    longest_holder_cpu = this_cpu_index();
    __atomic_store_n(&longest_held, 1, __ATOMIC_RELEASE);
    uint64_t start = timer_uptime_ms();
    while (!__atomic_load_n(&longest_waiting, __ATOMIC_ACQUIRE) &&
           timer_uptime_ms() - start < 200)
        cpu_relax();
    uint64_t then = timer_uptime_ms();
    while (timer_uptime_ms() - then < 8)
        cpu_relax();
    spin_unlock(&longest_lock);
}

static int k527_holder(void *unused)
{
    (void)unused;
    k527_hold_it();
    return 0;
}

static __attribute__((noinline)) void k527_wait_for_it(void)
{
    preempt_disable();      /* stay on this CPU between the note and the wait */
    longest_waiter_cpu = this_cpu_index();
    __atomic_store_n(&longest_waiting, 1, __ATOMIC_RELEASE);
    spin_lock(&longest_lock);
    spin_unlock(&longest_lock);
    preempt_enable();
}

static char k527_printed[1024];
static size_t k527_printed_len;
static void k527_collect(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    if (k527_printed_len < sizeof k527_printed)
        k527_printed_len += kvsnprintf(k527_printed + k527_printed_len,
                                       sizeof k527_printed - k527_printed_len, format, args);
    va_end(args);
    if (k527_printed_len >= sizeof k527_printed)
        k527_printed_len = sizeof k527_printed - 1;
}

KTEST(the_longest_spinlock_wait_names_the_lock_the_waiter_and_the_holder)
{
    if (!smp_active()) {
        kprintf("    (one CPU: a spinlock can't be waited for across CPUs; nothing to check)\n");
        return;
    }
    bool apart = false;
    for (int attempt = 0; attempt < 8 && !apart; attempt++) {
        sync_spin_longest_reset();
        longest_held = 0;
        longest_waiting = 0;
        struct thread *t = thread_create("ktest k527 holder", k527_holder, NULL);
        KCHECK(t != NULL);
        if (t == NULL)
            return;
        uint64_t start = timer_uptime_ms();
        while (!__atomic_load_n(&longest_held, __ATOMIC_ACQUIRE) &&
               timer_uptime_ms() - start < 2000)
            thread_yield();
        KCHECK(longest_held);
        k527_wait_for_it();
        thread_join(t);
        apart = longest_holder_cpu != longest_waiter_cpu;
    }
    if (!apart) {
        kprintf("    (holder and waiter always shared a CPU; nothing to check)\n");
        return;
    }
    struct sync_spin_longest l;
    sync_spin_longest_get(&l);
    KCHECK(l.wait_tsc != 0);
    KCHECK(l.lock_name != NULL && strcmp(l.lock_name, "ktest longest wait") == 0);
    /* 8 ms held after the waiter began; timed from its first clock look,
     * so a little less, and other CPUs' longer waits would be another
     * lock (checked above). */
    KCHECK(timer_tsc_hz() == 0 || l.wait_ns >= 5000000ull);
    /* When it happened: during this test, in uptime. */
    KCHECK(timer_tsc_hz() == 0 || (l.at_ms > 0 && l.at_ms <= timer_uptime_ms()));
    KCHECK_EQ(l.waiter_cpu, longest_waiter_cpu);
    KCHECK_EQ(l.holder_cpu, longest_holder_cpu + 1);
    char where[96];
    elf_symbol_format(NULL, 0, (uint64_t)(uintptr_t)l.waiter_at, where, sizeof where);
    kprintf("    waiter at %s\n", where);
    KCHECK(strstr(where, "k527_wait_for_it") != NULL);
    elf_symbol_format(NULL, 0, (uint64_t)(uintptr_t)l.holder_at, where, sizeof where);
    kprintf("    holder took it at %s\n", where);
    KCHECK(strstr(where, "k527_hold_it") != NULL);

    k527_printed_len = 0;
    k527_printed[0] = '\0';
    sync_stats_print(k527_collect, NULL);
    KCHECK(strstr(k527_printed, "longest spinlock wait (any)") != NULL);
    KCHECK(strstr(k527_printed, "\"ktest longest wait\"") != NULL);
    KCHECK(strstr(k527_printed, "k527_hold_it") != NULL);

    /* A shorter wait afterwards doesn't replace the record. */
    uint64_t before = l.wait_tsc;
    sync_note_spin_wait("ktest shorter", before / 2, NULL, 0, NULL);
    sync_spin_longest_get(&l);
    KCHECK_EQ(l.wait_tsc, before);
    KCHECK(strcmp(l.lock_name, "ktest longest wait") == 0);
}
