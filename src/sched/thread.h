/*
 * thread.h - kernel threads and the scheduler.
 *
 * WHAT IS A THREAD?
 * A thread is one "line of execution": its own position in the code
 * (instruction pointer), its own registers and its own stack. The CPU can
 * only run one at a time, but by switching between them many times per
 * second, they all seem to run at once. Each thread believes it has the
 * CPU to itself; the switching is invisible to it.
 *
 * Until now LearnOS had exactly one line of execution: boot, then the
 * shell. Now the shell is just one thread among several, and anything that
 * waits (for a key, for a timer, for a lock) lets the others run.
 *
 * THE LIFE OF A THREAD
 *
 *    thread_create()                        (finished: thread_exit
 *          |                                 or returned from entry)
 *          v                                          ^
 *        READY  --- scheduler picks it ---> RUNNING --+
 *          ^    <-- time slice used up ---    |
 *          |                                  | waits for something
 *          +------- woken up / timeout ---- BLOCKED
 *
 * Each CPU runs one thread at a time: one RUNNING thread per CPU. READY
 * threads wait in the "run queue" and get a CPU in turn ("round robin"),
 * each for a time slice of 10 ms - whichever CPU is free first, so a
 * thread may continue on a different CPU every time. When a CPU has
 * nothing to do, its own "idle" thread runs: it halts the CPU until the
 * next interrupt, saving power.
 *
 * WHO FREES A THREAD?
 * thread_create() returns a handle. The creator must give it back exactly
 * once, with either:
 *   thread_join(t, &code)  - wait for the thread to finish, get its exit
 *                            code, release the handle; or
 *   thread_detach(t)       - "I don't care when it finishes".
 * The thread's stack is freed as soon as it exits; its small descriptor
 * when both the thread has exited AND the handle was given back.
 */
#ifndef SCHED_THREAD_H
#define SCHED_THREAD_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lib/list.h"
#include "sched/wait.h"
#include "proc/cred.h"

#define THREAD_NAME_MAX     32
#define THREAD_STACK_PAGES  4       /* 16 KiB, plus a guard page below   */
#define SCHED_SLICE_MS      10      /* how long a thread may run in turn */

enum thread_state {
    THREAD_READY,       /* waiting for its turn on the CPU     */
    THREAD_RUNNING,     /* on the CPU right now                */
    THREAD_BLOCKED,     /* waiting for an event or a timeout   */
    THREAD_DEAD,        /* finished                            */
};

/* A thread runs this function. Its return value is the exit code. */
typedef int (*thread_entry_t)(void *argument);

struct process;
struct terminal;
struct shell_session;

struct thread {
    /* Where the thread's stack pointer was when it was switched out.
     * context_switch.asm saves and loads it. */
    uint64_t           saved_rsp;
    uint64_t           magic;           /* THREAD_MAGIC: catches corruption  */

    uint64_t           id;
    char               name[THREAD_NAME_MAX];
    enum thread_state  state;
    int                exit_code;

    uint8_t           *stack;           /* lowest address of the stack       */
    size_t             stack_pages;

    thread_entry_t     entry;
    void              *argument;

    /* References: one while the thread is alive, one for the creator's
     * handle. The descriptor is freed when both are gone. */
    uint32_t           references;
    bool               handle_released;

    /* Scheduling. A thread is in at most ONE of: the run queue, or one
     * wait queue - so they share run_node. */
    struct list_node   run_node;
    struct list_node   sleep_node;      /* in the timeout list, if any       */
    struct list_node   all_node;        /* in the list of all threads        */
    struct wait_queue *waiting_on;      /* the wait queue it's on, or NULL   */
    uint64_t           wake_tick;       /* deadline, if in the timeout list  */
    int                wait_result;     /* 0 = woken, -ETIMEDOUT             */
    uint32_t           slice_left;      /* timer ticks left in its turn      */
    uint64_t           cpu_ticks;       /* total CPU time used, in ticks     */
    int32_t            cpu;             /* CPU it runs / last ran on, or -1  */
    bool               on_cpu;          /* its registers are in a CPU, not yet
                                           saved: it must not be picked     */
    int32_t            fpu_cpu;         /* CPU its FPU registers were last
                                           saved or loaded on, or -1 (sched.c:
                                           switch_hardware)                  */

    struct wait_queue  exit_waiters;    /* threads in thread_join()          */

    /* User programs (Stage 4). For kernel threads these are NULL/false. */
    struct process    *process;         /* the program this thread runs      */
    /* Who it acts for (proc/cred.h): its process's for a program's
     * thread; its creator's for a kernel thread (root at boot). */
    struct cred        cred;
    void              *fpu_state;       /* its saved FPU/SSE registers       */
    bool               interruptible;   /* in an interruptible wait?         */
    volatile bool      stop_requested;  /* thread_interrupt() was called     */
    /* A kernel thread's terminal (proc/terminal.h): where its console
     * output goes and its input comes from; NULL = the real console. A
     * program's threads use their process's instead. The thread holds a
     * reference while this is set. */
    struct terminal   *terminal;
    /* The shell session this thread runs (shell/common.h), or NULL. */
    struct shell_session *shell_session;
};

