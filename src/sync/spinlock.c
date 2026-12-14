/*
 * spinlock.c - waiting for a busy lock, and what happens when it's stuck.
 * (The fast path is in spinlock.h, as inline code.)
 */
#include "sync/spinlock.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "lib/panic.h"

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
 * SEVERAL CPUS: the holder runs elsewhere and makes progress. No lock in
 * Kovalen is held for more than milliseconds, so 5 SECONDS of real time
 * (the timer's ticks) is a safe verdict. If the timer itself is stuck
 * (its CPU waits with interrupts off), a generous iteration limit -
 * minutes on a fast CPU - still ends the wait with a report.
 */
#define SINGLE_CPU_SPIN_LIMIT (1ull << 24)
#define MULTI_CPU_SPIN_LIMIT  (1ull << 34)
#define MULTI_CPU_TIME_LIMIT_MS 5000
#define CHECK_EVERY           (1u << 12)    /* look at the clock this often */
_Static_assert((CHECK_EVERY & (CHECK_EVERY - 1)) == 0,
               "CHECK_EVERY must be a power of two (spins & (CHECK_EVERY - 1))");

void spin_lock_contended(struct spinlock *lock)
{
    uint64_t spins = 0;
    uint64_t started = 0;
    do {
        /* Spin on a plain read until it LOOKS free, then retry the
         * exchange. Cheaper for the caches than exchanging in a loop. */
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED)) {
            cpu_relax();
            smp_service_requests();         /* see "SEVERAL CPUS" in spinlock.h */
            spins++;
            if ((spins & (CHECK_EVERY - 1)) != 0)
                continue;
            if (!smp_active()) {
                if (spins > SINGLE_CPU_SPIN_LIMIT)
                    spinlock_deadlock(lock);
                continue;
            }
            uint64_t now = timer_uptime_ms();
            if (started == 0)
                started = now + 1;          /* + 1: 0 means "not started" */
            else if (now + 1 - started > MULTI_CPU_TIME_LIMIT_MS || spins > MULTI_CPU_SPIN_LIMIT)
                spinlock_deadlock(lock);
        }
    } while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE) != 0);
}

void spinlock_deadlock(struct spinlock *lock)
{
    /*
     * Most common causes:
     *  - the same code took the lock twice ("recursive locking")
     *  - someone returned without unlocking (an early `return` or error path)
     *  - an interrupt handler uses a lock taken WITHOUT spin_lock_irqsave()
     *  - two CPUs take two locks in opposite orders ("ABBA")
     */
    uint32_t holder = __atomic_load_n(&lock->holder, __ATOMIC_RELAXED);
    if (holder == 0)
        panic("deadlock: spinlock '%s' has been held for too long",
              lock->name ? lock->name : "(unnamed)");
    panic("deadlock: spinlock '%s' has been held for too long by CPU %u%s",
          lock->name ? lock->name : "(unnamed)", holder - 1,
          holder - 1 == this_cpu_index() ? " - this very CPU (taken twice?)" : "");
}
