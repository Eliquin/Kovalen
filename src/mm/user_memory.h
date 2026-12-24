/*
 * user_memory.h - RAM for programs: given on first touch, counted when
 * promised.
 *
 * MEMORY ON DEMAND
 * A program's mapping only reserves addresses (proc/process_memory.c).
 * The page-fault handler (mm/fault.c) gives a page RAM the first time it
 * is touched. That makes big, mostly empty heaps, thread stacks and file
 * mappings cheap - but it means RAM is handed out at a moment when the
 * program can no longer be told "no" by a return value.
 *
 * COMMITTING
 * So memory that may need RAM later is counted when it is MAPPED: private
 * anonymous memory, the stack, the program image and private writable
 * file mappings - or, for one that can't need RAM yet, when it can: a
 * private file mapping when it is made writable, a private anonymous one
 * made with no access when it is made usable (K640: a GC's reserved heap
 * range). A mapping (or that protection change) is refused (-ENOMEM) if
 *
 *     promised but not yet given  +  the new pages
 *         >  free pages  +  clean page-cache pages  -  the kernel's reserve
 *
 * i.e. if every page already promised, and this one, could not all be
 * given RAM from what is free (or quickly freed) now. Per program, the
 * promise is also capped at process_memory_limit_pages() (proc/process.h).
 * Shared memory and the page cache are not promised to anyone: they take
 * their RAM at once (shared memory) or can give it back (clean cache).
 *
 * PROMISED ON TOUCH (MEMORY_ON_TOUCH, abi/memory.h, K586)
 * A program may ask for the other bargain on private anonymous memory -
 * musl does for thread stacks, of which a thread touches a few pages of
 * Rust's 2 MiB: the mapping promises nothing, and each page is promised
 * (by the same user_memory_commit, with the same limits) when the fault
 * handler gives it RAM, and taken back when the RAM goes. A page whose
 * promise is refused ends that program alone (mm/fault.c), never another.
 * Once the promise is given, a page that then finds no RAM goes the way
 * of any promised page (below; mm/fault.c may end the biggest program).
 *
 * The kernel can still use RAM meanwhile (its heap, the block cache), so
 * a first touch may find none left even so. Then only that program is
 * ended (exit code EXIT_OUT_OF_MEMORY, a line in the log): the machine
 * never panics for a program's memory, and the kernel's own reserve
 * (USER_MEMORY_RESERVE_PAGES) is never given to programs.
 */
#ifndef MM_USER_MEMORY_H
#define MM_USER_MEMORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "mm/memory.h"

/*
 * Promise `pages` more to a program whose promise so far is *committed
 * (at most `limit` in all), in resource group `group` (sched/rgroup.h:
 * the group's limit holds too; NULL: none). 0, or -ENOMEM (nothing
 * changed).
 */
struct rgroup;
int  user_memory_commit(struct rgroup *group, size_t *committed, size_t limit, size_t pages);
/* Take back a promise of `pages` (the mapping is gone or got smaller),
 * from the same group it was made in. */
void user_memory_uncommit(struct rgroup *group, size_t *committed, size_t pages);
/* Promised pages that got RAM (+n) or gave it back (-n): every private
 * frame of a program, as it comes and goes. */
void user_memory_backed(int64_t delta);

/* Could `pages` be taken right now without the promises above going
 * unbacked and without touching the kernel's reserve? (Shared memory.) */
bool user_memory_can_take(size_t pages);

/*
 * One zeroed page for a program (or for the page cache): from free RAM
 * above the kernel's reserve, after evicting clean page-cache pages if
 * RAM is short. PHYS_NULL if there is none. Never sleeps on I/O, but may
 * take page cache locks (try-locks only).
 */
phys_addr_t user_page_alloc(void);

/* Pages promised to programs but not yet given RAM (SYS_STATS). */
uint64_t user_memory_promised_pages(void);

/* What happened, for tests and statistics. */
struct user_memory_stats {
    uint64_t committed;             /* pages promised to programs          */
    uint64_t backed;                /* of those, given RAM                 */
    uint64_t faults;                /* pages given at first touch           */
    uint64_t copy_on_write;         /* private copies made on a write       */
    uint64_t refused_atomic;        /* faults on program memory refused
                                       because the kernel could not sleep
                                       (a spinlock held, interrupts off):
                                       the access failed with -EFAULT and
                                       the caller retried without the lock */
    uint64_t out_of_memory;         /* programs ended: no RAM for a page    */
};
void user_memory_get_stats(struct user_memory_stats *out);

/* For the fault handler and process_memory.c: count events. */
void user_memory_count_fault(void);
void user_memory_count_copy(void);
void user_memory_count_refused_atomic(void);
void user_memory_count_out_of_memory(void);

#endif
