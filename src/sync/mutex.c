/*
 * mutex.c - see mutex.h.
 */
#include "sync/mutex.h"
#include "sched/thread.h"
#include "lib/panic.h"

void mutex_init(struct mutex *m, const char *name)
{
    m->lock = (struct spinlock)SPINLOCK_INIT(name);
    m->owner = NULL;
    wait_queue_init(&m->waiters, name);
    m->name = name;
}

void mutex_lock(struct mutex *m)
{
    sched_assert_may_block();
    struct thread *self = thread_current();

    uint64_t flags = spin_lock_irqsave(&m->lock);
    if (m->owner == self)
        panic("mutex '%s' locked twice by thread '%s' (it would wait for itself forever)",
              m->name, self->name);

    if (m->owner == NULL) {
        m->owner = self;                /* free: take it */
    } else {
        /* Taken: sleep. mutex_unlock() makes us the owner before waking
         * us, so when the loop ends the mutex is already ours. */
        while (m->owner != self)
            wait_queue_wait(&m->waiters, &m->lock, WAIT_FOREVER);
    }
    spin_unlock_irqrestore(&m->lock, flags);
}

bool mutex_trylock(struct mutex *m)
{
    struct thread *self = thread_current();
    uint64_t flags = spin_lock_irqsave(&m->lock);
    bool acquired = m->owner == NULL;
    if (acquired)
        m->owner = self;
    spin_unlock_irqrestore(&m->lock, flags);
    return acquired;
}

void mutex_unlock(struct mutex *m)
{
    struct thread *self = thread_current();
    uint64_t flags = spin_lock_irqsave(&m->lock);
    if (m->owner != self)
        panic("mutex '%s' unlocked by thread '%s', but %s", m->name, self->name,
              m->owner ? "another thread owns it" : "it isn't locked");

    /* Hand it to the longest waiter (or nobody). */
    m->owner = wait_queue_wake_one(&m->waiters);
    spin_unlock_irqrestore(&m->lock, flags);
}

bool mutex_is_held_by_me(struct mutex *m)
{
    return m->owner == thread_current();
}
