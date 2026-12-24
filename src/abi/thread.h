/*
 * abi/thread.h - threads, futexes and scheduling priorities, as programs
 * see them: the operations of SYS_THREAD (71), SYS_FUTEX (72) and
 * SYS_SCHED (74). Shared by the kernel and the user library, so both
 * agree on every number.
 *
 * THREADS (SYS_THREAD)
 * A program starts with one thread and may add more. All the threads of
 * a program share everything the program owns - its memory, its handles,
 * its working directory - and each has only its own registers, its own
 * stack and its own thread-local storage (TLS: see THREAD_SET_TLS).
 *
 *   THREAD_CREATE (entry, argument, stack_top, tls) -> a handle
 *       Start a thread at `entry(argument)` with its stack pointer at
 *       `stack_top` (memory the program allocated, 16-byte aligned: the
 *       kernel writes a zero return address just below it, as if entry
 *       had been called, so returning from entry crashes) and
 *       its FS base at `tls` (0 = none). The handle (kernel object type
 *       8) is for THREAD_JOIN, THREAD_DETACH or SYS_HANDLE_WAIT (readable
 *       once the thread has ended). -EINVAL: entry, stack_top or tls is
 *       not a user address (or stack_top not 16-byte aligned).
 *       -EAGAIN: the program, or the whole system, has as many threads as
 *       it may (PROCESS_MAX_THREADS, THREADS_MAX_TOTAL in the kernel).
 *       -EFAULT: the stack is not writable. -EMFILE: no free handle
 *       (no thread was started). -ESRCH: the program is ending.
 *   THREAD_EXIT (code, unmap) -> does not return
 *       End the calling thread. If `unmap` is not 0 it is first unmapped
 *       as SYS_MEMORY_UNMAP would - the thread's own stack, which the
 *       thread cannot free while it still runs on it. An error from that
 *       unmap is returned and the thread goes on. If it is the program's
 *       last thread, the program exits with `code`.
 *   THREAD_JOIN (handle, int *code, timeout_ms) -> 0
 *       Wait until the thread has ended, store its exit code in *code
 *       (if not NULL), and close the handle. -ETIMEDOUT (handle still
 *       open), -EINTR (the program is being ended), -EBADF, -EFAULT,
 *       -EINVAL (the handle is the calling thread itself).
 *   THREAD_DETACH (handle) -> 0
 *       Close the handle without waiting: nobody wants the exit code.
 *   THREAD_SELF () -> the calling thread's id (> 0, unique system-wide)
 *   THREAD_SET_TLS (address) -> 0
 *       Set the calling thread's FS base: `%fs:0` then reads `address`.
 *       The user library points it at the thread's TLS block (variables
 *       declared `__thread`). -EINVAL: not a user address.
 *   THREAD_CREATE_EX (const struct thread_create *request) -> the new
 *       thread's id
 *       THREAD_CREATE without a handle - nobody joins it through the
 *       kernel; a C library waits for it on a futex instead - plus:
 *         set_id:   if not 0, the new thread's id is written to this
 *                   32-bit word before the call returns (and before the
 *                   thread runs);
 *         clear_id: if not 0, when the thread ends (THREAD_EXIT,
 *                   THREAD_EXIT_RANGE) the kernel writes 0 to this 32-bit
 *                   word and wakes one futex sleeper on it - after the
 *                   thread has stopped using its stack, so a waiter may
 *                   free the stack once the word is 0. (Not when the
 *                   whole program ends: nobody is left to wait.)
 *                   If the word can't be written then (unmapped, or
 *                   made read-only, before the thread ended) it is left
 *                   as it was, but one sleeper on that address is still
 *                   woken, so a joiner never waits for good: it finds
 *                   the word not 0 and must not take that to mean the
 *                   thread still runs. The kernel log says so, once per
 *                   program, with the program and the address (G4b). A
 *                   sleeper on a word in SHARED memory that was unmapped
 *                   is reached too (K464): the kernel remembers which
 *                   object the word was in when the clear_id was set, and
 *                   wakes that object's futex as well (see below for how
 *                   futexes in shared memory are named).
 *       This is what musl's pthread_create needs (Linux's clone with
 *       CLONE_PARENT_SETTID and CLONE_CHILD_CLEARTID). The same errors as
 *       THREAD_CREATE, -EFAULT for an unwritable set_id, -EINVAL for a
 *       misaligned set_id or clear_id or flags not 0.
 *   THREAD_SET_CLEAR_ID (address) -> the calling thread's id
 *       Set (or, with 0, remove) the calling thread's clear_id (above).
 *       Linux's set_tid_address. -EINVAL: misaligned or not a user address.
 *   THREAD_EXIT_RANGE (code, address, length) -> does not return
 *       THREAD_EXIT, first unmapping [address, address + length) as
 *       MEMORY_UNMAP would (abi/memory.h) - all the mappings there, so a
 *       stack whose guard page was protected separately goes as a whole.
 *       An error from the unmap is returned and the thread goes on.
 *   THREAD_SET_NAME (tid, const char *name) -> 0
 *       Name thread `tid` of the CALLING program (0: the calling thread)
 *       - the name crash reports, the kernel's thread lists and the
 *       wake-up list (`power report`, "program: thread") show for it;
 *       a thread starts with its program's name. `name` is UTF-8 of at
 *       most THREAD_NAME_LENGTH_MAX bytes before its '\0'
 *       (-ENAMETOOLONG beyond: nothing is cut here, the caller decides
 *       where), "" gives the program's name back; control characters,
 *       broken UTF-8 and the marks that turn text around are kept as '?'
 *       (the name is shown to people: the program log's rule). Only the
 *       program's own threads (K587): -ESRCH for a thread id that is not
 *       one of them (another program's, an ended thread, no such
 *       thread). -EFAULT for an unreadable name. pthread_setname_np and
 *       prctl(PR_SET_NAME) in Kovalen's musl; Rust's
 *       std::thread::Builder::name.
 *   THREAD_GET_NAME (tid, char *out, size_t size) -> its length
 *       The name of thread `tid` of the calling program (0: the caller),
 *       '\0'-terminated into `out`. -ERANGE: `size` is too small for it
 *       (nothing written); -ESRCH, -EFAULT as above.
 *
 * THREAD IDS
 * THREAD_SELF's ids are unique system-wide and never reused; C libraries
 * keep them in 32-bit words (THREAD_CREATE_EX's set_id). They stay below
 * 2^30 for the first 2^30 threads made since boot (debt K234).
 *
 * Ending a program ends all its threads: exit() from any thread, a crash
 * in any thread (the crash report names the thread), or SYS_KILL. The
 * program's exit code is that of whatever ended it first.
 *
 * FUTEXES (SYS_FUTEX)
 * The kernel half of mutexes and condition variables ("fast userspace
 * mutex"): the lock itself is a 32-bit word in the program's memory,
 * changed with atomic instructions; the kernel is asked only to sleep
 * when the word says "taken", and to wake sleepers on release.
 *
 *   FUTEX_WAIT (address, expected, timeout_ms) -> 0
 *       If *address still equals `expected`, sleep until FUTEX_WAKE on
 *       that address (or the timeout). The check and the going to sleep
 *       are one step for FUTEX_WAKE, so a wake-up can't be lost.
 *       -EAGAIN: the word had changed. -ETIMEDOUT, -EINTR (the program is
 *       being ended, or a signal: abi/signal.h; made again after a
 *       SIGNAL_RESTART handler, it ends at the first call's deadline, not
 *       a whole timeout later). -EINVAL: not 4-byte aligned. -EFAULT: not
 *       readable.
 *   FUTEX_WAKE (address, count) -> how many sleepers were woken
 *       Wake up to `count` threads sleeping on `address`. -EINVAL as
 *       above (the address is not read).
 *   FUTEX_WAIT_NS (address, expected, timeout, mask | flags << 32) -> 0
 *       FUTEX_WAIT with a nanosecond timeout and a BITSET: `timeout` is
 *       nanoseconds from now, or with FUTEX_NS_ABSOLUTE the moment on the
 *       monotonic clock (FUTEX_NS_REALTIME: the real-time clock, turned
 *       into a monotonic deadline when the call starts), TIMEOUT_FOREVER
 *       for none. Only a wake whose mask shares a bit with `mask` wakes
 *       the sleeper (mask 0 means all bits, as FUTEX_WAIT has). Not
 *       restarted after a SIGNAL_RESTART handler: -EINTR (the C library
 *       looks at its word again and waits again until its deadline).
 *       Linux's FUTEX_WAIT_BITSET; musl's timed waits and Rust's std.
 *   FUTEX_WAKE_MASK (address, count, mask) -> how many were woken
 *       FUTEX_WAKE for the sleepers whose mask shares a bit with `mask`
 *       (0: all).
 *   FUTEX_REQUEUE (address, wake | requeue << 32, address2, compare) -> n
 *       Wake up to `wake` sleepers on `address`, then move up to `requeue`
 *       more to `address2` without waking them: they sleep on address2
 *       from then on (a condition variable's broadcast: one thread is
 *       woken, the rest wait for the mutex instead of all rushing at it).
 *       `compare`: 0, or FUTEX_REQUEUE_COMPARE | expected - then nothing
 *       is done (-EAGAIN) unless the word at `address` is `expected`.
 *       Returns how many were woken plus moved. A futex in shared memory
 *       has the ones to move woken instead (correct, only less
 *       efficient). Linux's FUTEX_REQUEUE and FUTEX_CMP_REQUEUE.
 *
 * WHICH FUTEX AN ADDRESS NAMES (K42): in private memory (the stack, the
 * heap, a private mapping, a private file mapping) the futex is the
 * program's own, named by its address space and the address. In shared
 * memory or a SHARED file mapping (abi/memory.h) it is named by the
 * object and the offset in it, so two programs that map the same object,
 * at any address, wait on and wake the same futex. A shared mapping
 * keeps the object alive while a futex on it is in use.
 *
 * PRIORITIES (SYS_SCHED)
 * Four levels. Every level gets a share of the processor while it has
 * work - none is starved, not even PRIORITY_IDLE - in the proportion
 * 1 : 4 : 16 : 32 (idle : low : normal : high), split among the threads
 * of that level. A program starts with its parent's priority (the
 * kernel's programs at PRIORITY_NORMAL); all its threads share it.
 *
 *   SCHED_GET_PRIORITY (pid) -> PRIORITY_* (pid 0 = the caller)
 *   SCHED_SET_PRIORITY (pid, priority) -> 0
 *       The program's owner, or root, may change it; only root may set
 *       PRIORITY_HIGH. -EPERM, -ESRCH, -EINVAL (no such level).
 *   SCHED_SUSPEND (pid) -> 0
 *       Stop the program's threads the next time they would run program
 *       code, until SCHED_RESUME. Owner or root. -EINVAL: yourself.
 *       -EPERM: also for one of your own ancestors (it could never
 *       resume you).
 *   SCHED_RESUME (pid) -> 0
 */
