/*
 * rwsem.h - a sleeping reader-writer lock ("read-write semaphore").
 *
 * WHY
 * A mutex lets one thread in at a time. Some data is read far more often
 * than it is changed, and the readers could all be inside at once: a
 * program's memory map is looked at by every page fault of every one of
 * its threads, and changed only by map, unmap and protect (K831; before
 * it, one slow fault - a file read from disk - held up every other
 * thread's). An rwsem lets any number of READERS in together, or one
 * WRITER alone. Like a mutex, a holder may sleep.
 *
 * FAIRNESS: FIRST COME, FIRST SERVED, IN TURNS
 * Waiters queue in arrival order. A reader that arrives while anyone
 * waits queues too, even if only readers hold the lock: otherwise a
 * steady stream of readers (faults) would keep a writer (an unmap) out
 * forever. When the lock comes free, the releasing thread HANDS it to
 * the head of the queue: a writer alone, or every reader up to the next
 * waiting writer, together. (Linux's rw_semaphore keeps the same order;
 * it also spins, which this one does not: its writers are rare.)
 *
 * WHO HOLDS IT
 * Each thread records the rwsems it holds, in either mode (struct thread,
 * RWSEM_HELD_MAX of them), so `rwsem_held_by_me` can answer for a reader
 * too: the fault handler uses it to refuse a fault inside its own
 * process's lock rather than wait for itself forever. Taking an rwsem a
 * thread already holds, in either mode, panics with the lock's name: a
 * second read could wait behind a queued writer that waits for the
 * first.
 *
 * BUGS IT CATCHES (with a panic and a clear message)
 *   - taking an rwsem this thread holds already, in either mode
 *   - releasing one it doesn't hold, or in the other mode
 *   - holding more than RWSEM_HELD_MAX at once
 *   - taking one where the thread can't sleep
 */
#ifndef SYNC_RWSEM_H
#define SYNC_RWSEM_H

#include <stdbool.h>
#include <stdint.h>
#include "sync/spinlock.h"
#include "lib/list.h"

struct thread;

#define RWSEM_HELD_MAX 4

struct rwsem {
    struct spinlock   lock;     /* protects the fields below           */
    struct thread    *writer;   /* the holder in write mode, or NULL   */
    uint32_t          readers;  /* holders in read mode                */
    struct list_node  waiters;  /* struct rwsem_waiter, in arrival order */
    const char       *name;
};

#define RWSEM_INIT(var, rwsem_name) {                                        \
        .lock = SPINLOCK_INIT(rwsem_name), .writer = NULL, .readers = 0,    \
        .waiters = LIST_INIT((var).waiters), .name = (rwsem_name) }

void rwsem_init(struct rwsem *s, const char *name);
void rwsem_read_lock(struct rwsem *s);
void rwsem_read_unlock(struct rwsem *s);
/* Take it for reading only if that needs no wait (no writer holds it or
 * waits for it) and this thread doesn't hold it already: true if taken.
 * Never sleeps (K851: the compressor visits other processes' memory
 * without ever waiting on one, whatever locks its caller holds). */
bool rwsem_try_read_lock(struct rwsem *s);
void rwsem_write_lock(struct rwsem *s);
void rwsem_write_unlock(struct rwsem *s);
bool rwsem_held_by_me(const struct rwsem *s);        /* in either mode */
bool rwsem_write_held_by_me(const struct rwsem *s);
/* Holders and waiters right now (tests, diagnostics; a snapshot). */
uint32_t rwsem_readers(struct rwsem *s);
uint32_t rwsem_waiters(struct rwsem *s);

#endif
