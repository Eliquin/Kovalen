/*
 * spinlock.c - waiting for a busy lock, and what happens when it's stuck.
 * (The fast path is in spinlock.h, as inline code.)
 */
#include "sync/spinlock.h"
#include "sync/sync_stats.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/tsc.h"
#include "drivers/timer.h"
#include "lib/format.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "arch/x86_64/cpu.h"

/*
 * HOW LONG IS "STUCK"?
 *
 * ONE CPU: a holder cannot be switched out (holding a lock disables
 * preemption) and cannot sleep, so the only way to find a lock taken is
 * that the code holding it was INTERRUPTED and the interrupt handler (or
 * exception path) now wants the same lock. The holder can never run again
 * until we give up: any contended spin is a certain deadlock, and waiting
 * longer only delays the report. 2^24 pause iterations is between tens of
 * milliseconds and about a second (PAUSE takes 10 to 140 cycles depending
 * on the CPU generation) - long enough never to trigger on a merely slow
 * emulator, short enough that the panic message appears at once.
 *
 * SEVERAL CPUS, HELD BY THIS ONE: the same certainty. The holder field
 * names this very CPU only while this CPU holds the lock (only this CPU
 * writes its own number there, and it clears it before letting go), and
 * the code holding it can't run again while we spin here. Reported at the
 * first look (CHECK_EVERY spins), apart from the timeout below.
 *
 * SEVERAL CPUS: the holder runs elsewhere and makes progress. No lock in
 * Kovalen is held for more than milliseconds, so 5 SECONDS of real time
 * (the timer's ticks) is a safe verdict. The boot option
 * `spinlock_timeout=N` (seconds, SPINLOCK_TIMEOUT_MIN_S to _MAX_S) changes
 * it: shorter to catch a stall sooner while chasing one, longer under a
 * debugger or a very slow emulator. If the timer itself is stuck (its CPU
 * waits with interrupts off), an iteration limit - minutes on a fast CPU
 * for every 5 s of the time limit - still ends the wait with a report.
 *
 * The holder can read 0 for a moment while the lock changes hands: it is
 * written right AFTER the ticket comes up and cleared right BEFORE the
 * store that serves the next one. The report says so; it never reads 0 as
 * "free" (spinlock.h, struct spinlock).
 */
#define SINGLE_CPU_SPIN_LIMIT   (1ull << 24)
#define MULTI_CPU_SPINS_PER_5_S (1ull << 34)
#define CHECK_EVERY             (1u << 12)  /* look at the clock this often */
/* An untimed wait still spinning after this many looks is timed from here
 * for the longest-wait record (K527): two TSC reads, only for waits that
 * already spun a while, and they start being timed early enough that the
 * record is close (4096 spins could be milliseconds under an emulator). */
#define LONG_FROM_SPINS         64u
_Static_assert((CHECK_EVERY & (CHECK_EVERY - 1)) == 0,
               "CHECK_EVERY must be a power of two (spins & (CHECK_EVERY - 1))");

/* Set once at boot (spinlock_watchdog_configure), before the other CPUs
 * start; read by the waits after that. */
static uint32_t timeout_s = SPINLOCK_TIMEOUT_DEFAULT_S;

static uint64_t multi_cpu_spin_limit(uint32_t seconds)
{
    uint32_t fives = (seconds + 4) / 5;     /* whole 5 s steps, at least 1 */
    return MULTI_CPU_SPINS_PER_5_S * (fives > 0 ? fives : 1);
}

static void spin_wait_turn(struct spinlock *lock, uint32_t ticket);

/* Tickets unless spinlock_mode_configure finds a hypervisor (spinlock.h). */
bool spin_tickets = true;

/* Is the wait over: our ticket served, or (test-and-set) the lock free and
 * taken? The acquire load that sees our ticket pairs with the last
 * holder's release store of `owner`. With no ticket yet, the mode is read
 * on every spin: tickets draw one (the first spin, interrupts already off:
 * SYNC-01) and wait in line; test-and-set retries the lock. A test-and-set
 * waiter that sees the tests switch to tickets draws one too - newcomers
 * queue, and the lock would only be free between two of them, so it
 * could wait for ever. */
static inline bool spin_turn(struct spinlock *lock, uint32_t *ticket)
{
    if (*ticket != SPIN_NO_TICKET)
        return __atomic_load_n(&lock->owner, __ATOMIC_ACQUIRE) == (uint16_t)*ticket;
    if (__builtin_expect(__atomic_load_n(&spin_tickets, __ATOMIC_RELAXED), 1)) {
        uint32_t old = __atomic_fetch_add(&lock->word, SPIN_TICKET_ONE, __ATOMIC_ACQUIRE);
        if (spin_word_free(old))
            return true;
        *ticket = old >> 16;
        return false;
    }
    return spin_try_take(lock);
}

#ifndef KOVALEN_RELEASE
void (*spin_test_window_hook)(struct spinlock *lock);
#endif

