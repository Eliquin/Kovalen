/*
 * sync_stress_test.c - the locks under a steady crowd (G2c, PLAN.md):
 * mutex order kept for queued waiters while new threads keep arriving,
 * semaphore permits handed to waiters in arrival order and how long a
 * waiter waits while others keep taking permits (semaphore.h, FAIRNESS:
 * first come, first served since K455), and all four kinds of lock at once for some seconds with
 * their invariants checked. Run on 1, 2 and 4 CPUs (TEST_SMP=N); each
 * prints the lock counters it caused (sync/sync_stats.h).
 */
#include <stdint.h>
#include "sync/mutex.h"
#include "sync/semaphore.h"
#include "sync/spinlock.h"
#include "sync/futex.h"
#include "sync/sync_stats.h"
#include "sched/thread.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "arch/x86_64/percpu.h"
#include "test/ktest.h"

/* Threads waiting in m's queue now (m->lock). */
static size_t queued(struct mutex *m)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&m->lock);
    for (struct list_node *node = m->waiters.next; node != &m->waiters; node = node->next)
        n++;
    spin_unlock_irqrestore(&m->lock, flags);
    return n;
}

/* A short busy stretch: work done inside or between the locks. */
static void busy(unsigned rounds)
{
    for (volatile unsigned i = 0; i < rounds; i++)
        cpu_relax();
}

/* ------------------------------------------- mutex: FIFO under arrivals -- */

/*
 * QUEUED waiters W0..W3 line up (in that order) behind a held mutex; then
 * ARRIVERS start taking it in a loop - continuous newcomers, who may barge
 * ahead of a woken waiter (mutex.h, FAIRNESS) and queue behind the W's
 * when they lose. Then the holder lets go. Whatever the newcomers do, the
 * W's must get the mutex in their queue order, each within a bound.
 */
#define FIFO_QUEUED   4
#define FIFO_ARRIVERS 3

static struct mutex fifo_mutex = MUTEX_INIT(fifo_mutex, "fifo arrivals");
static uint64_t fifo_sequence;              /* acquisitions (fifo_mutex)   */
static uint64_t fifo_got[FIFO_QUEUED];      /* W i's place in the sequence */
static uint64_t fifo_wait_ns[FIFO_QUEUED];  /* from the release to getting it */
static uint64_t fifo_released_at;
static bool fifo_stop;
static uint64_t fifo_arrivals[FIFO_ARRIVERS];

static int fifo_waiter(void *argument)
{
    unsigned i = (unsigned)(uintptr_t)argument;
    mutex_lock(&fifo_mutex);
    fifo_got[i] = ++fifo_sequence;
    uint64_t now = timer_uptime_ns();
    uint64_t released = __atomic_load_n(&fifo_released_at, __ATOMIC_ACQUIRE);
    fifo_wait_ns[i] = now > released ? now - released : 0;
    busy(50);
    mutex_unlock(&fifo_mutex);
    return 0;
}

static int fifo_arriver(void *argument)
{
    uint64_t *count = argument;
    while (!__atomic_load_n(&fifo_stop, __ATOMIC_ACQUIRE)) {
        mutex_lock(&fifo_mutex);
        fifo_sequence++;
        busy(20);
        mutex_unlock(&fifo_mutex);
        if (++*count % 16 == 0)
            thread_yield();             /* on one CPU, let the others in */
    }
    return 0;
}