#ifndef ABI_THREAD_H
#define ABI_THREAD_H

/* SYS_THREAD operations. */
#define THREAD_CREATE   0u
#define THREAD_EXIT     1u
#define THREAD_JOIN     2u
#define THREAD_DETACH   3u
#define THREAD_SELF     4u
#define THREAD_SET_TLS  5u
#define THREAD_CREATE_EX    6u
#define THREAD_SET_CLEAR_ID 7u
#define THREAD_EXIT_RANGE   8u
#define THREAD_SET_NAME     9u
#define THREAD_GET_NAME     10u

/* THREAD_SET_NAME: the longest name, in bytes without its '\0' (the
 * kernel keeps 32 with it: THREAD_NAME_MAX in sched/thread.h). */
#define THREAD_NAME_LENGTH_MAX 31u

#include <stdint.h>
struct thread_create {
    uint64_t entry;         /* entry(argument), as THREAD_CREATE            */
    uint64_t argument;
    uint64_t stack_top;     /* 16-byte aligned                              */
    uint64_t tls;           /* its FS base (0: none)                        */
    uint64_t set_id;        /* uint32_t *: its id is written here (0: no)   */
    uint64_t clear_id;      /* uint32_t *: zeroed and woken at its end      */
    uint32_t flags;         /* 0                                            */
    uint32_t reserved;      /* 0                                            */
};
_Static_assert(sizeof(struct thread_create) == 56, "struct thread_create is ABI");

/* SYS_FUTEX operations. */
#define FUTEX_WAIT      0u
#define FUTEX_WAKE      1u
#define FUTEX_WAIT_NS   2u
#define FUTEX_WAKE_MASK 3u
#define FUTEX_REQUEUE   4u

/* FUTEX_WAIT_NS flags (bits 32.. of its last argument). */
#define FUTEX_NS_ABSOLUTE   1u
#define FUTEX_NS_REALTIME   2u
/* FUTEX_REQUEUE's `compare`: check the word first. */
#define FUTEX_REQUEUE_COMPARE (1ull << 32)

/* SYS_SCHED operations. */
#define SCHED_GET_PRIORITY  0u
#define SCHED_SET_PRIORITY  1u
#define SCHED_SUSPEND       2u
#define SCHED_RESUME        3u

/* Priority levels (SYS_SCHED, and PROCESS_ENTRY_PRIORITY in a
 * struct process_entry). */
#define PRIORITY_IDLE    0u
#define PRIORITY_LOW     1u
#define PRIORITY_NORMAL  2u
#define PRIORITY_HIGH    3u

#endif
