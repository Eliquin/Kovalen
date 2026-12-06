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
 * then it is delivered. A signal pending twice is delivered once (like
 * Linux's standard signals: they are not queued). A new thread starts
 * with its creator's mask; a new program with nothing blocked and every
 * action at its default.
 *
 * INTERRUPTED WAITS
 * A thread waiting in a system call that can wait indefinitely - sleep,
 * a futex, reading a pipe, a terminal or the console, a handle wait, a
 * child, a message - is woken by a signal it does not block. The call
 * returns -EINTR, the handler runs, and the program sees -EINTR - unless
 * the handler was installed with SIGNAL_RESTART: then the call is made
 * again with the same arguments, as if nothing had happened (a sleep
 * sleeps only the time that was left). SYS_HANDLE_WAIT and
 * SIGNAL_SUSPEND are never restarted (their timeouts would start over);
 * a futex wait with a timeout restarts with the whole timeout. A call
 * that had already done part of its work (a pipe write of 100 KiB, half
 * written) returns what it did instead of -EINTR.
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
 *   SIGNAL_PENDING (uint64_t *out) -> 0
 *       Signals pending for the calling thread or its program.
 *   SIGNAL_SUSPEND (const uint64_t *mask) -> -EINTR
 *       Replace the thread's mask with *mask and sleep until a signal is
 *       delivered; when its handler returns, the old mask is back.
 *   SIGNAL_RETURN () -> does not return to the caller
 *       Only for the restorer (below): end a handler, putting back the
 *       registers, FPU state and mask saved in the signal frame. A frame
 *       that isn't one (wrong magic word) gives -EINVAL and changes
 *       nothing; one with an impossible instruction pointer or stack
 *       ends the program (EXIT_SIGNALED(SIGSEGV)).
 *
 * HOW A HANDLER IS CALLED
 * The kernel builds a `struct signal_frame` below the interrupted stack
 * pointer (after the 128-byte red zone the x86-64 ABI gives every leaf
 * function), 16-byte aligned so the handler sees a normal call:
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
#define SIGNAL_FLAGS        (SIGNAL_RESTART | SIGNAL_NODEFER | SIGNAL_RESETHAND)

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
                                     * faults; else the instruction)          */

struct signal_info {
    int32_t  signal;
    int32_t  code;          /* SIGNAL_FROM_*                                  */
    int64_t  sender_pid;    /* 0: the kernel                                  */
    uint32_t sender_uid;
    int32_t  status;        /* SIGCHLD: the child's exit code; a fault: the
                             * exception number (abi: 0 #DE, 6 #UD, 13 #GP,
                             * 14 #PF...)                                     */
    union {
        int64_t  child_pid;     /* SIGCHLD: which child                       */
        uint64_t fault_address; /* SIGNAL_FROM_FAULT                          */
    };
};
_Static_assert(sizeof(struct signal_info) == 32, "struct signal_info is ABI");

/* The program's state when the signal came: put back by SIGNAL_RETURN. */
#define SIGNAL_FRAME_MAGIC  0x4b564c4e5349474eull      /* "KVLNSIGN" */
struct signal_context {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t rip, rflags, rsp;
    uint64_t blocked;       /* the thread's mask before the handler           */
    uint64_t magic;         /* SIGNAL_FRAME_MAGIC                             */
    uint8_t  fpu[512];      /* FPU/SSE registers, as fxsave stores them (16-byte
                             * aligned within the frame the kernel builds)   */
};
_Static_assert(sizeof(struct signal_context) == 20 * 8 + 512, "struct signal_context is ABI");

struct signal_frame {
    uint64_t              return_address;  /* the restorer: rsp points here */
    struct signal_info    info;
    struct signal_context context;
};
/* The frame starts 8 bytes past a 16-byte boundary (a called function's
 * stack), which puts the FPU area on a 16-byte boundary. */
_Static_assert(__builtin_offsetof(struct signal_frame, context) +
               __builtin_offsetof(struct signal_context, fpu) == 200,
               "signal frame layout");
_Static_assert((200 + 8) % 16 == 0, "the FPU area is 16-byte aligned");

/* Exit codes of programs ended by a signal (see EXIT CODES above). */
#define EXIT_SIGNALED(signal)    (-1200 - (int)(signal))
#define EXIT_IS_SIGNAL(code)     ((code) <= -1201 && (code) >= -1200 - SIGNAL_MAX)
#define EXIT_SIGNAL_NUMBER(code) (-(code) - 1200)

#endif
