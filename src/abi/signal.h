/*
 * abi/signal.h - signals, as programs see them: the operations of
 * SYS_SIGNAL (76), the signal numbers, and the frame a handler finds on
 * its stack. Shared by the kernel (proc/signal.c) and the user library.
 *
 * WHAT A SIGNAL IS
 * A small notice sent to a program from outside its normal flow: "the
 * person pressed Ctrl+C", "please stop" (a task manager), "your child
 * ended", "nobody reads the pipe you write to". A program may say what
 * each one does:
 *
 *   - the DEFAULT (SIGNAL_DEFAULT): most signals end the program; a few
 *     (SIGCHLD) are ignored. A program that never asks for anything
 *     behaves as before signals existed: Ctrl+C or "End" ends it.
 *   - IGNORE (SIGNAL_IGNORE): the signal is thrown away.
 *   - a HANDLER: a function of the program, called by the kernel on the
 *     program's own stack the next time the receiving thread would run
 *     program code - between two instructions, or as a system call
 *     returns. When the handler returns, the program continues exactly
 *     where it was: every register and the FPU/SSE state are put back.
 *
 * SIGKILL can't be caught, ignored or blocked: it always ends the
 * program (the same as SYS_KILL). The numbers are Linux's, so a C library
 * made for Linux (musl) can use them as they are.
 *
 * WHO RECEIVES IT
 * A signal is sent to a PROCESS (SIGNAL_SEND: any thread that does not
 * block it takes it) or to one THREAD of the caller's own process
 * (SIGNAL_SEND_THREAD; the kernel also sends SIGPIPE to the thread that
 * wrote to a pipe nobody reads). Each thread has a BLOCKED mask
 * (SIGNAL_MASK): a blocked signal stays pending until it is unblocked,
 * then it is delivered. A new thread starts with its creator's mask (and
 * no alternate stack); a new program with nothing blocked and every
 * action at its default.
 *
 * QUEUING (K98)
 * Every signal but SIGKILL is QUEUED, like POSIX's realtime signals: sent
 * three times before it is delivered, it is delivered three times, each
 * with its own signal_info (two children ending: two SIGCHLDs, each with
 * its pid and exit code), oldest first. The queue is bounded so that a
 * sender can't fill the kernel's memory: at most SIGNAL_QUEUE_PROCESS
 * waiting deliveries per program and SIGNAL_QUEUE_USER for all the
 * programs of one user (the receiver's), beyond the first of each number.
 * When a queue is full the signal is NOT lost: it merges with the one
 * already pending, as standard Unix signals do (that one keeps its info).
 * Making a signal ignored throws away what is queued of it.
 *
 * An IGNORED signal (its action IGNORE, or DEFAULT for SIGCHLD) is thrown
 * away when sent - unless every thread of the receiver blocks it, or one
 * waits for it (SIGNAL_WAIT): then it is kept, as on Linux, where a
 * blocked signal is never ignored (the action may change before it is
 * unblocked, and a blocked SIGCHLD can be waited for with its default
 * action, K238). Delivered with its action still ignoring it, it is
 * thrown away then.
 *
 * A signal sent with a VALUE (SIGNAL_SEND_VALUE, SIGNAL_SEND_THREAD_VALUE:
 * POSIX's sigqueue, K238) carries it to the receiver in signal_info.value,
 * with code SIGNAL_FROM_QUEUE and the sender's pid and user. Each one is
 * queued like any other, so two values sent are two deliveries, each with
 * its own - unless a cap is reached, when it merges as above and its
 * value is lost (POSIX lets sigqueue fail with EAGAIN instead; Kovalen
 * keeps one rule for every signal). A value sent to a thread whose signal
 * is not yet pending takes a queue record of its own (a thread keeps no
 * info for its first pending delivery); with none left, it arrives
 * without its value.
 *
 * A child's SIGCHLD is sent at the moment it ends, before any wait for it
 * (SYS_WAIT, a process handle) can return (K280): a program that has
 * waited for every child it started gets no SIGCHLD from them afterwards.
 *
 * INTERRUPTED WAITS
 * A thread waiting in a system call that can wait indefinitely - sleep,
 * a futex, reading a pipe, a terminal or the console, a handle wait, a
 * child, a message - is woken by a signal it does not block. The call
 * returns -EINTR, the handler runs, and the program sees -EINTR - unless
 * the handler was installed with SIGNAL_RESTART: then the call is made
 * again with the same arguments, as if nothing had happened (a sleep
 * sleeps only the time that was left, and so does a futex wait with a
 * timeout: both wait until the deadline the first call computed).
 * SYS_HANDLE_WAIT, SIGNAL_SUSPEND and SIGNAL_WAIT are never restarted
 * after a handler. A call
 * that had already done part of its work (a pipe write of 100 KiB, half
 * written) returns what it did instead of -EINTR.
 *
 * WAITING FOR A SIGNAL (SIGNAL_WAIT, K238)
 * A thread may also TAKE a signal instead of having it delivered: POSIX's
 * sigwait, sigwaitinfo and sigtimedwait. SIGNAL_WAIT sleeps until one of
 * a set of signals is pending for the thread or its process, takes the
 * lowest (with its info, as a handler would have got it) and returns its
 * number; no handler runs and the thread's mask does not change. The set's
 * signals are normally blocked by the caller (otherwise one may be
 * delivered before the wait starts). While a thread waits, a signal of its
 * set sent to the process goes to it first and wakes only it. The wait
 * ends with -EINTR when a
 * signal NOT in the set (and not blocked) comes - its handler runs as the
 * call returns, and the wait is not restarted (SIGNAL_RESTART or not) -
 * and with -EAGAIN at its deadline. A wait cut short by a signal that then
 * needed nothing (taken by another thread meanwhile) is made again
 * unnoticed, until the same deadline.
 *
 * WHO MAY SIGNAL WHOM (SIGNAL_SEND)
 *   - itself: always
 *   - another program: only one running as the same user (root: any),
 *     -EPERM otherwise; and, unless it is the caller's own child (or
 *     grandchild...), only if the caller is in the foreground - the same
 *     rule as SYS_PROCESS_END (proc/process.h), so a program running
 *     unseen in the background can't end the person's other work
 *   - the protected security service: nobody but itself (-EPERM, root
 *     included)
 *   - signal 0 sends nothing: it only checks that the program exists and
 *     may be signalled (the user rule; the foreground rule doesn't apply)
 * The same rules for SIGNAL_SEND_VALUE, and for each program that
 * SIGNAL_SEND_TREE and SIGNAL_SEND_ALL reach: one the caller may not
 * signal is left out, silently.
 *
 * SIGNAL_SEND_TREE and SIGNAL_SEND_ALL (K238) are POSIX's kill(0, ...)
 * and kill(-1, ...). Kovalen has no process groups for programs (K240),
 * so "the caller's group" is taken to be the caller and every program it
 * started, directly or not, that is still running - the job Ctrl+C
 * reaches (a program whose parent ended belongs to process 1 from then
 * on, so it is no longer in the tree). "Every process" is every running
 * program the caller may signal by the rules above, except process 1,
 * the services (started by process 1: they are stopped through it, never
 * by a broadcast, root's included) and the caller itself.
 *
 * OPERATIONS (SYS_SIGNAL, a1 = op)
 *   SIGNAL_ACTION (signal, const struct signal_action *new, struct signal_action *old) -> 0
 *       Set (new != NULL) and/or read (old != NULL) what `signal` does.
 *       -EINVAL: not a signal (1..SIGNAL_MAX), SIGKILL with a new action,
 *       unknown flags, a handler that is not a user address, or a handler
 *       without a restorer. Setting IGNORE (or DEFAULT for a signal whose
 *       default is to ignore it) throws away what is pending of it.
 *   SIGNAL_MASK (how, const uint64_t *set, uint64_t *old) -> 0
 *       The calling thread's blocked mask: SIGNAL_BLOCK adds `set`,
 *       SIGNAL_UNBLOCK removes it, SIGNAL_SETMASK replaces the mask
 *       (set may be NULL: only read *old). SIGKILL is never blocked
 *       (silently left out). -EINVAL: unknown `how`.
 *   SIGNAL_SEND (pid, signal) -> 0
 *       Send `signal` to process `pid` (rules above). -ESRCH: no such
 *       program, or it has finished. -EINVAL: not a signal (0 is allowed).
 *   SIGNAL_SEND_THREAD (thread_id, signal) -> 0
 *       Send `signal` to one thread of the calling program (its THREAD_SELF
 *       id). -ESRCH: no such thread in this program.
 *   SIGNAL_SEND_VALUE (pid, signal, value) -> 0
 *   SIGNAL_SEND_THREAD_VALUE (thread_id, signal, value) -> 0
 *       (K238) The same two, carrying `value` (POSIX's sigqueue and
 *       pthread_sigqueue): the receiver's signal_info has code
 *       SIGNAL_FROM_QUEUE and .value.
 *   SIGNAL_SEND_TREE (signal) -> 0
 *       (K238) `signal` to the calling program and every program it
 *       started that is still running (kill(0, ...), above); the caller
 *       last. 0: the caller had it, at least.
 *   SIGNAL_SEND_ALL (signal) -> 0
 *       (K238) `signal` to every program the caller may signal, but process
 *       1, the services and itself (kill(-1, ...), above). -ESRCH: there
 *       was none. -EINVAL: not a signal (0 is allowed: who is there).
 *   SIGNAL_WAIT (const uint64_t *set, struct signal_info *info, timeout_ns) -> signal
 *       (K238) Take a signal of *set (WAITING FOR A SIGNAL, above); its
 *       info goes to *info (may be NULL). timeout_ns: nanoseconds from now
 *       (0: only look), TIMEOUT_FOREVER for none. -EAGAIN: none came in
 *       time; -EINTR: another signal came; -EFAULT: a pointer the kernel
 *       can't use. SIGKILL is left out of the set; an empty one waits
 *       only for another signal or the timeout.
 *   SIGNAL_PENDING (uint64_t *out) -> 0
 *       Signals pending for the calling thread or its program.
 *   SIGNAL_SUSPEND (const uint64_t *mask) -> -EINTR
 *       Replace the thread's mask with *mask and sleep until a signal is
 *       delivered; when its handler returns, the old mask is back.
 *   SIGNAL_ALTSTACK (const struct signal_stack *new, struct signal_stack *old) -> 0
 *       (K96) Set (new != NULL) and/or read (old != NULL) the calling
 *       thread's ALTERNATE SIGNAL STACK (below). new->flags: 0 (or
 *       SIGNAL_STACK_ONSTACK, the same) to use [base, base + size),
 *       SIGNAL_STACK_DISABLE to stop using one (base and size are then not
 *       looked at). old->flags: SIGNAL_STACK_DISABLE when there is none,
 *       SIGNAL_STACK_ONSTACK when the thread is running on it now.
 *       -EFAULT: a pointer the kernel can't read or write. -EINVAL: other
 *       flags, or a range not inside user space. -ENOMEM: size below
 *       SIGNAL_STACK_MIN. -EPERM: changing it from a handler running on it.
 *   SIGNAL_RETURN () -> does not return to the caller
 *       Only for the restorer (below): end a handler, putting back the
 *       registers, FPU state and mask saved in the signal frame. A frame
 *       that isn't one (wrong magic word) gives -EINVAL and changes
 *       nothing; one with an impossible instruction pointer or stack, or
 *       an FPU image that was tampered with (see THE FPU IMAGE), ends the
 *       program (EXIT_SIGNALED(SIGSEGV)).
 *
 * HOW A HANDLER IS CALLED
 * The kernel builds a `struct signal_frame` below the interrupted stack
 * pointer (after the 128-byte red zone the x86-64 ABI gives every leaf
 * function) - or from the top of the alternate stack (SIGNAL_ONSTACK,
 * below) - 16-byte aligned so the handler sees a normal call:
 *
 *     handler(int signal, struct signal_info *info, struct signal_context *context)
 *
 *   rsp at the handler's first instruction -> frame.return_address
 *   (= the action's `restorer`), so returning from the handler runs the
 *   restorer, which makes SIGNAL_RETURN. The user library provides one
 *   (user/lib/signal.c); every handler action needs it, since the kernel
 *   never writes code into a program. `context` may be read and changed:
 *   what SIGNAL_RETURN finds there is what the program continues with
 *   (rflags only in its arithmetic and direction bits).
 *
 * THE FPU IMAGE
 * context.fpu is the last member of the frame, and the FPU image may go on
 * past the frame's end: with XSAVE (a processor with AVX), it is the whole
 * XSAVE area in the standard layout - the 512-byte fxsave part, the
 * 64-byte header (XSTATE_BV: which components the image holds; a 0 bit
 * means "in its initial state, zeros"), then the components at their
 * CPUID 0Dh offsets (AVX: the upper halves of ymm0-15 at offset 576). The
 * image starts on a 64-byte boundary. Without XSAVE it is the 512-byte
 * fxsave image only. Bytes 464..511 of it, which the processor leaves to
 * software, hold a struct signal_fpu_info saying which kind and how big;
 * SIGNAL_RETURN refuses a frame where it changed, and one whose header
 * names a component the kernel did not enable or has a reserved bit set
 * (the program is ended, as for a broken frame). Registers may be
 * changed in the image; the handler itself starts with a clean FPU
 * (default control word and MXCSR, all registers zero).
 *
 * THE ALTERNATE STACK (K96)
 * A handler installed with SIGNAL_ONSTACK runs on the thread's alternate
 * stack (SIGNAL_ALTSTACK), if it has one and is not on it already: the
 * frame is built from its top. This is how a program catches running out
 * of stack (SIGSEGV with no room left on the stack that overflowed).
 * A signal arriving while a handler runs on the alternate stack is
 * handled further down the same stack (below the running handler's frame
 * and red zone), never from its top again; a frame that doesn't fit above
 * its base ends the program as "no room" does. SIGNAL_RETURN puts the
 * interrupted rsp back, so leaving the last handler leaves the stack. The
 * memory is the program's own (any writable mapping), SIGNAL_STACK_SIZE
 * bytes is a comfortable size; a new thread starts without one.
 *
 * FAULTS (K95)
 * When the program's own instruction faults - a bad pointer (SIGSEGV), a
 * divide by zero or an x87/SSE error (SIGFPE), an illegal instruction
 * (SIGILL), int3 (SIGTRAP), an alignment check (SIGBUS) - and the thread
 * has a HANDLER for that signal which it does not block, the handler runs
 * at once, with code SIGNAL_FROM_FAULT. The context's rip is the faulting
 * instruction: returning unchanged runs it again (and faults again), so a
 * handler fixes the cause, moves rip on, or jumps away. Otherwise -
 * default action, ignored, blocked (a fault inside the handler for the
 * same signal included), or no room on the stack for the frame - the
 * program ends with its crash report, as before. A fault inside a system
 * call's copy is not a signal: the call returns -EFAULT.
 *
 * EXIT CODES
 * A program ended by a signal's default action exits with EXIT_KILLED
 * for the signals that mean "stop" from outside (SIGKILL, SIGTERM,
 * SIGINT, SIGHUP - what Ctrl+C and a task manager's End always gave),
 * and with EXIT_SIGNALED(signal) for the others (SIGPIPE, SIGUSR1...).
 */
