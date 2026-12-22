/*
 * syscall_wait.c - waiting for the first of several handles, and asking
 * for the power to be switched off.
 *
 * SYS_HANDLE_WAIT
 * The program passes an array of struct handle_wait (abi/syscall.h). We
 * ask each object "what is true now?" through its poll operation
 * (proc/object.h). If anything the program cares about is true, we
 * return at once; otherwise we sleep until one of THESE objects changes
 * (sched/poll.h explains the generation counter and interest mask that
 * make this safe) and ask again.
 *
 * The array is copied into the kernel once and back once: the program
 * can't change it under our feet, and a bad pointer is just -EFAULT.
 *
 * With a struct handle_wait_signals (K239, K245) the wait also sets the
 * thread's signal mask for its length, atomically with it (ppoll), and
 * ends when a watched signal is pending even though it is blocked (what
 * a signalfd in a poll needs): proc/signal.c does both under the signal
 * lock, before the first look.
 */
#include "proc/syscall_wait.h"
#include "proc/process.h"
#include "proc/object.h"
#include "proc/uaccess.h"
#include "proc/signal.h"
#include "abi/syscall.h"
#include "sched/poll.h"
#include "drivers/timer.h"
#include "shell/power.h"
#include "mm/kheap.h"
#include "lib/errno.h"

/* Ask every entry's object; fill in `ready`. Returns how many entries
 * have something to report, and in *mask the poll interest bits of all
 * the objects (recomputed on every look: a handle may have been closed
 * and its number reused for another object meanwhile). */
static size_t check_all(struct handle_table *handles, struct handle_wait *items, size_t count,
                        uint64_t *mask)
{
    size_t ready_count = 0;
    *mask = 0;
    for (size_t i = 0; i < count; i++) {
        struct kobject *object;
        uint32_t rights;
        uint32_t ready;
        if (handle_get(handles, items[i].handle, KOBJECT_ANY, 0, &object, &rights) < 0) {
            ready = HANDLE_INVALID;
        } else {
            ready = object->ops->poll != NULL ? object->ops->poll(object, rights) : 0;
            *mask |= poll_mask(object->ops->poll_key != NULL ? object->ops->poll_key(object)
                                                             : object);
            /* Readable only if asked; hang-ups always (see abi/syscall.h). */
            ready &= items[i].wanted | HANDLE_HUNG_UP;
            kobject_put(object);
        }
        items[i].ready = ready;
        if (ready != 0)
            ready_count++;
    }
    return ready_count;
}

WAIT_SYSCALL(sys_handle_wait)
{
    (void)a5;
    size_t count = (size_t)a2;
    uint64_t timeout_ms = a3;
    /* Signals for the wait (K239, K245: abi/syscall.h). */
    struct handle_wait_signals sigs;
    bool with_signals = a4 != 0;
    if (with_signals) {
        if (copy_from_user(&sigs, (const void *)a4, sizeof sigs) < 0)
            return -EFAULT;
        if (sigs.reserved != 0 || (sigs.flags & ~HANDLE_WAIT_SET_MASK) != 0)
            return -EINVAL;
        if (!user_range_ok(a4, sizeof sigs))
            return -EFAULT;             /* (written back at the end) */
    }
    if ((count == 0 && !with_signals) || count > HANDLE_WAIT_MAX)
        return -EINVAL;

    /* The usual case - an event loop waiting on a few handles - uses the
     * stack; only long lists (up to 2 KiB: too much for the stack) are
     * allocated. This call runs in every iteration of every event loop. */
    size_t bytes = count * sizeof(struct handle_wait);
    struct handle_wait few[16];
    struct handle_wait *items = count <= 16 ? few : kmalloc(bytes);
    if (items == NULL)
        return -ENOMEM;
    if (count > 0 && copy_from_user(items, (const void *)a1, bytes) < 0) {
        if (items != few)
            kfree(items);
        return -EFAULT;
    }
    for (size_t i = 0; i < count; i++) {
        if (items[i].reserved != 0 || (items[i].wanted & ~(HANDLE_READABLE | HANDLE_WRITABLE)) != 0) {
            if (items != few)
                kfree(items);
            return -EINVAL;
        }
    }

    uint64_t deadline = timeout_ms == TIMEOUT_FOREVER ? WAIT_FOREVER
                      : timer_deadline_ms(timeout_ms);
    struct handle_table *handles = &process_current()->handles;
    /* The mask and the watch are in place before the first look: a
     * watched signal sent from now on sets the thread's signal flag,
     * which ends poll_wait's sleep (or keeps it from starting). */
    uint64_t watch = with_signals ? sigs.watch : 0;
    if (with_signals)
        signal_handle_wait_begin((sigs.flags & HANDLE_WAIT_SET_MASK) != 0, sigs.mask, watch);
    int64_t result;
    uint64_t watched = 0;
    for (;;) {
        uint64_t seen = poll_generation();          /* BEFORE looking */
        uint64_t mask;
        size_t ready = check_all(handles, items, count, &mask);
        if (watch != 0)
            watched = signal_handle_wait_watched(watch);
        if (ready > 0 || watched != 0 || timeout_ms == 0) {
            result = (int64_t)ready;
            break;
        }
        int waited = poll_wait(seen, mask, deadline);
        if (waited == -EINTR) {
            /* A watched signal came (one last look), or one to deliver,
             * or the thread is being ended. */
            ready = check_all(handles, items, count, &mask);
            if (watch != 0)
                watched = signal_handle_wait_watched(watch);
            result = watched != 0 ? (int64_t)ready : -EINTR;
            break;
        }
        if (waited == -ETIMEDOUT) {
            /* One last look: something may have changed with the timeout. */
            result = (int64_t)check_all(handles, items, count, &mask);
            if (watch != 0)
                watched = signal_handle_wait_watched(watch);
            break;
        }
    }
    if (with_signals)
        signal_handle_wait_end(result == -EINTR);

    if (result >= 0 && count > 0 && copy_to_user((void *)a1, items, bytes) < 0)
        result = -EFAULT;
    if (result >= 0 && with_signals) {
        sigs.pending = watched;
        if (copy_to_user((void *)a4, &sigs, sizeof sigs) < 0)
            result = -EFAULT;
    }
    if (items != few)
        kfree(items);
    return result;
}

WAIT_SYSCALL(sys_power)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (a1 != POWER_OFF && a1 != POWER_RESTART)
        return -EINVAL;
    /* While process 1 runs, only it switches off (INIT_POWER; programs
     * ask it on the "init" port, abi/init.h): the services must stop in
     * order. Without one, only the program the user is looking at - a
     * background program must not be able to switch the computer off. */
    struct process *init = process_init_get();
    if (init != NULL) {
        process_put(init);
        return -EPERM;
    }
    if (!process_in_foreground(process_current()))
        return -EPERM;
    return power_request((unsigned)a1);
}