void spin_lock_contended(struct spinlock *lock)
{
#ifndef KOVALEN_RELEASE
    void (*hook)(struct spinlock *) = __atomic_load_n(&spin_test_window_hook, __ATOMIC_ACQUIRE);
    if (__builtin_expect(hook != NULL, 0))
        hook(lock);
#endif
    /* Wait with interrupts off (spinlock.h, A WAITER IS NOT INTERRUPTED):
     * a ticket in line must not be held by an interrupt handler that
     * itself waits for a lock whose holder waits behind that ticket. The
     * ticket is drawn only now, inside, by spin_turn (raw_spin_lock,
     * SYNC-01). Put back as they were once the lock is ours. */
    uint64_t irq = irq_save();
    spin_wait_turn(lock, SPIN_NO_TICKET);
    irq_restore(irq);
}

static void spin_wait_turn(struct spinlock *lock, uint32_t ticket)
{
    uint64_t spins = 0;
    uint64_t started = 0;
    /* Counted always, timed one in SYNC_TIME_EVERY (sync/sync_stats.h). */
    bool timed = this_cpu_read_u64(sync.spin_contended) % SYNC_TIME_EVERY == 0;
    this_cpu_add_u64(sync.spin_contended, 1);
    uint64_t tsc_start = timed ? tsc_read_raw() : 0;
    /* For the longest-wait record (K527): who held it when we began, and
     * where they took it. An untimed wait is timed from its
     * LONG_FROM_SPINS-th spin, so every wait longer than that is a
     * candidate, not one in SYNC_TIME_EVERY; it is then a little short. */
    uint32_t holder = __atomic_load_n(&lock->holder, __ATOMIC_RELAXED);
    const void *taken_at = __atomic_load_n(&lock->taken_at, __ATOMIC_RELAXED);
    uint64_t long_from = 0;
    /* Wait for our turn, reading only (spinlock.h, A TICKET LOCK), or
     * for the lock to be free (test-and-set: the read comes first). */
    {
        while (!spin_turn(lock, &ticket)) {
            cpu_relax();
            smp_service_requests();         /* see "SEVERAL CPUS" in spinlock.h */
            spins++;
            if (spins == LONG_FROM_SPINS && !timed)
                long_from = tsc_read_raw();
            if ((spins & (CHECK_EVERY - 1)) != 0)
                continue;
            uint64_t now = timer_uptime_ms();
            if (started == 0)
                started = now + 1;          /* + 1: 0 means "not started" */
            uint64_t waited = now + 1 - started;
            if (!smp_active()) {
                if (spins > SINGLE_CPU_SPIN_LIMIT)
                    spinlock_stuck(lock, waited, spins, SPIN_STUCK_SINGLE_CPU);
                continue;
            }
            if (__atomic_load_n(&lock->holder, __ATOMIC_RELAXED) == this_cpu_index() + 1)
                spinlock_stuck(lock, waited, spins, SPIN_STUCK_SAME_CPU);
            uint32_t limit_s = __atomic_load_n(&timeout_s, __ATOMIC_RELAXED);
            if (waited > (uint64_t)limit_s * 1000)
                spinlock_stuck(lock, waited, spins, SPIN_STUCK_TIME);
            if (spins > multi_cpu_spin_limit(limit_s))
                spinlock_stuck(lock, waited, spins, SPIN_STUCK_SPINS);
        }
    }
    if (!timed && long_from == 0)
        return;                             /* short and untimed: done */
    uint64_t waited_tsc = tsc_read_raw() - (timed ? tsc_start : long_from);
    if (timed) {
        this_cpu_add_u64(sync.spin_timed, 1);
        this_cpu_add_u64(sync.spin_wait_tsc, waited_tsc);
        this_cpu_max_u64(sync.spin_wait_tsc_max, waited_tsc);
    }
    sync_note_spin_wait(lock->name, waited_tsc, __builtin_return_address(0), holder, taken_at);
}

/* ------------------------------------------------------------- the mode -- */

bool spinlock_mode_parse(const char *value, bool *tickets)
{
    if (value != NULL && strcmp(value, "ticket") == 0) {
        *tickets = true;
        return true;
    }
    if (value != NULL && strcmp(value, "tas") == 0) {
        *tickets = false;
        return true;
    }
    return false;
}

bool spinlock_mode_configure(const char *value)
{
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    bool hypervisor = (c & (1u << 31)) != 0;
    bool tickets = !hypervisor;
    const char *why = hypervisor ? "a hypervisor runs us: test-and-set"
                                 : "real hardware: tickets, first come first served";
    bool chosen;
    if (value != NULL && spinlock_mode_parse(value, &chosen)) {
        tickets = chosen;
        why = chosen ? "spinlock=ticket" : "spinlock=tas";
    } else if (value != NULL) {
        klog_warn("Spinlocks: \"spinlock=%s\" refused (ticket or tas); choosing by the "
                  "processor", value);
    }
    __atomic_store_n(&spin_tickets, tickets, __ATOMIC_RELAXED);
    klog_info("Spinlocks: %s", why);
    return tickets;
}

