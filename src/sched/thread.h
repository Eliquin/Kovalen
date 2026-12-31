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
 * Until now Kovalen had exactly one line of execution: boot, then the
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
 * threads wait in a "run queue" - each CPU has its own - and get their
 * CPU in turn ("round robin"), each for a time slice of 10 ms. Threads
 * move between CPUs: a woken thread goes where there is room, an idle CPU
 * takes ("steals") waiting threads from a busy one, and every few
 * milliseconds a CPU with less work pulls some over (sched.c). When a CPU
 * has nothing to do, its own "idle" thread runs: it halts the CPU until
 * the next interrupt, saving power.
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

#include "sync/rwsem.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lib/list.h"
#include "sched/wait.h"
#include "proc/cred.h"
#include "proc/signal_state.h"

#define THREAD_NAME_MAX     32
#define THREAD_STACK_PAGES  4       /* 16 KiB, plus a guard page below   */
#define SCHED_SLICE_MS      10      /* how long a thread may run in turn */

/*
 * PRIORITIES (abi/sched.h has the same numbers for programs)
 * Each thread has one of four levels. READY threads wait in one queue per
 * level, and the scheduler shares the CPUs between the levels by WEIGHT
 * (sched.c, "SHARING BETWEEN THE LEVELS"): when threads of several levels
 * all want to run, a high thread gets twice the CPU time of a normal one,
 * a normal one four times that of a low one and sixteen times that of an
 * idle one. Nobody starves: even an idle thread gets a turn now and then
 * under full load, and a busy high-priority program leaves normal work a
 * third of the CPU. Kernel threads are normal.
 */
#define SCHED_PRIORITY_IDLE    0
#define SCHED_PRIORITY_LOW     1
#define SCHED_PRIORITY_NORMAL  2
#define SCHED_PRIORITY_HIGH    3
#define SCHED_PRIORITY_LEVELS  4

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

struct thread {
    /* Where the thread's stack pointer was when it was switched out.
     * context_switch.asm saves and loads it. */
    uint64_t           saved_rsp;
    uint64_t           magic;           /* THREAD_MAGIC: catches corruption  */

    uint64_t           id;
    char               name[THREAD_NAME_MAX];
    /* > 0 while it reads a FILE_FROM_MEDIA file (fs/vfs.c, K4): the file
     * systems' data reads (block_read_file_data) go to the disk itself. */
    uint32_t           reads_from_media;
    /* The rwsems this thread holds, in either mode (sync/rwsem.h, WHO
     * HOLDS IT); written only by the thread itself. */
    struct rwsem      *rwsems_held[RWSEM_HELD_MAX];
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
    uint64_t           wake_ns;         /* deadline (clock ns), if it has one */
    int                wait_result;     /* 0 = woken, -ETIMEDOUT             */
    uint32_t           slice_left;      /* timer ticks left in its turn      */
    /* CPU time used, in nanoseconds of the clock, charged at every switch
     * (sched.c, "CPU TIME"); thread_cpu_time_ns() adds the running part. */
    uint64_t           cpu_ns;
    /* Its resource group (sched/rgroup.h) has been charged for its CPU
     * time up to here (ns of the clock): the tick charges a member that
     * never leaves its CPU, the switch charges the rest. Its own CPU only. */
    uint64_t           rgroup_charged_ns;
    /* Wake-ups (the power kit, docs/POWER.md): times it was made ready
     * after a wait, and of them those its time-out or sleep ended
     * (sched.c, make_ready_where; under the wait lock, read without). A
     * program's ended threads are added to their process (process.c). */
    uint64_t           wakeups;
    uint64_t           timer_wakeups;
    /* READY: the CPU whose run queue holds it. RUNNING: the CPU it runs
     * on. BLOCKED, DEAD: the CPU it last ran on (whose timer list holds
     * its deadline). -1 before it was first queued. */
    int32_t            cpu;
    bool               on_cpu;          /* its registers are in a CPU, not yet
                                           saved: it must not be picked     */
    int32_t            fpu_cpu;         /* CPU its FPU registers were last
                                           saved or loaded on, or -1 (sched.c:
                                           switch_hardware)                  */

    struct wait_queue  exit_waiters;    /* threads in thread_join()          */
    uint8_t            priority;        /* SCHED_PRIORITY_*; changed under the
                                           wait lock and its run queue's lock */