KTEST(mutex_fifo_order_holds_for_queued_waiters_under_new_arrivals)
{
    struct sync_stats s0;
    sync_stats_get(&s0);
    fifo_sequence = 0;
    __atomic_store_n(&fifo_stop, false, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < FIFO_QUEUED; i++)
        fifo_got[i] = fifo_wait_ns[i] = 0;
    for (unsigned i = 0; i < FIFO_ARRIVERS; i++)
        fifo_arrivals[i] = 0;
    __atomic_store_n(&fifo_released_at, UINT64_MAX, __ATOMIC_RELEASE);

    mutex_lock(&fifo_mutex);
    struct thread *w[FIFO_QUEUED];
    bool lined_up = true;
    for (unsigned i = 0; i < FIFO_QUEUED; i++) {
        w[i] = thread_create("fifo waiter", fifo_waiter, (void *)(uintptr_t)i);
        /* Until it is in the queue, so the order is known. */
        uint64_t deadline = timer_deadline_ms(5000);
        while (w[i] != NULL && queued(&fifo_mutex) < i + 1 && timer_ticks() < deadline)
            thread_sleep_ms(1);
        lined_up = lined_up && w[i] != NULL && queued(&fifo_mutex) == i + 1;
    }
    struct thread *a[FIFO_ARRIVERS];
    for (unsigned i = 0; i < FIFO_ARRIVERS; i++)
        a[i] = thread_create("fifo arriver", fifo_arriver, &fifo_arrivals[i]);
    thread_sleep_ms(20);                /* the newcomers are at it */
    __atomic_store_n(&fifo_released_at, timer_uptime_ns(), __ATOMIC_RELEASE);
    mutex_unlock(&fifo_mutex);
    for (unsigned i = 0; i < FIFO_QUEUED; i++)
        if (w[i] != NULL)
            thread_join(w[i]);
    thread_sleep_ms(20);                /* newcomers go on a little after */
    __atomic_store_n(&fifo_stop, true, __ATOMIC_RELEASE);
    uint64_t arrivals = 0;
    for (unsigned i = 0; i < FIFO_ARRIVERS; i++) {
        KCHECK(a[i] != NULL);
        if (a[i] != NULL)
            thread_join(a[i]);
        arrivals += fifo_arrivals[i];
    }

    uint64_t longest = 0;
    for (unsigned i = 0; i < FIFO_QUEUED; i++)
        longest = fifo_wait_ns[i] > longest ? fifo_wait_ns[i] : longest;
    kprintf("(newcomers took it %lu times; W's at %lu %lu %lu %lu; longest %lu us) ",
            arrivals, fifo_got[0], fifo_got[1], fifo_got[2], fifo_got[3], longest / 1000);
    KCHECK(lined_up);
    KCHECK(arrivals > 0);
    for (unsigned i = 0; i < FIFO_QUEUED; i++)
        KCHECK(fifo_got[i] != 0);
    for (unsigned i = 1; i < FIFO_QUEUED; i++)
        KCHECK(fifo_got[i - 1] < fifo_got[i]);     /* their queue order */
    /* Generous for QEMU without KVM; a starved waiter waits seconds. */
    KCHECK(longest < 2000000000ull);
    KCHECK(fifo_mutex.owner == NULL);
    sync_stats_print(kprintf, &s0);
}

/* ------------------------------ semaphore: handed out in arrival order -- */

/*
 * K455: four threads line up on a semaphore with no permits, one after
 * the other (each is in the line before the next starts), and a fifth
 * waits with a time-out that runs out while it is third. Then permits
 * come one at a time (the next once the last one's taker has run). Each
 * must go to the waiter that has waited longest:
 * a trydown() right after an up() finds nothing (the permit was handed,
 * not counted - before K455 the caller of trydown took it), and the
 * waiters return in their order. The timed-out one left the line and
 * took nothing.
 */
#define ORDER_WAITERS 4

static struct semaphore order_sem = SEMAPHORE_INIT(order_sem, 0, "arrival order");
static uint64_t order_next;                 /* returns so far           */
static uint64_t order_place[ORDER_WAITERS]; /* waiter i's return number */

static size_t sem_queued(struct semaphore *sem)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&sem->lock);
    for (struct list_node *node = sem->waiters.next; node != &sem->waiters; node = node->next)
        n++;
    spin_unlock_irqrestore(&sem->lock, flags);
    return n;
}

static int order_waiter(void *argument)
{
    uint64_t i = (uint64_t)(uintptr_t)argument;
    semaphore_down(&order_sem);
    order_place[i] = __atomic_fetch_add(&order_next, 1, __ATOMIC_SEQ_CST);
    return 0;
}

static int order_timed_waiter(void *argument)
{
    int *result = argument;
    *result = semaphore_down_timeout(&order_sem, 500);
    return 0;
}

static bool wait_for_queued(struct semaphore *sem, size_t n)
{
    for (int i = 0; i < 2000 && sem_queued(sem) != n; i++)
        thread_sleep_ms(1);
    return sem_queued(sem) == n;
}