#ifndef ABI_SIGNAL_H
#define ABI_SIGNAL_H

#include <stdint.h>
#include <stddef.h>

/* The signals (Linux's numbers). Those marked * end the program by
 * default; SIGCHLD is ignored by default. */
#define SIGHUP      1       /* * the terminal (window) went away           */
#define SIGINT      2       /* * Ctrl+C                                    */
#define SIGQUIT     3       /* * quit                                      */
#define SIGILL      4       /* * an illegal instruction (#UD)              */
#define SIGTRAP     5       /* * a breakpoint (int3) or single step        */
#define SIGBUS      7       /* * a misaligned access with checking on (#AC) */
#define SIGFPE      8       /* * divide by zero, an x87 or SSE error       */
#define SIGKILL     9       /* * ends it: can't be caught, ignored, blocked */
#define SIGUSR1     10      /* * for programs' own use                     */
#define SIGSEGV     11      /* * a bad memory access                       */
#define SIGUSR2     12      /* * for programs' own use                     */
#define SIGPIPE     13      /* * wrote to a pipe nobody reads              */
#define SIGALRM     14      /* * a timer (for programs' own use for now)   */
#define SIGTERM     15      /* * please stop (a task manager's End)        */
#define SIGCHLD     17      /*   a child ended (ignored by default)        */
#define SIGMEMORY   23      /*   RAM is short: give back what you can
                             *   (ignored by default; K835, abi/process.h
                             *   MEMORY BANDS). A musl program knows the
                             *   number as SIGURG - Kovalen has no urgent
                             *   socket data, so it means only this.    */