    /* User programs (Stage 4). For kernel threads these are NULL/false. */
    struct process    *process;         /* the program this thread runs      */
    /* Who it acts for (proc/cred.h): its process's for a program's
     * thread; its creator's for a kernel thread (root at boot). */
    struct cred        cred;
    void              *fpu_state;       /* its saved FPU/SSE/AVX registers
                                           (arch/x86_64/fpu.h; 64-byte aligned) */
    void              *fpu_block;       /* the heap block it lies in        */
    /* In which kind of wait: 0 = not interruptible, 1 = only a stop request
     * ends it (wait_queue_wait_killable), 2 = a stop request or a signal
     * (wait_queue_wait_interruptible). */
    uint8_t            interruptible;
    /* The wait is idle (wait_queue_wait_idle, K126): the thread sleeps
     * until there is work or a person or program acts, and is not hung
     * however long that takes. Under wait_lock, like the fields above. */
    bool               idle_wait;
    volatile bool      stop_requested;  /* thread_interrupt() was called     */
    /* A signal this thread does not block is pending (proc/signal.c, which
     * writes it under its process's signal lock; thread_signal() sets it
     * and ends a wait of kind 2 with -EINTR). */
    volatile bool      signal_pending;
    struct thread_signals signals;      /* masks and pending signals          */
    /* A kernel thread's terminal (proc/terminal.h): where its console
     * output goes, and the console of the programs it starts; NULL = the
     * real console. Only the kernel tests set it, for a moment, to start
     * a program in a test terminal they hold (no terminal window's shell
     * is a kernel thread: audit 13). A program's threads use their
     * process's instead. */
    struct terminal   *terminal;
    /* block/block.c: > 0 while this thread is inside the driver of a
     * STACKED disk (an encrypted volume) called by the block cache - the
     * driver's own reads and writes of the disk under it come back into
     * the cache. Such requests may pass the cache's hard cap (they pin one
     * block each, and waiting there could deadlock), and are not charged
     * to the resource group again. Only the thread itself touches it. */
    uint32_t           block_nesting;

    /* ---- A program's threads only (proc/process.c, proc/syscall_thread.c) ---- */
    /* The FS segment base the program set for this thread (its thread-
     * local storage, SYS_THREAD THREAD_SET_TLS). Loaded into the CPU every
     * time the thread is switched in (switch_hardware). */
    uint64_t           fs_base;
    /* In its process's list of threads (process->threads, under the
     * process lock) from creation until it leaves the process for good. */
    struct list_node   process_node;
    /* Set (under the process lock) when the thread has left its process:
     * it will never run program code again, its exit_code is final.
     * THREAD_JOIN waits for this, not for THREAD_DEAD: the program may
     * free the thread's stack from this moment on. */
    bool               left_process;
    /* A test or benchmark asked for AES in software on this thread only
     * (lib/aes_xts.h aes_hardware_test_use; K887). */
    bool               aes_software_only;
    /* Where the thread starts in the program (a thread made with
     * THREAD_CREATE; a process's first thread starts from the process's
     * own start fields instead). */
    uint64_t           user_entry;
    uint64_t           user_stack;
    uint64_t           user_argument;
    /* THREAD_CREATE_EX / THREAD_SET_CLEAR_ID: a 32-bit word of the program
     * the kernel zeroes and futex-wakes when the thread ends (0: none). */
    uint64_t           user_clear_id;
    /* ... and, if that word was in shared memory when it was set, the
     * futex's object, offset and the object's serial then (K464, K868;
     * sync/futex.h struct futex_name, no reference held): the wake still
     * reaches a sleeper keyed by the object after the word was unmapped,
     * and never one of another object made later at the same address.
     * NULL: private. */
    const void        *user_clear_object;
    uint64_t           user_clear_offset;
    uint64_t           user_clear_serial;
};

/*
 * Start a new kernel thread running entry(argument). It is runnable
 * immediately. `name` is copied (and shortened if needed).
 * Returns NULL if there isn't enough memory.
 */
struct thread *thread_create(const char *name, thread_entry_t entry, void *argument);

/* The same at another priority (SCHED_PRIORITY_*): background kernel
 * work, and the scheduler's tests. */
struct thread *thread_create_at(const char *name, thread_entry_t entry, void *argument,
                                uint8_t priority);