/*
 * Start a new kernel thread running entry(argument). It is runnable
 * immediately. `name` is copied (and shortened if needed).
 * Returns NULL if there isn't enough memory.
 */
struct thread *thread_create(const char *name, thread_entry_t entry, void *argument);

/*
 * Like thread_create, but the thread belongs to a user process: the
 * scheduler loads the process's address space and FPU state whenever it
 * runs. The thread holds a reference to the process until it has exited
 * (see process_thread_released). Starts immediately.
 */
struct thread *thread_create_for_process(const char *name, thread_entry_t entry,
                                         void *argument, struct process *process);

/*
 * Ask a thread to stop: sets stop_requested and, if the thread is in an
 * interruptible wait, ends that wait with -EINTR. The thread itself acts
 * on the request (user threads: before returning to the program).
 */
void thread_interrupt(struct thread *t);

/* Wait until `t` has finished; return its exit code; release the handle. */
int  thread_join(struct thread *t);

/* Release the handle without waiting. */
void thread_detach(struct thread *t);

/* Finish the calling thread. (Returning from the entry function does the
 * same, with its return value as the code.) */
__attribute__((noreturn)) void thread_exit(int exit_code);

/* Let other ready threads run first; come back later. */
void thread_yield(void);

/* Sleep for at least `milliseconds`. Other threads run meanwhile. */
void thread_sleep_ms(uint64_t milliseconds);

struct thread *thread_current(void);

/* Name of the running thread, safe to call at any time (even in a crash,
 * or before the scheduler started). */
const char *thread_current_name(void);
/* The current thread if the scheduler runs and its descriptor looks
 * intact, else NULL: for crash reports, which can't trust anything. */
struct thread *thread_current_checked(void);

const char *thread_state_name(enum thread_state state);

/*
 * May the caller block (sleep)? Panics with an explanation if not:
 * before the scheduler started, inside an interrupt handler, with
 * interrupts off, or while holding a spinlock.
 */
void sched_assert_may_block(void);
/* The same question, answered instead of enforced. */
bool sched_may_block(void);

/* Turn the code that is running now (kmain, on its boot stack) into the
 * first thread, and create the idle thread. Interrupts must be off. */
void sched_init(uint8_t *boot_stack, size_t boot_stack_pages);
bool sched_started(void);

/* Called by the PIT's interrupt on every tick: wakes threads whose
 * deadline came (and, with one CPU, does sched_local_tick too). */
void sched_tick(uint64_t now);

/* Called by each CPU's own timer on every tick: time slices. */
void sched_local_tick(void);

/* Bringing up another CPU (smp.c). First, on the boot CPU: create the
 * descriptor of `c`'s idle thread (false: out of memory). Then, on `c`
 * itself, with interrupts off: become that idle thread and take part in
 * scheduling. */
struct cpu;
bool sched_prepare_cpu(struct cpu *c);
__attribute__((noreturn)) void sched_enter_cpu(struct cpu *c);

/* Called at the end of every hardware interrupt: switch threads if one is
 * due (the time slice ran out, or a woken thread should run). */
void sched_irq_exit(void);

/* Information for the `ps` command. */
struct thread_info {
    uint64_t          id;
    char              name[THREAD_NAME_MAX];
    enum thread_state state;
    int32_t           cpu;              /* where it runs now, -1 if not running */
    uint64_t          cpu_ms;
    size_t            stack_size;
    size_t            stack_used;       /* deepest the stack has ever been */
};

/* Copy information about up to `max` threads; returns how many. */
size_t thread_snapshot(struct thread_info *out, size_t max);

struct sched_stats {
    uint64_t threads;
    uint64_t context_switches;
    uint32_t cpus;              /* CPUs scheduling threads */
    uint64_t idle_ms;           /* CPU time with nothing to do, all CPUs */
    uint64_t total_ms;          /* CPU time since each CPU started, all CPUs */
};
void sched_get_stats(struct sched_stats *out);

/* Information about each processor, for the `cpus` command. */
struct cpu_sched_info {
    uint32_t index;                     /* 0 = the boot processor        */
    uint32_t apic_id;
    char     running[THREAD_NAME_MAX];  /* the thread on it right now    */
    uint64_t busy_percent;              /* since it started scheduling   */
    uint64_t timer_ticks;               /* its own timer's interrupts    */
    uint64_t ipis;                      /* messages from other CPUs      */
    uint64_t shootdowns;                /* TLB requests it served        */
    /* Cumulative counters, for SYS_CPU_STATS (a task manager computes
     * "busy now" from the difference between two samples): */
    uint64_t total_ticks;               /* scheduler ticks since it started */
    uint64_t idle_ticks;                /* ...of which its idle thread's    */
    uint64_t online_ms;                 /* uptime when it started           */
};
/* Copy information about up to `max` scheduling CPUs; returns how many. */
size_t sched_cpu_snapshot(struct cpu_sched_info *out, size_t max);

#endif
