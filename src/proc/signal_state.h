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
    /* SIGNAL_SUSPEND: the mask to put back once a handler has run. */
    uint64_t saved_blocked;
    bool     has_saved_blocked;
    /* The system call this thread is in (or last made), for restarting it
     * after a handler (SIGNAL_RESTART); -1: none that may be restarted. */
    int64_t  syscall;
    struct interrupt_frame *frame;  /* that call's frame (SIGNAL_RETURN)      */
    /* SYS_SLEEP interrupted: when it was to end, so a restart sleeps only
     * the rest. Valid while restart_deadline_set. */
    uint64_t restart_deadline;
    bool     restart_deadline_set;
    bool     restarting;        /* the next call is a restart (set by delivery) */
    bool     restart_active;    /* the call now running is a restart          */
};

struct process_signals {
    struct spinlock      lock;
    struct signal_action actions[SIGNAL_MAX + 1];   /* [0] unused             */
    uint64_t             pending;   /* sent to the process, not yet taken     */
    struct signal_info   info[SIGNAL_MAX + 1];      /* of each pending one    */
    /* A polite stop (process_end) that turns into a kill if the program
     * is still there at `end_deadline` (uptime in ms): in the list of the
     * grace thread (signal.c) while end_node is linked. */
    struct list_node     end_node;
    uint64_t             end_deadline;
};

#endif
