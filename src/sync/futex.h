/*
 * futex.h - sleeping on a word of a program's memory (SYS_FUTEX; the
 * operations are explained in abi/thread.h).
 *
 * The user library builds its mutexes, condition variables and "once"
 * on this. A futex in a program's private memory is named by (address
 * space, user address): two threads of one program waiting on the same
 * variable meet here; another program's variable at the same address is
 * a different futex. A futex in SHARED memory (a shared memory object, a
 * shared file mapping) is named by (that object, the offset in it), so
 * programs sharing it wake each other wherever each mapped it (K42).
 */
#ifndef SYNC_FUTEX_H
#define SYNC_FUTEX_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* A sleeper's (or a wake's) bitset meaning "any" (FUTEX_WAIT, FUTEX_WAKE). */
#define FUTEX_BITSET_ALL 0xffffffffu

struct address_space;

/* If the 32-bit word at user address `address` (in the CALLER's address
 * space `space`) equals `expected`, sleep until futex_wake on it or the
 * deadline (timer ticks; WAIT_FOREVER). Interruptible (a kill).
 * 0, -EAGAIN (the word differed), -ETIMEDOUT, -EINTR, -EFAULT, -EINVAL. */
int futex_wait(struct address_space *space, uintptr_t address, uint32_t expected,
               uint64_t deadline);

/* The same with a deadline in nanoseconds of timer_uptime_ns
 * (WAIT_FOREVER: none) and a bitset `mask` (not 0: -EINVAL): only a wake
 * whose mask shares a bit with it wakes this sleeper. */
int futex_wait_ns(struct address_space *space, uintptr_t address, uint32_t expected,
                  uint32_t mask, uint64_t deadline_ns);

/* Wake up to `count` sleepers whose bitset shares a bit with `mask`. */
int futex_wake_mask(struct address_space *space, uintptr_t address, uint32_t count,
                    uint32_t mask);

/* Wake up to `wake` sleepers on `from`, then move up to `requeue` more to
 * `to` without waking them (they wake from a futex_wake on `to`). With
 * `compare`, first check that the word at `from` is `expected`
 * (-EAGAIN otherwise; nothing done). Returns woken + moved. For futexes
 * in shared memory the moved ones are woken instead (futex.c). */
int futex_requeue(struct address_space *space, uintptr_t from, uint32_t wake,
                  uint32_t requeue, uintptr_t to, bool compare, uint32_t expected);

/* Wake up to `count` threads sleeping on that futex. Returns how
 * many were woken, or -EINVAL (misaligned or not a user address). */
int futex_wake(struct address_space *space, uintptr_t address, uint32_t count);

/*
 * A futex's NAME, kept to wake its sleepers later even if the word's
 * memory is gone by then (K464: a thread's clear-ID word in shared memory
 * unmapped before the thread ends). For a word in shared memory the name
 * is the object and the offset; `shared` false: private memory (or
 * nothing mapped), whose futex is named by the address alone.
 *
 * The name holds NO reference: the object's pointer is only compared,
 * never followed. While a sleeper waits on the futex its own key holds
 * the object, so the name is exact whenever there is someone to wake. If
 * every user let go and the object was freed, another object can come to
 * live at the same address - but it has another SERIAL (each shared
 * memory object and file cache gets one when it is made, never reused),
 * and the serial is part of the name and of every sleeper's key, so the
 * wake can't reach a stranger's sleeper (K868; it could, once, before).
 */
struct futex_name {
    const void *object;
    uint64_t    offset;
    uint64_t    serial;
    bool        shared;
};
/* A new serial for a shared object (shm.c, page_cache.c): never 0. */
uint64_t futex_object_serial(void);
/* The name of the futex at `address` in `space` now. Only for the
 * calling program's own space (a shared word is known only there);
 * otherwise, or for private memory, shared is false. -EINVAL as
 * futex_wake. Takes the program's memory lock: not under a spinlock. */
int futex_name_of(struct address_space *space, uintptr_t address, struct futex_name *out);
/* Wake up to `count` sleepers on the shared futex `name` names (0 for a
 * private one: use futex_wake). How many were woken. */
int futex_wake_name(const struct futex_name *name, uint32_t count);

/* For the tests (K458): the exact collision rule of futex.c on a private
 * bucket. `ops`: k > 0 a waiter on futex k joins, k < 0 the oldest waiter
 * on futex -k leaves. Returns the collisions counted (a waiter joining
 * beside another futex's waiter), -1 for a wrong sequence (a leave with
 * no such waiter, 0, more than 16 joins), -2 if the bucket's bookkeeping
 * ever disagrees with a walk of it. */
int futex_collision_model(const int *ops, size_t n);

/* For the tests (K865): take (hold) or let go of (!hold) the bucket lock
 * of the private futex (space, address), interrupts off while held - to
 * show that a wake with nobody asleep doesn't wait for it. Balanced
 * calls, one held at a time. */
void futex_hold_bucket_for_tests(struct address_space *space, uintptr_t address, bool hold);

/* Threads sleeping in futex_wait right now, system-wide (tests). */
uint32_t futex_waiters(void);

#endif