bool spinlock_set_tickets_for_tests(bool tickets)
{
    return __atomic_exchange_n(&spin_tickets, tickets, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------ the option -- */

bool spinlock_timeout_parse(const char *text, uint32_t *seconds)
{
    if (text == NULL || *text == '\0')
        return false;
    uint32_t n = 0;
    for (const char *c = text; *c != '\0'; c++) {
        if (*c < '0' || *c > '9')
            return false;               /* "5s", "-1", "0x10", " 5": refused */
        n = n * 10 + (uint32_t)(*c - '0');
        if (n > SPINLOCK_TIMEOUT_MAX_S)
            return false;               /* stops long before it could overflow */
    }
    if (n < SPINLOCK_TIMEOUT_MIN_S)
        return false;
    *seconds = n;
    return true;
}

uint32_t spinlock_watchdog_configure(const char *value)
{
    uint32_t seconds = SPINLOCK_TIMEOUT_DEFAULT_S;
    if (value != NULL && !spinlock_timeout_parse(value, &seconds)) {
        klog_warn("Spinlocks: \"spinlock_timeout=%s\" refused (whole seconds, %u to %u); "
                  "keeping %u s", value, SPINLOCK_TIMEOUT_MIN_S, SPINLOCK_TIMEOUT_MAX_S,
                  SPINLOCK_TIMEOUT_DEFAULT_S);
        seconds = SPINLOCK_TIMEOUT_DEFAULT_S;
    } else if (value != NULL) {
        klog_info("Spinlocks: a wait of over %u s on several CPUs is reported as a deadlock "
                  "(spinlock_timeout=%s)", seconds, value);
    }
    __atomic_store_n(&timeout_s, seconds, __ATOMIC_RELAXED);
    return seconds;
}

uint32_t spinlock_timeout_seconds(void)
{
    return __atomic_load_n(&timeout_s, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------ the report -- */

size_t spinlock_stuck_describe(char *out, size_t size, const char *name, uint32_t holder,
                               uint32_t this_cpu, uint64_t waited_ms, uint64_t spins,
                               enum spin_stuck_why why, uint32_t limit_s)
{
    if (name == NULL)
        name = "(unnamed)";
    char who[64];
    if (holder == 0)
        ksnprintf(who, sizeof who, "holder not recorded (changing hands)");
    else if (holder - 1 == this_cpu)
        ksnprintf(who, sizeof who, "held by this very CPU %u", this_cpu);
    else
        ksnprintf(who, sizeof who, "held by CPU %u", holder - 1);

    /*
     * Most common causes:
     *  - the same code took the lock twice ("recursive locking")
     *  - someone returned without unlocking (an early `return` or error path)
     *  - an interrupt handler uses a lock taken WITHOUT spin_lock_irqsave()
     *  - two CPUs take two locks in opposite orders ("ABBA")
     */
    /* "deadlock" only where it is certain: one CPU, or the holder is the
     * waiting CPU. With several CPUs the watchdog only knows the wait went
     * on too long, so it says "likely" (the outside review of src/sync). */
    size_t n;
    switch (why) {
    case SPIN_STUCK_SINGLE_CPU:
        n = ksnprintf(out, size,
                      "deadlock: spinlock '%s' is taken and only one CPU runs, so its holder "
                      "can't go on (taken twice, or interrupted while holding it?); %s; "
                      "waited %lu ms, %lu spins", name, who, waited_ms, spins);
        break;
    case SPIN_STUCK_SAME_CPU:
        n = ksnprintf(out, size,
                      "deadlock: spinlock '%s' %s, which now waits for it (taken twice, or "
                      "interrupted while holding it?); waited %lu ms, %lu spins",
                      name, who, waited_ms, spins);
        break;
    case SPIN_STUCK_SPINS:
        n = ksnprintf(out, size,
                      "likely deadlock: spinlock '%s' %s; %lu spins while the clock showed only "
                      "%lu ms (is the timer stuck?); spinlock_timeout=%u s",
                      name, who, spins, waited_ms, limit_s);
        break;
    case SPIN_STUCK_TIME:
    default:
        n = ksnprintf(out, size,
                      "likely deadlock: spinlock '%s' %s for over spinlock_timeout=%u s, "
                      "with several CPUs (a holder this slow is a bug too); waited %lu ms, "
                      "%lu spins",
                      name, who, limit_s, waited_ms, spins);
        break;
    }
    return n < size ? n : (size > 0 ? size - 1 : 0);  /* what was kept */
}

void spinlock_stuck(struct spinlock *lock, uint64_t waited_ms, uint64_t spins,
                    enum spin_stuck_why why)
{
    char text[320];
    spinlock_stuck_describe(text, sizeof text, lock->name,
                            __atomic_load_n(&lock->holder, __ATOMIC_RELAXED),
                            this_cpu_index(), waited_ms, spins, why, spinlock_timeout_seconds());
    panic("%s", text);
}