KTEST(semaphore_permits_go_to_waiters_in_arrival_order)
{
    order_next = 0;
    struct thread *t[ORDER_WAITERS] = { NULL };
    struct thread *timed = NULL;
    int timed_result = 1;
    bool lined_up = true;
    for (uint64_t i = 0; i < ORDER_WAITERS; i++) {
        t[i] = thread_create("in line", order_waiter, (void *)(uintptr_t)i);
        /* Behind the timed one from the third on (it waits 500 ms: long
         * enough for two more threads to line up). */
        lined_up &= t[i] != NULL && wait_for_queued(&order_sem, (size_t)i + 1 + (i >= 2));
        if (i == 1) {
            timed = thread_create("in line, timed", order_timed_waiter, &timed_result);
            lined_up &= timed != NULL && wait_for_queued(&order_sem, 3);
        }
    }
    /* The timed one (third in line) gives up and leaves the line. */
    if (timed != NULL)
        thread_join(timed);
    bool left = sem_queued(&order_sem) == ORDER_WAITERS;
    /* One permit at a time, each time waiting until its taker has run:
     * with several CPUs, two woken threads may run in either order, so
     * the order checked is the order the permits were handed out. */
    bool barged = false;
    for (uint64_t k = 0; k < ORDER_WAITERS; k++) {
        semaphore_up(&order_sem);
        if (k == 0 && semaphore_trydown(&order_sem)) {
            barged = true;                          /* must find nothing */
            semaphore_up(&order_sem);
        }
        for (int i = 0; i < 2000 && __atomic_load_n(&order_next, __ATOMIC_SEQ_CST) <= k; i++)
            thread_sleep_ms(1);
    }
    for (int i = 0; i < ORDER_WAITERS; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    kprintf("(returned as %lu %lu %lu %lu) ", order_place[0], order_place[1], order_place[2],
            order_place[3]);
    KCHECK(lined_up);
    KCHECK_EQ(timed_result, -ETIMEDOUT);
    KCHECK(left);
    KCHECK(!barged);
    for (int i = 0; i < ORDER_WAITERS; i++)
        KCHECK_EQ(order_place[i], (uint64_t)i);
    KCHECK_EQ(semaphore_count(&order_sem), 0);
    KCHECK_EQ(sem_queued(&order_sem), 0);
}

/* ---------------------------------- semaphore: the longest wait, measured -- */

/*
 * SEM_THREADS threads share SEM_PERMITS permits for SEM_RUN_MS, each taking
 * one, working a little, giving it back and coming straight back for
 * another: arrivals never stop. Nobody may ever be inside with more
 * holders than permits, everyone must get turns, and the longest single
 * wait is reported. Since K455 permits are handed out in arrival order
 * (semaphore.h, FAIRNESS), so the longest wait is about one round of the
 * other threads and the turns per thread are close.
 */
#define SEM_THREADS 6
#define SEM_PERMITS 2
#define SEM_RUN_MS  1000

static struct semaphore crowd = SEMAPHORE_INIT(crowd, SEM_PERMITS, "crowd");
static int crowd_inside, crowd_most;
static uint64_t crowd_end_ms;

struct crowd_member {
    uint64_t taken;
    uint64_t longest_ns;
};

static int crowd_thread(void *argument)
{
    struct crowd_member *me = argument;
    while (timer_uptime_ms() < crowd_end_ms) {
        uint64_t start = timer_uptime_ns();
        semaphore_down(&crowd);
        uint64_t waited = timer_uptime_ns() - start;
        if (waited > me->longest_ns)
            me->longest_ns = waited;
        int inside = __atomic_add_fetch(&crowd_inside, 1, __ATOMIC_SEQ_CST);
        int most = __atomic_load_n(&crowd_most, __ATOMIC_RELAXED);
        while (inside > most &&
               !__atomic_compare_exchange_n(&crowd_most, &most, inside, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            ;
        busy(100);
        __atomic_sub_fetch(&crowd_inside, 1, __ATOMIC_SEQ_CST);
        semaphore_up(&crowd);
        me->taken++;
        busy(30);
    }
    return 0;
}

KTEST(semaphore_longest_wait_under_sustained_arrivals_is_bounded)
{
    struct sync_stats s0;
    sync_stats_get(&s0);
    crowd_inside = crowd_most = 0;
    struct crowd_member m[SEM_THREADS] = { { 0, 0 } };
    struct thread *t[SEM_THREADS];
    crowd_end_ms = timer_uptime_ms() + SEM_RUN_MS;
    for (int i = 0; i < SEM_THREADS; i++)
        t[i] = thread_create("crowd", crowd_thread, &m[i]);
    uint64_t longest = 0, fewest = UINT64_MAX, most = 0;
    for (int i = 0; i < SEM_THREADS; i++) {
        KCHECK(t[i] != NULL);
        if (t[i] == NULL)
            continue;
        thread_join(t[i]);
        longest = m[i].longest_ns > longest ? m[i].longest_ns : longest;
        fewest = m[i].taken < fewest ? m[i].taken : fewest;
        most = m[i].taken > most ? m[i].taken : most;
    }
    kprintf("(longest wait %lu us; turns per thread %lu-%lu over %d ms) ", longest / 1000,
            fewest, most, SEM_RUN_MS);
    KCHECK(crowd_most <= SEM_PERMITS);
    KCHECK_EQ(semaphore_count(&crowd), SEM_PERMITS);
    KCHECK(fewest > 0);                     /* nobody starved outright */
    /* Before K455 (barging, QEMU, 16 December 2026): longest 4-5 ms on 4
     * CPUs, 140-290 ms on 2 and 320-400 ms on 1, turns per thread up to
     * 7x apart on 1 CPU - the thread that gave a permit back took it
     * again before the woken one ran, for the rest of its time slice.
     * Handed out in arrival order, every thread gets about as many turns
     * (measured: within 3 %); twice is far beyond the noise. The longest
     * wait keeps the starvation bound (an emulator's host may stop a CPU
     * for a while). */
    KCHECK(most <= 2 * fewest);
    KCHECK(longest < (uint64_t)SEM_RUN_MS * 800000ull);
    sync_stats_print(kprintf, &s0);
}

/* ------------------------------------------ everything at once, a while -- */

/*
 * For STRESS_MS, on every CPU there is, three threads of each kind:
 * taking a mutex (some yielding inside, so others sleep in its queue), a
 * semaphore of two permits (some yielding inside, some with a time-out), a spinlock with interrupts off, a
 * mutex and then a spinlock nested (always in that order), and futex
 * wakes of words nobody sleeps on (the bucket locks) - while a program,
 * threadtest requeuestorm, moves and wakes a real futex sleeper from six
 * threads. Checked after: every count exact, nobody ever inside a lock
 * with another, never more than two inside the semaphore, every lock
 * free, the program passed, no futex waiter left.
 */
#define STRESS_MS      3000
#define STRESS_KINDS   5
#define STRESS_PER     3

static struct mutex stress_mutex = MUTEX_INIT(stress_mutex, "stress mutex");
static struct semaphore stress_sem = SEMAPHORE_INIT(stress_sem, 2, "stress sem");
static struct spinlock stress_spin = SPINLOCK_INIT("stress spin");
static uint64_t stress_end_ms;
static uint64_t mutex_total, spin_total;        /* under their locks      */
static int mutex_inside, spin_inside, sem_inside;
static int overlaps, sem_too_many, sem_timeouts_bad;
static uint8_t stress_space_tag;                /* futex.c: a private key */

struct stress_thread {
    int kind;
    uint64_t done;
};

static void enter(int *inside, int limit)
{
    if (__atomic_add_fetch(inside, 1, __ATOMIC_SEQ_CST) > limit)
        __atomic_add_fetch(limit == 1 ? &overlaps : &sem_too_many, 1, __ATOMIC_RELAXED);
}

static void leave(int *inside)
{
    __atomic_sub_fetch(inside, 1, __ATOMIC_SEQ_CST);
}

static int stress_thread(void *argument)
{
    struct stress_thread *me = argument;
    struct address_space *space = (struct address_space *)&stress_space_tag;
    while (timer_uptime_ms() < stress_end_ms) {
        switch (me->kind) {
        case 0:                         /* mutex, sometimes yielding inside */
            mutex_lock(&stress_mutex);
            enter(&mutex_inside, 1);
            mutex_total++;
            if (me->done % 8 == 0)
                thread_yield();
            leave(&mutex_inside);
            mutex_unlock(&stress_mutex);
            break;
        case 1: {                       /* semaphore, sometimes timed */
            if (me->done % 4 == 0) {
                int r = semaphore_down_timeout(&stress_sem, 1);
                if (r != 0 && r != -ETIMEDOUT)
                    __atomic_add_fetch(&sem_timeouts_bad, 1, __ATOMIC_RELAXED);
                if (r != 0)
                    break;
            } else {
                semaphore_down(&stress_sem);
            }
            enter(&sem_inside, 2);
            busy(50);
            if (me->done % 8 == 1)
                thread_yield();         /* so the third one waits */
            leave(&sem_inside);
            semaphore_up(&stress_sem);
            break;
        }
        case 2: {                       /* spinlock, interrupts off */
            uint64_t flags = spin_lock_irqsave(&stress_spin);
            enter(&spin_inside, 1);
            spin_total++;
            busy(20);
            leave(&spin_inside);
            spin_unlock_irqrestore(&stress_spin, flags);
            break;
        }
        case 3: {                       /* nested: mutex, then spinlock */
            mutex_lock(&stress_mutex);
            enter(&mutex_inside, 1);
            mutex_total++;
            uint64_t flags = spin_lock_irqsave(&stress_spin);
            enter(&spin_inside, 1);
            spin_total++;
            leave(&spin_inside);
            spin_unlock_irqrestore(&stress_spin, flags);
            leave(&mutex_inside);
            mutex_unlock(&stress_mutex);
            break;
        }
        default:                        /* the futex table's bucket locks */
            for (uintptr_t i = 0; i < 16; i++)
                if (futex_wake(space, 0x0000200000000000ull + i * 64, 1) != 0)
                    __atomic_add_fetch(&overlaps, 1, __ATOMIC_RELAXED);
            thread_yield();
            break;
        }
        me->done++;
    }
    return 0;
}

KTEST(sync_stress_mutex_semaphore_spinlock_and_futex_at_once_on_every_cpu)
{
    struct sync_stats s0;
    sync_stats_get(&s0);
    uint32_t waiters = futex_waiters();
    mutex_total = spin_total = 0;
    mutex_inside = spin_inside = sem_inside = 0;
    overlaps = sem_too_many = sem_timeouts_bad = 0;

    /* The program first: it moves a real sleeper during the whole run. */
    const char *argv[] = { "threadtest", "requeuestorm", "1200" };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    int spawned = process_spawn_as(argv[0], argv, 3, NULL, "/", 0, &user, &p);

    stress_end_ms = timer_uptime_ms() + STRESS_MS;
    struct stress_thread st[STRESS_KINDS * STRESS_PER];
    struct thread *t[STRESS_KINDS * STRESS_PER];
    for (int i = 0; i < STRESS_KINDS * STRESS_PER; i++) {
        st[i].kind = i % STRESS_KINDS;
        st[i].done = 0;
        t[i] = thread_create("sync stress", stress_thread, &st[i]);
    }
    uint64_t done[STRESS_KINDS] = { 0 };
    for (int i = 0; i < STRESS_KINDS * STRESS_PER; i++) {
        KCHECK(t[i] != NULL);
        if (t[i] != NULL)
            thread_join(t[i]);
        done[st[i].kind] += st[i].done;
    }
    int code = -99999;
    if (spawned == 0 && p != NULL) {
        if (process_wait(p, &code, false, timer_deadline_ms(120000)) < 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -99999;
        }
        process_release(p);
    }

    kprintf("(%u CPUs: mutex %lu, semaphore %lu, spinlock %lu, nested %lu, futex %lu rounds) ",
            cpu_count(), done[0], done[1], done[2], done[3],
            done[4]);
    KCHECK_EQ(spawned, 0);
    KCHECK_EQ(code, 0);
    KCHECK_EQ(mutex_total, done[0] + done[3]);
    KCHECK_EQ(spin_total, done[2] + done[3]);
    KCHECK_EQ(overlaps, 0);
    KCHECK_EQ(sem_too_many, 0);
    KCHECK_EQ(sem_timeouts_bad, 0);
    for (int k = 0; k < STRESS_KINDS; k++)
        KCHECK(done[k] > 0);
    KCHECK(stress_mutex.owner == NULL);
    KCHECK(!spin_is_locked(&stress_spin));
    KCHECK_EQ(semaphore_count(&stress_sem), 2);
    KCHECK_EQ(futex_waiters(), waiters);
    struct sync_stats s1;
    sync_stats_get(&s1);
    /* With several CPUs the spinlock and the mutex really are contended. */
    if (smp_active()) {
        KCHECK(s1.total.spin_contended > s0.total.spin_contended);
        KCHECK(s1.total.mutex_sleeps + s1.total.mutex_spin_taken >
               s0.total.mutex_sleeps + s0.total.mutex_spin_taken);
    }
    KCHECK(s1.total.sem_waits > s0.total.sem_waits);
    sync_stats_print(kprintf, &s0);
}