/*
 * Like thread_create, but the thread belongs to a user process: the
 * scheduler loads the process's address space and FPU state whenever it
 * runs. The thread holds a reference to the process until it has exited
 * (see process_thread_released). Starts immediately.
 */
struct thread *thread_create_for_process(const char *name, thread_entry_t entry,
                                         void *argument, struct process *process);

/*
 * The same in two steps, for a caller that must finish its own bookkeeping
 * (put the thread in its process's list) BEFORE the thread can run - on
 * another CPU it could otherwise start at once. thread_prepare_for_process
 * builds everything and takes the process reference, but doesn't queue the
 * thread; thread_start_prepared queues it; thread_discard_prepared undoes
 * a prepared thread that never started (and releases the creator's handle
 * with it). NULL: out of memory.
 */
struct thread *thread_prepare_for_process(const char *name, thread_entry_t entry,
                                          void *argument, struct process *process,
                                          uint8_t priority);
void thread_start_prepared(struct thread *t);
/* A prepared thread's id, given now if it has none yet (it keeps it when
 * it starts): for a caller that must tell the id before the thread runs
 * (THREAD_CREATE_EX's set_id). */
uint64_t thread_prepared_id(struct thread *t);
void thread_discard_prepared(struct thread *t);

/* Change a thread's priority (SCHED_PRIORITY_*). Takes effect at once: a
 * waiting thread moves to its new level's queue. */
void thread_set_priority(struct thread *t, uint8_t priority);

/* If `t` is running on another CPU right now, interrupt that CPU, so that
 * the thread passes through its return-to-program checks (a kill, a
 * suspend) soon instead of at its next timer tick. */
void thread_kick(struct thread *t);

/* Has `t` finished (THREAD_DEAD)? */
bool thread_finished(struct thread *t);

/*
 * Ask a thread to stop: sets stop_requested and, if the thread is in an
 * interruptible wait, ends that wait with -EINTR. The thread itself acts
 * on the request (user threads: before returning to the program).
 */
void thread_interrupt(struct thread *t);

/*
 * A signal is pending for `t` (proc/signal.c, holding its process's
 * signal lock): sets signal_pending and, if `t` is in a wait that signals
 * may end (wait_queue_wait_interruptible), ends it with -EINTR; if it runs
 * on another CPU, that CPU is interrupted so the signal is delivered soon.
 */
void thread_signal(struct thread *t);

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

/* Sleep for at least `nanoseconds`; woken by a one-shot timer event at the
 * deadline where the CPU has them (else at the next tick after it). */
void thread_sleep_ns(uint64_t nanoseconds);

/* CPU time `t` has used, in ns, including the part of its current turn
 * if it is running right now. `t` must stay valid (a reference, or the
 * lock that keeps it in a list). */
uint64_t thread_cpu_time_ns(const struct thread *t);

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

/* Does switching to t load its program's address space? Not for a kernel
 * thread, nor for a thread that has left its program (audit 7, K961: the
 * program's space may be freed under it). */
bool sched_thread_loads_program_space(const struct thread *t);

/* Turn the code that is running now (kmain, on its boot stack) into the
 * first thread, and create the idle thread. Interrupts must be off. */
void sched_init(uint8_t *boot_stack, size_t boot_stack_pages);
bool sched_started(void);

/* Called by the PIT's interrupt on every tick (and by every CPU's tick
 * with several): wakes threads whose deadline came (and, with one CPU,
 * does sched_local_tick too). */
void sched_tick(void);

/* The precise timer events (drivers/timer.c): the earliest deadline of
 * the threads asleep on CPU `index` (UINT64_MAX: none), read without a
 * lock; and "wake everyone whose deadline is <= now_ns", on any CPU. */
uint64_t sched_next_wake_ns(uint32_t index);
void sched_wake_due(uint64_t now_ns);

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
    uint64_t          cpu_ns;           /* the same, in ns */
    size_t            stack_size;
    size_t            stack_used;       /* deepest the stack has ever been */
};

/* Copy information about up to `max` threads; returns how many. */
size_t thread_snapshot(struct thread_info *out, size_t max);

/* The kernel's own threads, for a task manager (K145, SYS_STATS
 * STATS_THREADS): every live thread that runs no program, without the
 * processors' idle threads (their time is idle time, not the kernel's
 * work). Cheap: no stack scan. */
