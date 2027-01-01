/*
 * spinlock.h - protect shared data from being changed by two code paths at
 *              the same time.
 *
 * THE PROBLEM
 * The keyboard buffer is written by the keyboard interrupt and read by the
 * shell. If the interrupt fires in the middle of the shell updating the
 * buffer, the data can end up half-updated: a "race condition". Later, with
 * multiple threads (Stage 3) or CPU cores, the same problem appears
 * everywhere.
 *
 * THE SOLUTION
 * A lock. Before touching the shared data you "acquire" the lock; if it's
 * taken, you wait ("spin") until it's yours. Taking it must be ATOMIC - one
 * indivisible step - which the CPU guarantees with special instructions
 * (here via GCC's __atomic built-ins: "lock cmpxchg" and "lock xadd").
 *
 * A TICKET LOCK (K864), like the numbered tickets at a counter: `next` is
 * the number the next comer draws, `owner` the number being served. A
 * free lock (`owner` == `next`) is taken with one compare-exchange that
 * moves `next` on; a busy one sends the CPU to the slow path, which turns
 * interrupts off, draws a ticket (one atomic add on `next`) and waits
 * until `owner` shows it (SYNC-01). To let go, the holder moves `owner` on
 * by one.
 * So waiters are served in the order they came (first come, first served).
 * The old lock (test-and-test-and-set, until K864) let whichever CPU won
 * the race take it - usually the one that had just let go, whose cache
 * still held the line - so a CPU could wait far longer than its share
 * (K527's 4.35 ms on the Legion is the kind of wait this bounds). Both
 * halves are 16 bits: 65,536 tickets in flight, far more than the CPUs
 * that can wait at once (one per CPU, plus one per nesting level of
 * interrupts that take spinlocks). Free is owner == next; zeroed memory
 * is a free lock, as before.
 *
 * UNDER A HYPERVISOR: TEST-AND-SET (Linux's virt_spin_lock does the same).
 * A ticket lock hands the lock to one waiter in particular; if the
 * hypervisor has put that virtual CPU aside, every other waiter waits
 * for it, milliseconds at a time. Measured on QEMU (4 virtual CPUs on a
 * shared host): 4 threads on one lock took 9.3 million locks a second
 * with test-and-set and 0.46 million with tickets. So the mode is chosen
 * at boot (spinlock_mode_configure): tickets on real hardware (the
 * Legion), test-and-set when CPUID says a hypervisor runs us; the boot
 * option `spinlock=ticket` or `spinlock=tas` overrides. Test-and-set
 * uses the same word: it takes the lock with a compare-exchange only
 * when it is free (owner == next), so the two modes exclude each other
 * correctly even mixed (the tests switch to tickets for a while).
 *
 * NO SPINLOCK IN AN NMI (or a machine check). A waiter holds a place in
 * the line: an NMI that came while its CPU waited for lock L, and that
 * waited for L too, would stand behind its own CPU's ticket forever.
 * Kovalen's NMI paths take no locks (idt.c, watchdog_nmi, hpet_nmi) and
 * must stay that way; nor may the panic path wait for a spinlock (it can
 * run from an NMI, a machine check or a CPU already in line: panic.c and
 * the crash report print with kprintf_unlocked and read the memory
 * statistics and the log without their locks once panic_in_progress()). spin_trylock draws
 * no ticket and is safe anywhere.
 *
 * A WAITER IS NOT INTERRUPTED. A CPU waiting in line for lock M keeps
 * interrupts off until M is its own, even when spin_lock was called with
 * them on (spin_lock_contended). Otherwise tickets add a deadlock that
 * test-and-set did not have: CPU A in line for M takes an interrupt whose
 * handler waits for lock N; CPU B holds N (irqsave) and waits for M
 * behind A's ticket. With test-and-set B would simply have taken M.
 * Holding M with interrupts on while a handler takes N, and B nesting M
 * inside N, is still a deadlock in either mode (the classic rule: a lock
 * nested inside an irq-safe lock must itself be taken irqsave
 * everywhere); no checker enforces that yet (K911).
 *
 * INTERRUPTS
 * On one CPU, a plain spinlock is not enough: if code holding the lock is
 * interrupted and the interrupt handler tries to take the same lock, it
 * spins forever (the holder can't run until the handler finishes). So we
 * also block interrupts while holding the lock: spin_lock_irqsave().
 * USE spin_lock_irqsave() FOR ANY DATA AN INTERRUPT HANDLER TOUCHES.
 *
 * PREEMPTION
 * Holding a spinlock also blocks thread switches (see sched/preempt.h): a
 * thread must never be put aside while others may be spinning on its lock.
 * The flip side: NEVER sleep (block) while holding a spinlock. The
 * scheduler checks this and panics if you do.
 *
 * SEVERAL CPUS
 * With more than one CPU a lock really is contended: its holder runs on
 * another CPU and will be done soon, so waiting is right. Two details make
 * the waiting safe:
 *  - a waiter writes the lock once (its ticket) and then only READS
 *    `owner`: a crowd of waiters does not take the cache line from each
 *    other or from the holder (the old lock's retried exchanges did);
 *  - while it waits, a CPU still answers TLB shootdown requests (smp.c).
 *    The waiter usually has interrupts off; if the lock's holder is
 *    waiting for THIS CPU to confirm a TLB invalidation, and this CPU
 *    waited for the lock without answering, the two would wait for each
 *    other forever.
 *
 * DEADLOCK DETECTION
 * A lock that never becomes free is a kernel bug. Instead of freezing
 * silently, we panic with the lock's name, which CPU holds it (or that
 * the holder isn't recorded: it changes hands), how long we waited and
 * how many times we spun, so the bug can be found. Three cases are named
 * apart: one CPU (the holder was interrupted: certain at once), held by
 * this very CPU with several running (equally certain), and a wait longer
 * than the limit with several CPUs - 5 s, or the boot option
 * `spinlock_timeout=N` in seconds (spin_lock_contended in spinlock.c).
 *
 * CONTENTION is counted on the slow path only (sync/sync_stats.h).
 */
