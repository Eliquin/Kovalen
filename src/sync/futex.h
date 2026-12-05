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

struct address_space;

/* If the 32-bit word at user address `address` (in the CALLER's address
 * space `space`) equals `expected`, sleep until futex_wake on it or the
 * deadline (timer ticks; WAIT_FOREVER). Interruptible (a kill).
 * 0, -EAGAIN (the word differed), -ETIMEDOUT, -EINTR, -EFAULT, -EINVAL. */
int futex_wait(struct address_space *space, uintptr_t address, uint32_t expected,
               uint64_t deadline);

/* Wake up to `count` threads sleeping on that futex. Returns how
 * many were woken, or -EINVAL (misaligned or not a user address). */
int futex_wake(struct address_space *space, uintptr_t address, uint32_t count);

/* Threads sleeping in futex_wait right now, system-wide (tests). */
uint32_t futex_waiters(void);

#endif