#define SIGNAL_MAX  64      /* signals are 1..64; masks are bit (n - 1)    */

#define SIGNAL_BIT(n)   (1ull << ((n) - 1))

/* SYS_SIGNAL operations. */
#define SIGNAL_ACTION       0u
#define SIGNAL_MASK         1u
#define SIGNAL_SEND         2u
#define SIGNAL_SEND_THREAD  3u
#define SIGNAL_PENDING      4u
#define SIGNAL_SUSPEND      5u
#define SIGNAL_RETURN       6u
#define SIGNAL_ALTSTACK     7u
#define SIGNAL_SEND_VALUE   8u      /* K238 */
#define SIGNAL_SEND_THREAD_VALUE 9u
#define SIGNAL_SEND_TREE    10u
#define SIGNAL_SEND_ALL     11u
#define SIGNAL_WAIT         12u

/* SIGNAL_MASK's `how`. */
#define SIGNAL_BLOCK        0u
#define SIGNAL_UNBLOCK      1u
#define SIGNAL_SETMASK      2u

/* signal_action.handler: these two, or a function of the program. */
#define SIGNAL_DEFAULT      0ull
#define SIGNAL_IGNORE       1ull

/* signal_action.flags. */
#define SIGNAL_RESTART      (1u << 0)   /* restart an interrupted system call  */
#define SIGNAL_NODEFER      (1u << 1)   /* don't block the signal in its own handler */
#define SIGNAL_RESETHAND    (1u << 2)   /* back to DEFAULT once delivered      */
#define SIGNAL_ONSTACK      (1u << 3)   /* run on the alternate stack (K96)    */
#define SIGNAL_FLAGS        (SIGNAL_RESTART | SIGNAL_NODEFER | SIGNAL_RESETHAND | \
                             SIGNAL_ONSTACK)

