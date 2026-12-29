/*
 * signal_state.h - what a thread and a process keep about signals
 * (proc/signal.c; abi/signal.h is what programs see). Only the types, so
 * that sched/thread.h and proc/process.h can embed them without pulling
 * in the rest of the signal code.
 *
 * LOCKING: every field below is changed under its process's signal lock
 * (struct process_signals.lock), the thread's fields included - sending a
 * signal looks at all of a process's threads at once.
 */
#ifndef PROC_SIGNAL_STATE_H
#define PROC_SIGNAL_STATE_H

#include <stdint.h>
#include <stdbool.h>
#include "abi/signal.h"
#include "lib/list.h"
#include "sync/spinlock.h"

struct interrupt_frame;

struct thread_signals {
    uint64_t blocked;           /* SIGNAL_MASK: this thread's mask            */
    uint64_t pending;           /* sent to this thread (SIGNAL_SEND_THREAD,
                                 * SIGPIPE)                                   */
    uint64_t pending_from_kernel;   /* of those, sent by the kernel           */
    /* Of those, the ones whose info is the oldest record queued for this
     * thread (a value carried, K238: the two masks can't rebuild it). */
    uint64_t pending_queued;
    /* SIGNAL_WAIT (K238): the set this thread is waiting for, 0 when it is
     * not waiting. Such signals wake it as unblocked ones would. */
    uint64_t waiting;
    /* SIGNAL_SUSPEND: the mask to put back once a handler has run. */
    uint64_t saved_blocked;
    bool     has_saved_blocked;
    /* The system call this thread is in (or last made), for restarting it
     * after a handler (SIGNAL_RESTART); -1: none that may be restarted. */
    int64_t  syscall;
    struct interrupt_frame *frame;  /* that call's frame (SIGNAL_RETURN)      */
    /* SYS_SLEEP or a futex wait interrupted: when it was to end, so a
     * restart waits only the rest. Valid while restart_deadline_set. */
    uint64_t restart_deadline;
    bool     restart_deadline_set;
    /* ... and the call that noted it (K857): a handler may change the call
     * that comes back (rax in its context), and another call must not take
     * this one's deadline - its units may differ, and "forever" given to
     * SYS_SLEEP stopped the kernel. */
    int64_t  restart_call;
    /* A call to be made again (set by delivery): the `syscall` instruction
     * at restart_rip with rsp restart_rsp. The handler's own calls come
     * first; SIGNAL_RETURN back to that place (or no handler at all) ARMS
     * it, and the next call is the restart if it comes from there (K98). */
    uint64_t restart_rip, restart_rsp;
    bool     restart_pending;
    bool     restart_armed;
    bool     restart_active;    /* the call now running is a restart          */
    /* SIGNAL_ALTSTACK (K96): [alt_base, alt_base + alt_size) when alt_size
     * is not 0. Only the thread itself reads or changes these (its own
     * system call, its own delivery), so they need no lock. */
    uint64_t alt_base;
    uint64_t alt_size;
};

struct process_signals {
    struct spinlock      lock;
    struct signal_action actions[SIGNAL_MAX + 1];   /* [0] unused             */
    uint64_t             pending;   /* sent to the process, not yet taken     */
    struct signal_info   info[SIGNAL_MAX + 1];      /* of each pending one    */
    /* K98: deliveries waiting behind a pending bit (struct signal_queued,
     * signal.c), the process's and its threads', oldest first, and how
     * many (at most SIGNAL_QUEUE_PROCESS). */
    struct list_node     queue;
    uint32_t             queued;
    /* A polite stop (process_end) that turns into a kill if the program
     * is still there at `end_deadline` (uptime in ms): in the list of the
     * grace thread (signal.c) while end_node is linked. */
    struct list_node     end_node;
    uint64_t             end_deadline;
};

#endif
