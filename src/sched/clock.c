/*
 * clock.c - SYS_CLOCK: clocks in nanoseconds, CPU-time clocks and precise
 * sleeps. abi/clock.h describes the operations as programs see them.
 *
 * WHERE EACH CLOCK COMES FROM
 *   MONOTONIC     timer_uptime_ns() (drivers/timer.c): a counter read in
 *                 nanoseconds, the same on every CPU, never backwards.
 *   THREAD_CPU    thread_cpu_time_ns() (sched.c, "CPU TIME"): charged
 *                 from the monotonic clock at every thread switch.
 *   PROCESS_CPU   process_cpu_time_ns() (proc/process.c): the threads'
 *                 sum, the ended ones included.
 *   REALTIME      the real-time clock chip knows whole seconds only
 *                 (time_now(), drivers/rtc.c, which also re-reads it every
 *                 10 s). We keep an OFFSET to the monotonic clock and
 *                 return monotonic + offset, but never outside the second
 *                 time_now() says it is: a reading below that second
 *                 raises the offset to its start, one above it lowers the
 *                 offset to its end. The first reading starts at the
 *                 beginning of its second; after the first change of
 *                 second the offset follows time_now()'s boundaries, so
 *                 REALTIME and SYS_TIME always agree on the second.
 *
 * SLEEPING
 * A sleep is a wait on no queue with a nanosecond deadline
 * (wait_queue_wait_interruptible_ns): the CPU's one-shot timer wakes the
 * thread at the deadline (drivers/timer.c, PRECISE EVENTS). An absolute
 * REALTIME moment is turned into a monotonic deadline once, at the start.
 */
#include <stdint.h>
#include <stdbool.h>
#include "sched/clock.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "abi/clock.h"
#include "lib/time.h"
#include "lib/errno.h"

static struct spinlock realtime_lock = SPINLOCK_INIT("realtime");
static bool realtime_anchored;          /* under realtime_lock */
static int64_t realtime_offset_ns;      /* realtime = monotonic + offset */

bool clock_realtime_ns(uint64_t *now)
{
    int64_t seconds;
    if (!time_now(&seconds) || seconds < 0)
        return false;
    uint64_t flags = spin_lock_irqsave(&realtime_lock);
    int64_t monotonic = (int64_t)timer_uptime_ns();
    int64_t low = seconds * (int64_t)CLOCK_NS_PER_SECOND;
    int64_t high = low + (int64_t)CLOCK_NS_PER_SECOND - 1;
    if (!realtime_anchored) {
        realtime_offset_ns = low - monotonic;
        realtime_anchored = true;
    }
    int64_t t = monotonic + realtime_offset_ns;
    if (t < low) {
        realtime_offset_ns += low - t;
        t = low;
    } else if (t > high) {
        realtime_offset_ns -= t - high;
        t = high;
    }
    spin_unlock_irqrestore(&realtime_lock, flags);
    *now = (uint64_t)t;
    return true;
}

int clock_read(uint64_t id, uint64_t *now)
{
    switch (id) {
    case CLOCK_ID_REALTIME:
        return clock_realtime_ns(now) ? 0 : -EIO;
    case CLOCK_ID_MONOTONIC:
        *now = timer_uptime_ns();
        return 0;
    case CLOCK_ID_PROCESS_CPU: {
        struct process *p = process_current();
        if (p == NULL)
            return -EINVAL;
        *now = process_cpu_time_ns(p);
        return 0;
    }
    case CLOCK_ID_THREAD_CPU:
        *now = thread_cpu_time_ns(thread_current());
        return 0;
    default:
        return -EINVAL;
    }
}

int clock_sleep(uint64_t id, uint64_t flags, uint64_t ns, uint64_t *remaining)
{
    if (id != CLOCK_ID_REALTIME && id != CLOCK_ID_MONOTONIC)
        return -EINVAL;
    if (flags & ~(uint64_t)CLOCK_SLEEP_ABSOLUTE)
        return -EINVAL;
    sched_assert_may_block();

    bool absolute = (flags & CLOCK_SLEEP_ABSOLUTE) != 0;
    uint64_t deadline;
    if (!absolute) {
        deadline = timer_deadline_ns(ns);
    } else if (id == CLOCK_ID_MONOTONIC) {
        deadline = ns >= UINT64_MAX - 1 ? UINT64_MAX - 1 : ns;
    } else {
        uint64_t real_now;
        if (!clock_realtime_ns(&real_now))
            return -EIO;
        deadline = ns <= real_now ? timer_uptime_ns() : timer_deadline_ns(ns - real_now);
    }

    uint64_t irq_flags = irq_save();
    int result;
    do {
        result = wait_queue_wait_interruptible_ns(NULL, NULL, deadline);
    } while (result == 0);          /* nobody wakes it early: a safety net */
    irq_restore(irq_flags);
    if (result != -EINTR)
        return 0;
    if (!absolute && remaining != NULL) {
        uint64_t now = timer_uptime_ns();
        *remaining = deadline > now ? deadline - now : 0;
    }
    return -EINTR;
}

/* Is the program's 8-byte word at `address` writable? Checked before a
 * sleep, so a bad `remaining` is refused at once rather than after it.
 * Reads the word and writes the same value back. */
static int check_writable_u64(uint64_t address)
{
    uint64_t value;
    if (!user_range_ok(address, sizeof value))
        return -EFAULT;
    if (copy_from_user(&value, (const void *)address, sizeof value) < 0)
        return -EFAULT;
    return copy_to_user((void *)address, &value, sizeof value);
}

int64_t sys_clock(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    switch (op) {
    case CLOCK_OP_GET:
    case CLOCK_OP_RESOLUTION: {
        if (a >= CLOCK_ID_COUNT)
            return -EINVAL;
        if (!user_range_ok(b, sizeof(uint64_t)))
            return -EFAULT;
        uint64_t value;
        if (op == CLOCK_OP_RESOLUTION) {
            value = timer_resolution_ns();
        } else {
            int err = clock_read(a, &value);
            if (err < 0)
                return err;
        }
        return copy_to_user((void *)b, &value, sizeof value);
    }
    case CLOCK_OP_SLEEP: {
        if (a != CLOCK_ID_REALTIME && a != CLOCK_ID_MONOTONIC)
            return -EINVAL;
        if (b & ~(uint64_t)CLOCK_SLEEP_ABSOLUTE)
            return -EINVAL;
        if (d != 0) {
            int err = check_writable_u64(d);
            if (err < 0)
                return err;
        }
        uint64_t left = 0;
        int result = clock_sleep(a, b, c, &left);
        if (result == -EINTR && d != 0 && !(b & CLOCK_SLEEP_ABSOLUTE) &&
            copy_to_user((void *)d, &left, sizeof left) < 0)
            return -EFAULT;
        return result;
    }
    default:
        return -EINVAL;
    }
}