/* Queuing (K98): deliveries that may wait beyond the first of each number,
 * per program and per user (of the receiving programs). */
#define SIGNAL_QUEUE_PROCESS  32
#define SIGNAL_QUEUE_USER     128

/* SIGNAL_ALTSTACK (K96): the same layout and flag values as Linux's
 * stack_t (ss_sp, ss_flags, ss_size). */
#define SIGNAL_STACK_ONSTACK  1u    /* old: running on it now; new: = 0       */
#define SIGNAL_STACK_DISABLE  2u    /* no alternate stack                     */
#define SIGNAL_STACK_MIN      2048u /* smaller: -ENOMEM (a frame is 712 bytes,
                                     * plus 320 with AVX and 2176 with AVX-512:
                                     * use SIGNAL_STACK_SIZE; the frame on
                                     * this processor is AT_MINSIGSTKSZ,
                                     * abi/program.h, K1244)                 */
#define SIGNAL_STACK_SIZE     16384u    /* a good size for one                */
struct signal_stack {
    uint64_t base;          /* lowest address                                 */
    uint32_t flags;         /* SIGNAL_STACK_*                                 */
    uint32_t reserved;      /* not looked at                                  */
    uint64_t size;          /* bytes                                          */
};
_Static_assert(sizeof(struct signal_stack) == 24, "struct signal_stack is ABI");