#ifndef SYNC_SPINLOCK_H
#define SYNC_SPINLOCK_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "sched/preempt.h"

struct spinlock {
    union {
        volatile uint32_t word; /* both halves, for the one atomic add that
                                 * draws a ticket and reads `owner` at once */
        struct {
            volatile uint16_t owner;    /* the ticket served now (low half) */
            volatile uint16_t next;     /* the next ticket drawn (high half) */
        };
    };
    volatile uint32_t holder;   /* CPU index + 1 of the holder (diagnostics):
                                 * written right after the lock is won and
                                 * before it is let go, read by another
                                 * CPU's deadlock report - so atomically */
    const char       *name;     /* for error messages                       */
    const void       *taken_at; /* where the holder took it (a code address
                                 * in the function that took it; K527): read
                                 * by a waiter for the longest-wait record.
                                 * Written right after `holder`, never
                                 * cleared - a waiter that reads it in the
                                 * moment between a hand-over and the new
                                 * holder's store sees the last holder's */
};

#define SPINLOCK_INIT(lock_name) { .word = 0, .holder = 0, .name = (lock_name) }

/* One ticket, in `word` (the `next` half). */
#define SPIN_TICKET_ONE (1u << 16)
/* The wait's ticket while none is drawn yet (spinlock.c, spin_turn). */
#define SPIN_NO_TICKET  0xFFFFFFFFu

/* Tickets (true) or test-and-set (false): UNDER A HYPERVISOR above. Read
 * on every lock; set at boot, changed later only by the tests. */
extern bool spin_tickets;

/* Is a lock word free (owner == next)? */
static inline bool spin_word_free(uint32_t word)
{
    return (uint16_t)word == (uint16_t)(word >> 16);
}

/* Record (or clear) the holder: see `holder`. */
static inline void spin_set_holder(struct spinlock *lock, uint32_t holder)
{
    __atomic_store_n(&lock->holder, holder, __ATOMIC_RELAXED);
}

/* The address of this instruction, in the function the inline code was
 * expanded into: one `lea`, no memory access (K527, `taken_at`). */
#define SPIN_HERE()                                                          \
    ({                                                                       \
        const void *here_;                                                   \
        __asm__("lea 0(%%rip), %0" : "=r"(here_));                           \
        here_;                                                               \
    })