struct kernel_thread_info {
    uint64_t          id;
    char              name[THREAD_NAME_MAX];
    enum thread_state state;
    int32_t           cpu;              /* where it runs now, -1 if not running */
    uint64_t          cpu_ns;           /* CPU time charged so far              */
    bool              idle_wait;        /* waits for work (K126)                */
};
/* Copy up to `max` of them (in the order they were made); returns how
 * many were copied. *total (may be NULL) gets how many there are. */
size_t thread_kernel_snapshot(struct kernel_thread_info *out, size_t max, size_t *total);

/* The kernel's own threads' wake-ups (the power kit, HWINFO_WAKEUPS):
 * the same threads as thread_kernel_snapshot. Copies up to `max`;
 * returns how many; *total (may be NULL) how many there are. */
struct kernel_thread_wakeups {
    uint64_t id;
    char     name[THREAD_NAME_MAX];
    uint64_t wakeups, timer_wakeups;
};
size_t thread_kernel_wakeups(struct kernel_thread_wakeups *out, size_t max, size_t *total);

/* The busy time of every scheduling CPU together (ns, its idle thread's
 * time left out), as sched_get_stats counts it - for the power kit's
 * per-program estimate. */
uint64_t sched_busy_ns(void);

/* The threads that wait right now, for the kernel watchdog
 * (drivers/sensors/watchdog.c): which wait, of which kind. Cheap enough
 * for once a second - no stack scan. */
struct thread_wait_info {
    uint64_t  id;
    char      name[THREAD_NAME_MAX];
    char      wait[32];                 /* the wait queue's name, or ""   */
    uintptr_t queue;                    /* which wait queue (0: none)     */
    uint64_t  cpu_ns;                   /* CPU time charged so far        */
    uint8_t   interruptible;            /* 0: nothing ends it but a wake  */
    bool      has_deadline;             /* it times out by itself         */
    bool      idle;                     /* an idle wait (K126)            */
    bool      kernel;                   /* a kernel thread (no program)   */
};

/* Copy up to `max` BLOCKED threads; returns how many. */
size_t thread_wait_snapshot(struct thread_wait_info *out, size_t max);

struct sched_stats {
    uint64_t threads;
    uint64_t context_switches;
    uint32_t cpus;              /* CPUs scheduling threads */
    uint64_t idle_ms;           /* CPU time with nothing to do, all CPUs */
    uint64_t total_ms;          /* CPU time since each CPU started, all CPUs */
    uint64_t kicks_saved;       /* interrupts not sent: the CPU had been
                                   told to switch already (K868)        */
};
void sched_get_stats(struct sched_stats *out);
uint64_t sched_kicks_saved(void);
/* For the tests: tell CPU `index` (another one) to switch, as a wake-up
 * onto its queue does (the interrupt only if it wasn't told already). */
void sched_test_kick_to_switch(uint32_t index);
/*
 * Thread descriptors that exist right now, counting threads that have
 * finished but are not completely cleaned up yet (stack and descriptor
 * not yet freed). Leak tests wait for it to return to where it was, so
 * they measure memory only after every thread they caused is truly gone.
 */
uint64_t sched_thread_descriptors(void);
/* Of them, threads that have ended and are still being cleaned up. */
uint64_t sched_dead_threads(void);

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
     * "busy now" from the difference between two samples). Clock time
     * (K80): total = the time since it started scheduling, idle = the part
     * its idle thread ran; in ns, and in ms for the ABI's "ticks" (1 ms). */
    uint64_t total_ns;
    uint64_t idle_ns;
    uint64_t total_ticks;               /* total_ns in ms                */
    uint64_t idle_ticks;                /* idle_ns in ms (<= total_ticks) */
    uint64_t online_ms;                 /* uptime when it started           */
    /* The run queue (sched.c): threads waiting there now, their weight
     * plus the running one's, and threads taken by other CPUs from it
     * (steal: by an idle CPU; pull: by the periodic balancing). */
    uint32_t ready;
    uint32_t load;
    uint64_t stolen;
    uint64_t pulled;
};
/* Copy information about up to `max` scheduling CPUs; returns how many. */
size_t sched_cpu_snapshot(struct cpu_sched_info *out, size_t max);

#endif