struct signal_action {
    uint64_t handler;       /* SIGNAL_DEFAULT, SIGNAL_IGNORE or a function    */
    uint64_t mask;          /* also blocked while the handler runs            */
    uint32_t flags;         /* SIGNAL_RESTART, ...                            */
    uint32_t reserved;      /* 0                                              */
    uint64_t restorer;      /* where the handler returns to (user library)    */
};
_Static_assert(sizeof(struct signal_action) == 32, "struct signal_action is ABI");

/* signal_info.code: who sent it. */
#define SIGNAL_FROM_PROCESS 0       /* SIGNAL_SEND (sender_pid, sender_uid)    */
#define SIGNAL_FROM_THREAD  1       /* SIGNAL_SEND_THREAD in the same program  */
#define SIGNAL_FROM_KERNEL  2       /* the kernel: Ctrl+C, SIGPIPE, SIGCHLD, a
                                     * task manager's End (sender_pid: that
                                     * task manager, else 0)                  */
#define SIGNAL_FROM_FAULT   3       /* the program's own instruction faulted:
                                     * status = the CPU exception number,
                                     * fault_address = the address (page
                                     * faults; else the instruction),
                                     * fault_flags = SIGNAL_FAULT_* (page
                                     * faults; else 0)                        */
#define SIGNAL_FROM_QUEUE   4       /* SIGNAL_SEND_VALUE or _THREAD_VALUE
                                     * (sender_pid, sender_uid, value)        */