/* Record the new holder: its CPU and where it took the lock. */
#define spin_set_taker(lock)                                                 \
    do {                                                                     \
        spin_set_holder((lock), this_cpu_index() + 1);                       \
        __atomic_store_n(&(lock)->taken_at, SPIN_HERE(), __ATOMIC_RELAXED);  \
    } while (0)

/* Why a wait was judged stuck (spinlock.c, HOW LONG IS "STUCK"?). */
enum spin_stuck_why {
    SPIN_STUCK_SINGLE_CPU,      /* one CPU runs: the holder can't go on   */
    SPIN_STUCK_SAME_CPU,        /* several run; this very CPU holds it    */
    SPIN_STUCK_TIME,            /* several run; over spinlock_timeout     */
    SPIN_STUCK_SPINS,           /* several run; the spin limit, the clock
                                   having hardly moved                    */
};

/* Called when a lock looks stuck: panics with spinlock_stuck_describe's
 * text. Defined in spinlock.c. */
__attribute__((noreturn)) void spinlock_stuck(struct spinlock *lock, uint64_t waited_ms,
                                              uint64_t spins, enum spin_stuck_why why);

/* The deadlock report's text, into out[size] (cut to fit; its length).
 * `holder` as struct spinlock keeps it (CPU index + 1, 0: not recorded),
 * `this_cpu` the waiting CPU's index, `limit_s` the multi-CPU limit. Apart
 * from the panic so the tests can read it. */
size_t spinlock_stuck_describe(char *out, size_t size, const char *name, uint32_t holder,
                               uint32_t this_cpu, uint64_t waited_ms, uint64_t spins,
                               enum spin_stuck_why why, uint32_t limit_s);

/* The multi-CPU limit (seconds) and its boot option `spinlock_timeout=`. */
#define SPINLOCK_TIMEOUT_DEFAULT_S 5
#define SPINLOCK_TIMEOUT_MIN_S     1
#define SPINLOCK_TIMEOUT_MAX_S     300

/* Read the option's value ("30"): true and *seconds for a whole number
 * from SPINLOCK_TIMEOUT_MIN_S to _MAX_S, false for anything else. */
bool spinlock_timeout_parse(const char *text, uint32_t *seconds);

/* At boot, before the other CPUs start: use `value` (the text after
 * "spinlock_timeout=", or NULL when the option isn't given). A refused
 * value is logged and the default kept. Returns the limit in effect. */
uint32_t spinlock_watchdog_configure(const char *value);
uint32_t spinlock_timeout_seconds(void);

/* The slow path (spinlock.c): interrupts off, then a ticket drawn and
 * its turn awaited (tickets), or the lock retried until free
 * (test-and-set). Not inlined: its return address names the code that
 * waited (K527). */
__attribute__((noinline)) void spin_lock_contended(struct spinlock *lock);

/* Tests only (SYNC-01): called at the top of the slow path, before
 * interrupts go off - the place an interrupt can still land - so a test
 * can act as that interrupt. NULL (the default) in normal running; not in
 * the release kernel at all (spinlock.c is in RELEASE_VARIANT_SOURCES: no
 * writable function pointer called by every contended lock). */
extern void (*spin_test_window_hook)(struct spinlock *lock);

/* The mode: `value` is the text after "spinlock=" or NULL; NULL picks by
 * CPUID (a hypervisor: test-and-set). Logged; returns spin_tickets. At
 * boot, before the other CPUs start. */
bool spinlock_mode_configure(const char *value);
/* The option's words: "ticket" (true, *tickets true), "tas" (true, false);
 * anything else false, *tickets untouched. */
bool spinlock_mode_parse(const char *value, bool *tickets);
/* Tests only: tickets on (true) or off, returning the old mode. Safe at
 * any time (UNDER A HYPERVISOR above). */
bool spinlock_set_tickets_for_tests(bool tickets);

/*
 * Take the lock WITHOUT touching the preemption counter. Only for code
 * that runs with interrupts off and accounts for preemption itself: the
 * scheduler's own lock, which is handed from one thread to the next
 * across a thread switch (sched.c).
 */
