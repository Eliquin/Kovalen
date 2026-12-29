/*
 * rwsem.c - see rwsem.h (FAIRNESS, WHO HOLDS IT).
 *
 * THE WAITERS
 * As in mutex.c: each sleeping thread has a struct rwsem_waiter on its
 * own stack, in the queue in arrival order, with a wait queue of its own.
 * A waiter never takes the lock itself: the thread that frees it grants
 * it (grant_locked) - takes the waiter off the queue, makes it a holder,
 * sets `granted`, wakes it. So a woken waiter always holds the lock, and
 * no newcomer can slip in between.
 */
#include <stdint.h>
#include "sync/rwsem.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "lib/panic.h"

struct rwsem_waiter {
    struct list_node  node;         /* in s->waiters                      */
    struct thread    *thread;
    struct wait_queue queue;        /* only this waiter sleeps on it      */
    bool              write;
    bool              granted;      /* a releaser made it a holder        */
};

void rwsem_init(struct rwsem *s, const char *name)
{
    s->lock = (struct spinlock)SPINLOCK_INIT(name);
    s->writer = NULL;
    s->readers = 0;
    list_init(&s->waiters);
    s->name = name;
}

/* ---------------------------------------------- the holder's record -- */

/* Only the thread itself writes its record, so no lock is needed. */
static int held_slot(const struct thread *self, const struct rwsem *s)
{
    for (int i = 0; i < RWSEM_HELD_MAX; i++)
        if (self->rwsems_held[i] == s)
            return i;
    return -1;
}

static void note_taking(struct thread *self, const struct rwsem *s, const char *mode)
{
    if (held_slot(self, s) >= 0)
        panic("rwsem '%s' taken for %s by thread '%s', which holds it already "
              "(it could wait for itself forever)", s->name, mode, self->name);
}

static void note_held(struct thread *self, struct rwsem *s)
{
    int free_slot = held_slot(self, NULL);
    if (free_slot < 0)
        panic("thread '%s' holds more than %d rwsems (taking '%s')", self->name,
              RWSEM_HELD_MAX, s->name);
    self->rwsems_held[free_slot] = s;
}

static void note_released(struct thread *self, const struct rwsem *s, const char *mode)
{
    int slot = held_slot(self, s);
    if (slot < 0)
        panic("rwsem '%s' released (%s) by thread '%s', which doesn't hold it", s->name,
              mode, self->name);
    self->rwsems_held[slot] = NULL;
}

bool rwsem_held_by_me(const struct rwsem *s)
{
    return held_slot(thread_current(), s) >= 0;
}

bool rwsem_write_held_by_me(const struct rwsem *s)
{
    return __atomic_load_n(&s->writer, __ATOMIC_RELAXED) == thread_current();
}

/* ------------------------------------------------------- granting -- */

/* One more reader (s->lock held). The count can't reach the limit while
 * the kernel has at most THREADS_MAX_TOTAL threads, each holding a given
 * rwsem once (held_slot), but the rwsem keeps its own invariant: a wrap
 * would let a writer in beside readers, so it stops loudly instead (the
 * outside review of src/sync). */
static void add_reader_locked(struct rwsem *s)
{
    KASSERT(s->readers < UINT32_MAX);
    s->readers++;
}

/* The lock may have come free (s->lock held): grant it to the head of the
 * queue - a writer alone, or every reader up to the next writer. */
static void grant_locked(struct rwsem *s)
{
    while (!list_empty(&s->waiters)) {
        struct rwsem_waiter *w = list_entry(s->waiters.next, struct rwsem_waiter, node);
        if (w->write) {
            if (s->writer == NULL && s->readers == 0) {
                __atomic_store_n(&s->writer, w->thread, __ATOMIC_RELAXED);
                list_remove(&w->node);
                w->granted = true;
                wait_queue_wake_all(&w->queue);
            }
            return;                     /* a writer goes alone */
        }
        if (s->writer != NULL)
            return;
        add_reader_locked(s);
        list_remove(&w->node);
        w->granted = true;
        wait_queue_wake_all(&w->queue);
    }
}

