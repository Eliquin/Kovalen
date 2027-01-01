/*
 * signal.h - signals inside the kernel (K3). abi/signal.h is what programs
 * see and explains what signals are; this is how the kernel keeps and
 * delivers them.
 *
 * KEEPING
 * Each process has a table of actions and a set of signals sent to the
 * whole process; each thread a blocked mask and a set sent to it alone
 * (proc/signal_state.h). A signal sent to a process is taken by one of
 * its threads that does not block it: that thread's `signal_pending` flag
 * is set (thread_signal in the scheduler), which
 *   - ends a wait that accepts signals with -EINTR (sched/wait.h), and
 *   - makes the thread stop at process_return_to_user_check on its way
 *     back to the program, where signal_deliver runs. A thread running
 *     program code on another CPU is interrupted (an IPI) to get there.
 * A pending bit is the first delivery of its signal; more of the same
 * sent before it is taken wait in the process's queue (K98), each with
 * its own info, in records from a fixed pool capped per process and per
 * user - full, they merge with the pending one. A thread's own first
 * pending signal is two bits (pending, from the kernel); one that carries
 * a value (SIGNAL_SEND_THREAD_VALUE, K238) keeps it in a record from the
 * start (pending_queued).
 *
 * WAITING (SIGNAL_WAIT, K238)
 * A thread in SIGNAL_WAIT has its set in `waiting`: those signals wake it
 * as unblocked ones would, a process-wide one goes to it before any other
 * thread, and none of them is thrown away as ignored while it waits. It
 * takes the signal itself (take_locked with its set) and returns; its
 * mask is never touched.
 *
 * DELIVERING (signal_deliver)
 * On the way back to the program the kernel holds the program's complete
 * register state in the interrupt frame at the top of the thread's kernel
 * stack (system calls build the same frame: arch/x86_64/user_entry.asm).
 * To run a handler, that state and the FPU registers are copied into a
 * struct signal_frame on the program's stack, and the frame is changed to
 * "call handler(signal, &info, &context)" with the restorer as return
 * address. SIGNAL_RETURN copies the state back into the frame - so the
 * program continues exactly where it was, whether it was interrupted
 * between two instructions or in a system call.
 *
 * RESTARTING
 * A system call that returned -EINTR because of a signal is made again
 * when the handler asked for it (SIGNAL_RESTART), or when no handler ran
 * at all (the signal turned out to be ignored): the frame's instruction
 * pointer is moved back over the 2-byte `syscall` instruction and rax gets
 * the call number again - the arguments are still in their registers.
 * The handler runs first and makes calls of its own, so the restart is
 * remembered by that instruction's address and stack pointer, armed by
 * the SIGNAL_RETURN that goes back there: only then does the call find
 * the deadline its first try computed (a sleep, a futex wait).
 *
 * THE ALTERNATE STACK (K96)
 * push_frame builds the frame at the top of the thread's alternate stack
 * for a SIGNAL_ONSTACK handler, unless the interrupted rsp is on that
 * stack already - then below it, like any nested handler.
 *
 * LOCK ORDER: process lock (process.c) -> a process's signal lock ->
 * the signal queue's pool lock; a process's signal lock ->
 * the scheduler's lock. Nothing here sleeps under a lock.
 */
#ifndef PROC_SIGNAL_H
#define PROC_SIGNAL_H

#include <stdint.h>
#include <stdbool.h>
#include "abi/signal.h"
#include "proc/signal_state.h"

struct process;
struct thread;
struct interrupt_frame;

/* At boot: start the thread that turns polite stops into kills. */
void signal_init(void);

/* A new process (no handlers, nothing pending) and a new thread of it
 * (`creator`'s mask, or none for a program's first thread). */
void signal_process_init(struct process *p);
void signal_thread_init(struct thread *t, const struct thread *creator);
/* K1242: a new program p (not yet known to anyone) and its first thread t
 * start with `blocked` as t's mask (SIGKILL dropped) and the signals in
 * `ignored` (never SIGKILL) at SIGNAL_IGNORE. */
void signal_spawn_apply(struct process *p, struct thread *t, uint64_t blocked, uint64_t ignored);

/*
 * Send `signal` to process `p` as the kernel (no permission checks):
 * `sender_pid` is told to the handler (0 = the kernel itself). SIGKILL
 * kills it (process_kill). 0, or -ESRCH if it is finishing.
 */
int  signal_send_kernel(struct process *p, int signal, int64_t sender_pid);
/* Does `signal` do nothing by default (SIGCHLD)? Every other one ends
 * the program unless it has a handler. */
