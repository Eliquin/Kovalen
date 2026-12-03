/*
 * mutex_test.c - tests for mutexes and semaphores.
 * (Same rule as sched_test.c: join all threads before checking.)
 */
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

KTEST(semaphores_pass_items_between_threads_in_order)
{
    ring_write = ring_read = 0;
    enum { ITEMS = 500 };
    struct thread *c = thread_create("consumer", consumer, (void *)(uintptr_t)ITEMS);
    struct thread *p = thread_create("producer", producer, (void *)(uintptr_t)ITEMS);
    int consumer_result = c ? thread_join(c) : 0;
    if (p)
        thread_join(p);
    KCHECK(c != NULL && p != NULL);
    KCHECK_EQ(consumer_result, 1);
    KCHECK_EQ(semaphore_count(&free_slots), QUEUE_SLOTS);
    KCHECK_EQ(semaphore_count(&used_slots), 0);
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