/* Queue and sleep until granted (s->lock held, released on return). */
static void wait_for_grant(struct rwsem *s, struct thread *self, bool write, uint64_t flags)
{
    struct rwsem_waiter w = { .thread = self, .write = write, .granted = false };
    list_node_init(&w.node);
    wait_queue_init(&w.queue, s->name);
    list_push_back(&s->waiters, &w.node);
    while (!w.granted) {
        int result = wait_queue_wait(&w.queue, &s->lock, WAIT_FOREVER);
        KASSERT(result == 0);           /* uninterruptible, no deadline */
    }
    spin_unlock_irqrestore(&s->lock, flags);
}

/* --------------------------------------------------------- the API -- */

void rwsem_read_lock(struct rwsem *s)
{
    sched_assert_may_block();
    struct thread *self = thread_current();
    note_taking(self, s, "reading");
    uint64_t flags = spin_lock_irqsave(&s->lock);
    /* Not past anyone waiting (FAIRNESS): a writer may be first in line. */
    if (s->writer == NULL && list_empty(&s->waiters)) {
        add_reader_locked(s);
        spin_unlock_irqrestore(&s->lock, flags);
    } else {
        wait_for_grant(s, self, false, flags);
    }
    note_held(self, s);
}

bool rwsem_try_read_lock(struct rwsem *s)
{
    struct thread *self = thread_current();
    /* Held already (in either mode), or no room to note it: no. Not past
     * anyone waiting either (FAIRNESS), and never a wait. */
    if (held_slot(self, s) >= 0 || held_slot(self, NULL) < 0)
        return false;
    uint64_t flags = spin_lock_irqsave(&s->lock);
    bool taken = s->writer == NULL && list_empty(&s->waiters);
    if (taken)
        add_reader_locked(s);
    spin_unlock_irqrestore(&s->lock, flags);
    if (taken)
        note_held(self, s);
    return taken;
}

void rwsem_read_unlock(struct rwsem *s)
{
    struct thread *self = thread_current();
    note_released(self, s, "reading");
    uint64_t flags = spin_lock_irqsave(&s->lock);
    if (s->readers == 0 || s->writer == self)
        panic("rwsem '%s' read-unlocked by thread '%s', which doesn't read it", s->name,
              self->name);
    if (--s->readers == 0)
        grant_locked(s);
    spin_unlock_irqrestore(&s->lock, flags);
}

void rwsem_write_lock(struct rwsem *s)
{
    sched_assert_may_block();
    struct thread *self = thread_current();
    note_taking(self, s, "writing");
    uint64_t flags = spin_lock_irqsave(&s->lock);
    if (s->writer == NULL && s->readers == 0 && list_empty(&s->waiters)) {
        __atomic_store_n(&s->writer, self, __ATOMIC_RELAXED);
        spin_unlock_irqrestore(&s->lock, flags);
    } else {
        wait_for_grant(s, self, true, flags);
    }
    note_held(self, s);
}

void rwsem_write_unlock(struct rwsem *s)
{
    struct thread *self = thread_current();
    uint64_t flags = spin_lock_irqsave(&s->lock);
    if (s->writer != self) {
        spin_unlock_irqrestore(&s->lock, flags);
        panic("rwsem '%s' write-unlocked by thread '%s', but %s", s->name, self->name,
              s->writer != NULL ? "another thread writes it" : "nobody writes it");
    }
    __atomic_store_n(&s->writer, NULL, __ATOMIC_RELAXED);
    grant_locked(s);
    spin_unlock_irqrestore(&s->lock, flags);
    note_released(self, s, "writing");
}

uint32_t rwsem_readers(struct rwsem *s)
{
    uint64_t flags = spin_lock_irqsave(&s->lock);
    uint32_t n = s->readers;
    spin_unlock_irqrestore(&s->lock, flags);
    return n;
}

uint32_t rwsem_waiters(struct rwsem *s)
{
    uint64_t flags = spin_lock_irqsave(&s->lock);
    uint32_t n = 0;
    list_for_each(link, &s->waiters)
        n++;
    spin_unlock_irqrestore(&s->lock, flags);
    return n;
}
