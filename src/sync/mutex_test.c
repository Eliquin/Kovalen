/*
 * mutex_test.c - tests for mutexes and semaphores.
 * (Same rule as sched_test.c: join all threads before checking.)
 */
#include <stdbool.h>
#include <stdint.h>
#include "sync/mutex.h"
#include "sync/semaphore.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "test/ktest.h"

/* --- a counter that is only correct if the mutex works --- */

static struct mutex counter_mutex = MUTEX_INIT(counter_mutex, "counter");
static volatile uint64_t shared_counter;

static int increment_many(void *argument)
{
    int rounds = (int)(uintptr_t)argument;
    for (int i = 0; i < rounds; i++) {
        mutex_lock(&counter_mutex);
        /* Read, give the CPU away, write. Without the mutex the other
         * threads would read the same old value meanwhile, and updates
         * would get lost. */
        uint64_t value = shared_counter;
        thread_yield();
        shared_counter = value + 1;
        mutex_unlock(&counter_mutex);
    }
    return 0;
}

KTEST(mutex_makes_read_modify_write_safe)
{
    shared_counter = 0;
    enum { THREADS = 4, ROUNDS = 300 };
    struct thread *t[THREADS];
    for (int i = 0; i < THREADS; i++)
        t[i] = thread_create("incrementer", increment_many, (void *)(uintptr_t)ROUNDS);
    int created = 0;
    for (int i = 0; i < THREADS; i++)
        if (t[i] != NULL) {
            thread_join(t[i]);
            created++;
        }
    KCHECK_EQ(created, THREADS);
    KCHECK_EQ(shared_counter, THREADS * ROUNDS);
    KCHECK(counter_mutex.owner == NULL);
}

static int try_to_lock(void *argument)
{
    struct mutex *m = argument;
    bool got = mutex_trylock(m);
    if (got)
        mutex_unlock(m);
    return got;
}

KTEST(mutex_trylock_and_ownership)
{
    struct mutex m;
    mutex_init(&m, "local");

    KCHECK(mutex_trylock(&m));
    KCHECK(mutex_is_held_by_me(&m));
    struct thread *other = thread_create("trylock", try_to_lock, &m);
    int other_got_it = other ? thread_join(other) : -1;
    mutex_unlock(&m);
    KCHECK_EQ(other_got_it, 0);           /* held by us: they couldn't */
    KCHECK(!mutex_is_held_by_me(&m));

    other = thread_create("trylock", try_to_lock, &m);
    other_got_it = other ? thread_join(other) : -1;
    KCHECK_EQ(other_got_it, 1);           /* free: they could */
}

/* --- fairness: waiters get the mutex in arrival order --- */

static struct mutex order_mutex = MUTEX_INIT(order_mutex, "order");
static int arrival_order[4];
static volatile int arrivals;

static int lock_and_record(void *argument)
{
    mutex_lock(&order_mutex);
    arrival_order[arrivals++] = (int)(uintptr_t)argument;
    mutex_unlock(&order_mutex);
    return 0;
}

KTEST(mutex_hands_over_in_fifo_order)
{
    arrivals = 0;
    mutex_lock(&order_mutex);
    struct thread *t[4];
    for (int i = 0; i < 4; i++) {
        t[i] = thread_create("fifo", lock_and_record, (void *)(uintptr_t)i);
        thread_sleep_ms(5);               /* make sure they queue up in order */
    }
    mutex_unlock(&order_mutex);
    for (int i = 0; i < 4; i++)
        if (t[i] != NULL)
            thread_join(t[i]);

    KCHECK_EQ(arrivals, 4);
    for (int i = 0; i < 4; i++)
        KCHECK_EQ(arrival_order[i], i);
}

/* --- semaphores: a producer/consumer queue --- */

#define QUEUE_SLOTS 4
static struct semaphore free_slots = SEMAPHORE_INIT(free_slots, QUEUE_SLOTS, "free slots");
static struct semaphore used_slots = SEMAPHORE_INIT(used_slots, 0, "used slots");
static uint32_t ring[QUEUE_SLOTS];
static unsigned ring_write, ring_read;

static int producer(void *argument)
{
    uint32_t count = (uint32_t)(uintptr_t)argument;
    for (uint32_t i = 1; i <= count; i++) {
        semaphore_down(&free_slots);      /* wait for room */
        ring[ring_write++ % QUEUE_SLOTS] = i;
        semaphore_up(&used_slots);        /* announce the item */
    }
    return 0;
}

static int consumer(void *argument)
{
    uint32_t count = (uint32_t)(uintptr_t)argument;
    for (uint32_t i = 1; i <= count; i++) {
        semaphore_down(&used_slots);      /* wait for an item */
        uint32_t value = ring[ring_read++ % QUEUE_SLOTS];
        semaphore_up(&free_slots);
        if (value != i)
            return -(int)i;               /* wrong order or lost item */
    }
    return 1;
}

