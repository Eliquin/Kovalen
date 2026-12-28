/*
 * rwsem_test.c - tests for the reader-writer lock (sync/rwsem.h, K831).
 * (Same rule as sched_test.c: join all threads before checking.)
 */
#include <stdbool.h>
#include <stdint.h>
#include "sync/rwsem.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "test/ktest.h"

/* --- readers are inside together --- */

static struct rwsem share_sem = RWSEM_INIT(share_sem, "share");
static volatile uint32_t inside, most_inside, arrived;

static int read_and_wait_for_company(void *argument)
{
    uint32_t want = (uint32_t)(uintptr_t)argument;
    rwsem_read_lock(&share_sem);
    uint32_t now = __atomic_add_fetch(&inside, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&arrived, 1, __ATOMIC_SEQ_CST);
    for (;;) {                          /* (a max, by compare-and-swap) */
        uint32_t seen = __atomic_load_n(&most_inside, __ATOMIC_SEQ_CST);
        if (now <= seen || __atomic_compare_exchange_n(&most_inside, &seen, now, false,
                                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            break;
    }
    /* Stay until every reader is in (or 2 s): with a lock that let one
     * in at a time, the others could never join. */
    uint64_t give_up = timer_uptime_ms() + 2000;
    while (__atomic_load_n(&arrived, __ATOMIC_SEQ_CST) < want && timer_uptime_ms() < give_up)
        thread_sleep_ms(1);
    __atomic_sub_fetch(&inside, 1, __ATOMIC_SEQ_CST);
    rwsem_read_unlock(&share_sem);
    return 0;
}

KTEST(rwsem_lets_readers_in_together)
{
    enum { READERS = 4 };
    inside = most_inside = arrived = 0;
    struct thread *t[READERS];
    for (int i = 0; i < READERS; i++)
        t[i] = thread_create("reader", read_and_wait_for_company, (void *)(uintptr_t)READERS);
    for (int i = 0; i < READERS; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    KCHECK_EQ(most_inside, READERS);
    KCHECK_EQ(rwsem_readers(&share_sem), 0);
}

/* --- a writer is alone --- */

static struct rwsem count_sem = RWSEM_INIT(count_sem, "count");
static volatile uint64_t counter;
static volatile uint32_t torn_reads;

static int write_many(void *argument)
{
    int rounds = (int)(uintptr_t)argument;
    for (int i = 0; i < rounds; i++) {
        rwsem_write_lock(&count_sem);
        uint64_t value = counter;
        thread_yield();                 /* a reader or writer would see the gap */
        counter = value + 1;
        thread_yield();
        counter = value + 2;
        rwsem_write_unlock(&count_sem);
    }
    return 0;
}

static int read_many(void *argument)
{
    int rounds = (int)(uintptr_t)argument;
    for (int i = 0; i < rounds; i++) {
        rwsem_read_lock(&count_sem);
        if (counter % 2 != 0)           /* a writer is half done: excluded? */
            __atomic_add_fetch(&torn_reads, 1, __ATOMIC_RELAXED);
        thread_yield();
        rwsem_read_unlock(&count_sem);
    }
    return 0;
}

KTEST(rwsem_writer_excludes_readers_and_writers)
{
    enum { WRITERS = 3, READERS = 3, ROUNDS = 200 };
    counter = 0;
    torn_reads = 0;
    struct thread *t[WRITERS + READERS];
    for (int i = 0; i < WRITERS + READERS; i++)
        t[i] = thread_create(i < WRITERS ? "writer" : "reader",
                             i < WRITERS ? write_many : read_many, (void *)(uintptr_t)ROUNDS);
    int created = 0;
    for (int i = 0; i < WRITERS + READERS; i++)
        if (t[i] != NULL) {
            thread_join(t[i]);
            created++;
        }
    KCHECK_EQ(created, WRITERS + READERS);
    KCHECK_EQ(counter, 2u * WRITERS * ROUNDS);
    KCHECK_EQ(torn_reads, 0);
    KCHECK(count_sem.writer == NULL);
}

/* --- a waiting writer is not passed by newer readers --- */

static struct rwsem order_sem = RWSEM_INIT(order_sem, "order");
static char order[4];
static volatile int order_at;

static int take_and_note(void *argument)
{
    char who = (char)(uintptr_t)argument;
    if (who == 'W') {
        rwsem_write_lock(&order_sem);
        order[order_at++] = who;
        rwsem_write_unlock(&order_sem);
    } else {
        rwsem_read_lock(&order_sem);
        order[__atomic_fetch_add(&order_at, 1, __ATOMIC_SEQ_CST)] = who;
        rwsem_read_unlock(&order_sem);
    }
    return 0;
}

KTEST(rwsem_queued_writer_goes_before_later_readers)
{
    order_at = 0;
    rwsem_read_lock(&order_sem);        /* we read: the writer must queue */
    struct thread *w = thread_create("writer", take_and_note, (void *)(uintptr_t)'W');
    thread_sleep_ms(10);
    /* A reader now could share our read - but the writer waits first. */
    struct thread *r = thread_create("reader", take_and_note, (void *)(uintptr_t)'R');
    thread_sleep_ms(10);
    uint32_t waiting = rwsem_waiters(&order_sem);
    int noted_while_held = order_at;
    rwsem_read_unlock(&order_sem);
    if (w != NULL)
        thread_join(w);
    if (r != NULL)
        thread_join(r);
    KCHECK(w != NULL && r != NULL);
    KCHECK_EQ(waiting, 2);
    KCHECK_EQ(noted_while_held, 0);
    KCHECK_EQ(order_at, 2);
    KCHECK_EQ(order[0], 'W');
    KCHECK_EQ(order[1], 'R');
}

/* --- who holds it --- */

static int holds_it(void *argument)
{
    return rwsem_held_by_me(argument) ? 1 : 0;
}

KTEST(rwsem_knows_its_holders_in_both_modes)
{
    struct rwsem s;
    rwsem_init(&s, "local");
    KCHECK(!rwsem_held_by_me(&s));
    rwsem_read_lock(&s);
    bool reading = rwsem_held_by_me(&s) && !rwsem_write_held_by_me(&s);
    struct thread *other = thread_create("holder?", holds_it, &s);
    int other_holds = other != NULL ? thread_join(other) : -1;
    rwsem_read_unlock(&s);
    bool released = !rwsem_held_by_me(&s);
    rwsem_write_lock(&s);
    bool writing = rwsem_held_by_me(&s) && rwsem_write_held_by_me(&s);
    rwsem_write_unlock(&s);
    KCHECK(reading);
    KCHECK_EQ(other_holds, 0);
    KCHECK(released);
    KCHECK(writing);
    KCHECK(!rwsem_held_by_me(&s));
    KCHECK_EQ(rwsem_readers(&s), 0);
}
