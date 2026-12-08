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
 *
 * A futex address is private to its program: the same shared memory
 * mapped by two programs gives two different futexes.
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

/* SYS_FUTEX operations. */
#define FUTEX_WAIT      0u
#define FUTEX_WAKE      1u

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