/* Pass ITEMS through the queue to a consumer thread. With `own_producer`
 * the producer is a thread too; without it (or when that thread can't be
 * made) this thread produces. Joining a thread that was never made would
 * panic, and a consumer left without a producer would wait forever, so
 * every failed thread_create has its path (K591). */
static void pass_items_through_the_queue(struct ktest_context *ktest_ctx, bool own_producer)
{
    ring_write = ring_read = 0;
    enum { ITEMS = 500 };
    struct thread *c = thread_create("consumer", consumer, (void *)(uintptr_t)ITEMS);
    KCHECK(c != NULL);
    if (c == NULL)
        return;
    struct thread *p = own_producer
        ? thread_create("producer", producer, (void *)(uintptr_t)ITEMS) : NULL;
    KCHECK(!own_producer || p != NULL);
    if (p == NULL)
        producer((void *)(uintptr_t)ITEMS);   /* never leave the consumer waiting */
    int consumer_result = thread_join(c);
    if (p != NULL)
        thread_join(p);
    KCHECK_EQ(consumer_result, 1);
    KCHECK_EQ(semaphore_count(&free_slots), QUEUE_SLOTS);
    KCHECK_EQ(semaphore_count(&used_slots), 0);
}

KTEST(semaphores_pass_items_between_threads_in_order)
{
    pass_items_through_the_queue(ktest_ctx, true);
}

KTEST(semaphores_pass_items_when_this_thread_is_the_producer)
{
    pass_items_through_the_queue(ktest_ctx, false);
}

static int up_after_delay(void *argument)
{
    thread_sleep_ms(10);
    semaphore_up(argument);
    return 0;
}

KTEST(semaphore_timeout)
{
    struct semaphore s;
    semaphore_init(&s, 0, "local");

    uint64_t start = timer_uptime_ms();
    int result = semaphore_down_timeout(&s, 30);
    uint64_t waited = timer_uptime_ms() - start;
    KCHECK_EQ(result, -ETIMEDOUT);
    KCHECK(waited >= 30);

    /* Released before the timeout: succeeds early. */
    struct thread *t = thread_create("up later", up_after_delay, &s);
    start = timer_uptime_ms();
    result = semaphore_down_timeout(&s, 1000);
    waited = timer_uptime_ms() - start;
    if (t)
        thread_join(t);
    KCHECK(t != NULL);
    KCHECK_EQ(result, 0);
    KCHECK(waited < 500);

    KCHECK(!semaphore_trydown(&s));
    semaphore_up(&s);
    KCHECK(semaphore_trydown(&s));
}

/*
 * SPINNING FIRST (mutex.h): four threads take one mutex 20 000 times each
 * around a tiny critical section - the case where waiters spin instead
 * of sleeping. Mutual exclusion holds (the count is exact, and nobody
 * ever finds another thread inside), every thread gets its turns, and no
 * single wait is long: a spinner gives up after MUTEX_SPIN_NS and queues,
 * and a queued thread is handed the mutex in order.
 */
static struct mutex hammer_mutex = MUTEX_INIT(hammer_mutex, "hammer");
static uint64_t hammer_count;
static int hammer_inside;
static int hammer_overlaps;

struct hammer {
    uint64_t taken;
    uint64_t longest_wait_ns;
};

static int hammer_thread(void *argument)
{
    struct hammer *h = argument;
    for (int i = 0; i < 20000; i++) {
        uint64_t start = timer_uptime_ns();
        mutex_lock(&hammer_mutex);
        uint64_t waited = timer_uptime_ns() - start;
        if (waited > h->longest_wait_ns)
            h->longest_wait_ns = waited;
        if (__atomic_add_fetch(&hammer_inside, 1, __ATOMIC_SEQ_CST) != 1)
            __atomic_add_fetch(&hammer_overlaps, 1, __ATOMIC_RELAXED);
        hammer_count++;
        __atomic_sub_fetch(&hammer_inside, 1, __ATOMIC_SEQ_CST);
        mutex_unlock(&hammer_mutex);
        h->taken++;
    }
    return 0;
}

KTEST(mutex_with_spinning_waiters_stays_exclusive_and_fair)
{
    hammer_count = 0;
    hammer_overlaps = 0;
    struct hammer h[4] = { { 0, 0 } };
    struct thread *t[4];
    for (int i = 0; i < 4; i++)
        t[i] = thread_create("hammer", hammer_thread, &h[i]);
    for (int i = 0; i < 4; i++) {
        KCHECK(t[i] != NULL);
        if (t[i] != NULL)
            thread_join(t[i]);
    }
    KCHECK_EQ(hammer_count, 80000);
    KCHECK_EQ(hammer_overlaps, 0);
    for (int i = 0; i < 4; i++) {
        KCHECK_EQ(h[i].taken, 20000);
        /* Generous for QEMU without KVM; a starved thread waits seconds. */
        KCHECK(h[i].longest_wait_ns < 1000000000ull);
    }
    KCHECK(!mutex_is_held_by_me(&hammer_mutex));
}