struct signal_info {
    int32_t  signal;
    int32_t  code;          /* SIGNAL_FROM_*                                  */
    int64_t  sender_pid;    /* 0: the kernel                                  */
    union {
        uint32_t sender_uid;
        uint32_t fault_flags;   /* SIGNAL_FROM_FAULT: SIGNAL_FAULT_* (K1243)  */
    };
    int32_t  status;        /* SIGCHLD: the child's exit code; a fault: the
                             * exception number (abi: 0 #DE, 6 #UD, 13 #GP,
                             * 14 #PF...)                                     */
    union {
        int64_t  child_pid;     /* SIGCHLD: which child                       */
        uint64_t fault_address; /* SIGNAL_FROM_FAULT                          */
        uint64_t value;         /* SIGNAL_FROM_QUEUE: the sender's value      */
    };
};
_Static_assert(sizeof(struct signal_info) == 32, "struct signal_info is ABI");

/* A page fault's fault_flags (K1243; 0 for other faults): the CPU's own
 * error-code bits for what was tried, and whether a mapping is there that
 * refuses it. With SIGNAL_FAULT_PROTECTION a mapping covers the address
 * and its protection doesn't allow the access (a write to a read-only
 * page, any touch of a MEMORY_NONE one: POSIX's SEGV_ACCERR - what a
 * garbage collector's write barrier or a JIT tells apart); without it,
 * nothing is mapped there (SEGV_MAPERR). */
#define SIGNAL_FAULT_PRESENT    0x01u   /* the page was there (the CPU's P)   */
#define SIGNAL_FAULT_WRITE      0x02u   /* a write                            */
#define SIGNAL_FAULT_FETCH      0x10u   /* an instruction fetch               */
#define SIGNAL_FAULT_PROTECTION 0x10000u /* mapped, but not for this access   */

/* The program's state when the signal came: put back by SIGNAL_RETURN. */
#define SIGNAL_FRAME_MAGIC  0x4b564c4e5349474eull      /* "KVLNSIGN" */
struct signal_context {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t rip, rflags, rsp;
    uint64_t blocked;       /* the thread's mask before the handler           */
    uint64_t magic;         /* SIGNAL_FRAME_MAGIC                             */
    uint8_t  fpu[512];      /* FPU/SSE registers, as fxsave stores them; with
                             * XSAVE the image goes on past the frame (THE FPU
                             * IMAGE). 64-byte aligned in the frames the
                             * kernel builds.                                */
};
_Static_assert(sizeof(struct signal_context) == 20 * 8 + 512, "struct signal_context is ABI");

struct signal_frame {
    uint64_t              return_address;  /* the restorer: rsp points here */
    struct signal_info    info;
    struct signal_context context;
};
/* The frame starts 8 bytes past a 16-byte boundary (a called function's
 * stack), which puts the FPU area on a 16-byte boundary; the kernel places
 * it so the FPU area is on a 64-byte boundary (XSAVE's alignment). */
_Static_assert(__builtin_offsetof(struct signal_frame, context) +
               __builtin_offsetof(struct signal_context, fpu) == 200,
               "signal frame layout");
_Static_assert((200 + 8) % 16 == 0, "the FPU area is 16-byte aligned");
_Static_assert(sizeof(struct signal_frame) == 712, "SIGNAL_STACK_MIN's comment");

/* At context.fpu + SIGNAL_FPU_INFO_OFFSET (bytes the processor leaves to
 * software): what the FPU image is. Written by the kernel; SIGNAL_RETURN
 * ends a program that changed it. */
#define SIGNAL_FPU_INFO_OFFSET  464
#define SIGNAL_FPU_MAGIC        0x5850464bu     /* "KFPX" */
#define SIGNAL_FPU_FXSAVE       0u              /* 512 bytes, fxsave layout   */
#define SIGNAL_FPU_XSAVE        1u              /* the XSAVE standard layout  */
struct signal_fpu_info {
    uint32_t magic;         /* SIGNAL_FPU_MAGIC                               */
    uint32_t size;          /* bytes of the image from context.fpu[0]         */
    uint64_t features;      /* XSAVE: the components it may hold (XCR0); 0
                             * for SIGNAL_FPU_FXSAVE                          */
    uint32_t format;        /* SIGNAL_FPU_*                                   */
    uint32_t reserved[7];   /* 0                                              */
};
_Static_assert(sizeof(struct signal_fpu_info) == 512 - SIGNAL_FPU_INFO_OFFSET,
               "struct signal_fpu_info fills the software bytes");

/* Exit codes of programs ended by a signal (see EXIT CODES above). */
#define EXIT_SIGNALED(signal)    (-1200 - (int)(signal))
#define EXIT_IS_SIGNAL(code)     ((code) <= -1201 && (code) >= -1200 - SIGNAL_MAX)
#define EXIT_SIGNAL_NUMBER(code) (-(code) - 1200)

#endif