/* Take a free lock with one compare-exchange (no ticket drawn, no
 * holder recorded). A plain read first: don't take the cache line from a
 * holder for an exchange that is bound to fail. */
static inline bool spin_try_take(struct spinlock *lock)
{
    uint32_t old = __atomic_load_n(&lock->word, __ATOMIC_RELAXED);
    return spin_word_free(old) &&
           __atomic_compare_exchange_n(&lock->word, &old, old + SPIN_TICKET_ONE, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static inline void raw_spin_lock(struct spinlock *lock)
{
    /*
     * A free lock is taken with one compare-exchange, in either mode: it
     * succeeds only when `owner` equals `next`, so nobody is in line and
     * first come, first served holds. Anything else goes to the slow
     * path, which turns interrupts off FIRST and only then draws a ticket
     * (tickets) or retries (test-and-set).
     *
     * Why not draw the ticket here with one fetch-add (SYNC-01, outside
     * review, 1 January 2027): between the fetch-add and the slow path's
     * irq_save an interrupt could land on a CPU already holding a ticket,
     * and the deadlock of A WAITER IS NOT INTERRUPTED above was open
     * again for those few instructions. With no ticket drawn before
     * interrupts are off, an interrupt there leaves nothing in line.
     * The compare-exchange costs what the fetch-add did (one locked
     * instruction on a free lock; spin_try_take reads first).
     */
    if (__builtin_expect(!spin_try_take(lock), 0))
        spin_lock_contended(lock);
    spin_set_taker(lock);
}

/* Take the lock only if it is free right now, drawing no ticket (so it
 * never waits in line): one compare-and-exchange of the whole word. */
static inline bool raw_spin_trylock(struct spinlock *lock)
{
    if (!spin_try_take(lock))
        return false;
    spin_set_taker(lock);
    return true;
}

static inline void raw_spin_unlock(struct spinlock *lock)
{
    spin_set_holder(lock, 0);
    /* Serve the next ticket. Only the holder writes `owner`, so a plain
     * read and a 16-bit store are enough (x86 keeps an aligned 16-bit
     * store atomic next to the 32-bit add of a CPU drawing a ticket).
     * __ATOMIC_RELEASE: everything done inside the lock is visible to the
     * next holder before it can see its turn. */
    uint16_t owner = __atomic_load_n(&lock->owner, __ATOMIC_RELAXED);
    __atomic_store_n(&lock->owner, (uint16_t)(owner + 1), __ATOMIC_RELEASE);
}

static inline void spin_lock(struct spinlock *lock)
{
    preempt_disable();
    raw_spin_lock(lock);
}

static inline bool spin_trylock(struct spinlock *lock)
{
    preempt_disable();
    if (raw_spin_trylock(lock))
        return true;
    preempt_enable();
    return false;
}

static inline void spin_unlock(struct spinlock *lock)
{
    raw_spin_unlock(lock);
    preempt_enable();
}

/* Lock + block interrupts. Returns the old interrupt state for unlock. */
static inline uint64_t spin_lock_irqsave(struct spinlock *lock)
{
    uint64_t flags = irq_save();
    spin_lock(lock);
    return flags;
}

static inline void spin_unlock_irqrestore(struct spinlock *lock, uint64_t flags)
{
    raw_spin_unlock(lock);
    preempt_enable_no_resched();
    irq_restore(flags);
    /* Only now, with interrupts back on, may a postponed switch happen. */
    preempt_check_resched();
}

static inline bool spin_is_locked(const struct spinlock *lock)
{
    return !spin_word_free(__atomic_load_n(&lock->word, __ATOMIC_ACQUIRE));
}

/* CPUs waiting in line for the lock right now (not counting its holder):
 * diagnostics and the tests. A snapshot. */
static inline uint32_t spin_waiters(const struct spinlock *lock)
{
    uint32_t word = __atomic_load_n(&lock->word, __ATOMIC_RELAXED);
    uint16_t in_line = (uint16_t)((uint16_t)(word >> 16) - (uint16_t)word);
    return in_line > 0 ? in_line - 1u : 0;
}

#endif