bool signal_default_ignores(int signal);
/* SIGCHLD to `parent`: its child `child_pid` ended with `status`. The
 * process lock is held, and the child is made a zombie in the same hold
 * (K280): its SIGCHLD is pending before any wait can see it ended, so a
 * parent that waited for a child never gets that child's SIGCHLD later,
 * when it may be blocking SIGCHLD for a different child. */
void signal_child_ended_locked(struct process *parent, int64_t child_pid, int status);
/* `signal` to the calling thread itself, from the kernel (SIGPIPE). */
void signal_send_current_thread(int signal);
/* `signal` to `root` and every program it started (directly or not), as
 * the kernel: Ctrl+C reaches a whole job, as with Unix process groups. */
void signal_send_tree(struct process *root, int signal);

/*
 * A polite stop (process_end, a task manager's End): SIGTERM now, and
 * SIGKILL if the program is still there SIGNAL_GRACE_MS later. A program
 * with no SIGTERM handler ends at once, as before signals.
 */
#define SIGNAL_GRACE_MS 5000
int  signal_polite_stop(struct process *p, int64_t sender_pid);   /* 0 or -ESRCH */
/* Root ending or signalling another account's program, in the security
 * log (review r3, finding 15: only the kernel console's kill was; kosh's
 * /bin/kill, the Task Manager's End and SIGNAL_SEND are logged here, once
 * per act). `what`: "killed", "asked to stop", "sent signal 10 to". Only
 * when `caller` runs as root and `target` is another account's, and not
 * when `caller` is process 1 or a service (initk stopping and restarting
 * the services, which run as accounts of their own, is the system's own
 * work, not a person's act). */
void signal_log_cross_account(struct process *caller, struct process *target,
                              const char *what);
/* Is a kill after a polite stop still due for `p` (for the tests)? */
bool signal_stop_pending(struct process *p);

/* Called by process_exit: `p` is ending (forget its polite stop and its
 * queued signals). */
void signal_process_exiting(struct process *p);
/* Called as p's descriptor is freed: its queued signals go back to the
 * pool (K98). Safe with interrupts off. */
void signal_process_free(struct process *p);
/* Called by the process code with the process lock held when thread
 * `gone` of `p` has left it: the signals it would have taken go to
 * another (unless p is ending), and what was queued for it alone goes. */
void signal_thread_left_locked(struct process *p, struct thread *gone);

/* K98, for the tests: deliveries queued behind a pending bit, for `p`
 * and for all the programs of user `uid`. */
size_t signal_queued_count(struct process *p);
/* Tests only (audit 7, K967): SIGNAL_SEND_THREAD_VALUE to thread `tid`. */
int signal_test_send_thread(struct process *p, uint64_t tid, int sig, uint64_t value);
size_t signal_queued_user_count(uint32_t uid);

/* On the way back to the program (process_return_to_user_check), with
 * interrupts on and nothing locked: deliver what is pending. May end the
 * program (a default action). */
/* The bytes a handler's frame takes at the top of an alternate stack on
 * this processor: the frame, the FPU image (fpu_state_size()) and the
 * 64 bytes its alignment may cost (K1244). Programs learn it as
 * AT_MINSIGSTKSZ (abi/program.h). */
size_t signal_frame_size(void);
void signal_deliver(struct interrupt_frame *frame);

/*
 * A CPU exception in the calling thread's program code (idt.c, before the
 * crash report): if the thread has a handler for the matching signal and
 * does not block it, build its frame in `frame` and return true - the
 * program continues in the handler. False: end it with the crash report.
 */
bool signal_fault(struct interrupt_frame *frame, uint64_t fault_address);

/* syscall_dispatch, before each call: which call this is (restarting). */
void signal_syscall_enter(struct interrupt_frame *frame);
/* SYS_SLEEP: the deadline of the interrupted sleep this call restarts
 * (true), and remembering one when a sleep is interrupted. */
bool signal_restart_deadline(uint64_t *deadline);
void signal_note_restart_deadline(uint64_t deadline);

/* The signals pending for the calling thread (its own and its process's). */
uint64_t signal_pending_current(void);

/* SYS_HANDLE_WAIT with a struct handle_wait_signals (K239, K245): set
 * the wait's mask (if set_mask) and watch set before the wait, ask which
 * watched signals are pending, and end the watch (putting the mask back
 * unless the call returns -EINTR: then delivery does, as for
 * SIGNAL_SUSPEND). signal.c says more. */
void signal_handle_wait_begin(bool set_mask, uint64_t mask, uint64_t watch);
uint64_t signal_handle_wait_watched(uint64_t watch);
void signal_handle_wait_end(bool interrupted);

/* SYS_SIGNAL (abi/signal.h). */
int64_t sys_signal(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

#endif
