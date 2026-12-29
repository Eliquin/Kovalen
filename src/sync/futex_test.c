/*
 * futex_test.c - kernel tests of sync/futex.c's own paths (K865). The
 * futex calls programs make (wait, wake, requeue, shared memory) are
 * tested through user programs (proc/thread_test.c, proc/memory_test.c,
 * sync/sync_stress_test.c); here, what only the kernel can see: a wake
 * with nobody asleep returns without the bucket's lock (futex.c, AN EMPTY
 * WAKE).
 */
#include <stdint.h>
#include "sync/futex.h"
#include "sched/thread.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

/* A kernel thread has no process: the words are private ones of this
 * "address space" (any distinct pointer; an empty wake reads no word). */
static uint8_t empty_space_tag;
#define EMPTY_WORD 0x0000100000001000ull

static volatile int empty_woken = -1;
static volatile bool empty_go;              /* set once the lock is held */

static int wake_empty(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&empty_go, __ATOMIC_ACQUIRE))
        thread_yield();
    __atomic_store_n(&empty_woken,
                     futex_wake((struct address_space *)&empty_space_tag, EMPTY_WORD, 1),
                     __ATOMIC_RELEASE);
    return 0;
}

/*
 * The test holds the futex's bucket lock; a wake of that futex with
 * nobody asleep, on another CPU, must finish meanwhile (before K865 it
 * waited for the lock: every unlock of a program paid the lock and the
 * walk, even with nobody to wake).
 */
KTEST(a_wake_with_nobody_asleep_takes_no_bucket_lock)
{
    if (!smp_active() || cpu_count() < 2) {
        kprintf("  (one CPU: the waker can't run while the lock is held; checked on 4)\n");
        return;
    }
    empty_woken = -1;
    empty_go = false;
    struct thread *t = thread_create("empty wake", wake_empty, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    futex_hold_bucket_for_tests((struct address_space *)&empty_space_tag, EMPTY_WORD, true);
    __atomic_store_n(&empty_go, true, __ATOMIC_RELEASE);
    /* Interrupts are off here: the clock counter, not the ticks. */
    uint64_t give_up = timer_uptime_ns() + 2000000000ull;
    while (__atomic_load_n(&empty_woken, __ATOMIC_ACQUIRE) == -1 &&
           timer_uptime_ns() < give_up)
        cpu_relax();
    int during = __atomic_load_n(&empty_woken, __ATOMIC_ACQUIRE);
    futex_hold_bucket_for_tests((struct address_space *)&empty_space_tag, EMPTY_WORD, false);
    thread_join(t);
    KCHECK_EQ(during, 0);               /* finished, waking nobody, lock held */
    KCHECK_EQ(empty_woken, 0);
}
