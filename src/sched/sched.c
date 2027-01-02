/*
 * sched.c - threads and the scheduler. Read thread.h and wait.h first.
 *
 * HOW THE PIECES FIT
 *   run queues   one per CPU (struct run_queue, below): the READY threads
 *                that CPU will run, one FIFO per priority level, its own
 *                lock, its CPU-time counters and the timer list of the
 *                threads that went to sleep on it
 *   wait queues  BLOCKED threads, each on the queue of what it waits for
 *                (wait.h); with a deadline also on its CPU's timer list,
 *                sorted, so a timer only looks at the front
 *   all_threads  every thread that exists (for `ps`)
 *   per CPU      (percpu.h) the thread running there (`current`), its idle
 *                thread, the thread it just left, whose FPU registers it
 *                holds
 *
 * schedule_locked() is the only place that switches threads. It is reached
 * in three ways:
 *   - VOLUNTARILY: a thread blocks (wait_queue_wait), yields or exits
 *   - PREEMPTION: at the end of an interrupt (sched_irq_exit), if the
 *     timer decided the time slice is over, or a woken thread should run
 *   - POSTPONED PREEMPTION: when a spinlock is released (see preempt.h)
 *
 * ONE RUN QUEUE PER CPU (debt K4, v0.3)
 * Until v0.3 every CPU took threads from one shared set of queues under
 * one lock, and every switch, wake-up and tick on any CPU waited for it -
 * fine for 4 CPUs, a queue at the door for the Legion's 12. Now each CPU
 * picks from its own queues under its own lock, so switching threads on
 * one CPU never waits for another. What remains is deciding WHERE a
 * thread goes:
 *   - a NEW thread: an idle CPU (this one first), else the least loaded
 *   - a WOKEN thread: the CPU it last ran on if that is idle (its data
 *     may still be in that CPU's caches), else any idle CPU, else the
 *     less loaded of "where it ran" and "where the waker runs". A thread
 *     whose registers are still being saved on its old CPU (on_cpu) goes
 *     back there: see "WAKING A THREAD THAT IS STILL LEAVING".
 *   - an idle CPU STEALS: when its own queues are empty, schedule_locked
 *     takes a waiting thread from another CPU's queues. An idle CPU's
 *     tick is stopped (TICKLESS IDLE, drivers/timer.c), so a busy CPU
 *     with threads waiting in its queue kicks one at its own tick
 *     (wake_tickless_helper).
 *   - BALANCING: every BALANCE_TICKS ticks a CPU compares its LOAD with
 *     the busiest CPU's and pulls one waiting thread over if that makes
 *     the two more even (balance_pull). The load is the sum of the
 *     priority WEIGHTS (below) of its ready and running threads, so a CPU
 *     with one high-priority thread counts as busy as one with two normal
 *     ones. A thread is only moved if it lowers the larger of the two
 *     loads, so threads never bounce back and forth. A CPU whose tick
 *     has not come for STUCK_NS is the exception: its waiting threads
 *     are pulled away regardless (under emulation the host may not run a
 *     virtual CPU for a long time).
 * A CPU that gets a thread while it idles is woken with an inter-processor
 * interrupt (smp_kick); one running a lower priority is told to switch.
 *
 * THE LOCKS, AND THEIR ORDER
 *   caller's lock  (a port's, a mutex's, poll_lock...) - held when it calls
 *                  wait_queue_wait() or wakes a queue
 *   wait_lock      every wait queue's list of waiters, every BLOCKED
 *                  thread's wait fields (waiting_on, wake_ns, wait_result),
 *                  the CPUs' timer lists, and the step out of BLOCKED (and
 *                  into DEAD). One lock for all of it: a wake-up must find
 *                  the thread on its queue and on its timer list at once.
 *   run_queue.lock one per CPU: that CPU's queues, the state of the threads
 *                  in them or running there (READY <-> RUNNING), its CPU
 *                  time counters, and its `current`
 *   threads_lock   all_threads, thread_count, next_thread_id
 * The order is always left to right: caller's lock, wait_lock, run queue
 * lock(s), and threads_lock alone (thread_wait_snapshot takes wait_lock,
 * then threads_lock, with no run queue lock: the same order). Two run
 * queue locks are never waited for at once: the second one is only TRIED
 * (rq_trylock), and on failure the steal or pull is simply skipped - so
 * their order can't deadlock.
 * Nothing that holds a run queue lock ever takes wait_lock. All of them
 * are taken with interrupts off.
 * In the code they are sched_wait_lock and sched_threads_lock, shared
 * with sched_report.c (statistics and snapshots) through
 * sched_internal.h, as are the run queues, the thread list and the
 * counters; everything else here stays static.
 *
 * THE RUN QUEUE LOCK IS HANDED ACROSS THE SWITCH
 * Thread A, preempted on CPU 0, is put back on CPU 0's queue - but its
 * registers are only saved a few instructions LATER, inside
 * context_switch. If CPU 1 stole A in between, it would resume A from
 * stale registers, on the stack CPU 0 is still using. So CPU 0's queue
 * lock stays held through context_switch: the old thread takes it, the
 * NEW thread (on the same CPU) releases it in finish_switch(), when A's
 * registers are safely stored. Nobody can take A from that queue before.
 *
 *    thread A (CPU 0)                    thread B (CPU 0)
 *    lock(CPU 0's queue)
 *    put A on the queue, pick B
 *    context_switch ---- registers ---->  finish_switch:
 *                         saved            A->on_cpu = false
 *                                          unlock(CPU 0's queue)
 *
 * WAKING A THREAD THAT IS STILL LEAVING
 * A thread that blocks marks itself BLOCKED (under wait_lock), takes its
 * CPU's queue lock and only then lets go of wait_lock and switches. A
 * waker on another CPU can see it BLOCKED before its registers are saved.
 * Such a thread still has on_cpu set, and is put on the queue of the CPU
 * it is leaving: that queue's lock is held until the switch is over, so
 * the thread is not picked a moment too early. on_cpu is cleared with
 * release order after the registers are stored, and read with acquire
 * order, so "on_cpu false" means "its registers are in memory".
 *
 * SHARING BETWEEN THE LEVELS (priorities, thread.h)
 * A plain "always run the highest level first" would let one busy high-
 * priority program starve everything else - and an idle-priority thread
 * would never run on a loaded machine. Instead the levels share each CPU
 * by WEIGHT, with "stride scheduling": each run queue has a counter per
 * level, its PASS. Whenever a thread of level L leaves its CPU, L's pass
 * grows by its STRIDE = BIG / weight(L) for each full time slice the
 * thread ran, in proportion for part of one (measured with the clock, so
 * a thread that blocks after 50 us pays for 50 us, not for a whole turn).
 * The next turn goes to the non-empty level with the SMALLEST pass. A
 * level with twice the weight grows half as fast, so over time it gets
 * twice the CPU time, and every waiting level's pass is eventually the
 * smallest. Weights: idle 1, low 4, normal 16, high 32.
 * A level that was empty can't save up turns: when it gets a thread
 * again, its pass is moved up to the current "time", so it competes from
 * now on, it doesn't get a burst. The current time is the pass of the
 * last turn given - plus what the thread running now has used since, at
 * its level's stride (G2b, from an outside review): a thread that runs
 * alone is charged only when it leaves the CPU, so without that a level
 * joining after a long lone run (charged up to STRIDE_CAP_NS at once)
 * started up to a second of CPU time behind and had the CPU to itself
 * until it caught up. The running thread's part is read from the CPU's
 * last tick (rq_pass_now), so it is exact to a tick and needs no clock.
 * Within one level threads take turns in order (round robin). Across CPUs
 * the shares hold because balancing evens out the WEIGHT on each CPU.
 * A thread woken at a level above what its CPU is running makes that CPU
 * switch at once, so a high-priority thread waiting for a key doesn't
 * wait for someone else's time slice to end.
 *
 * CPU TIME (debt K80, v0.3)
 * CPU time used to be counted in tick interrupts: each tick charged 1 ms
 * to whatever ran. A virtual CPU that lost interrupts under-reported, and
 * a thread that always slept just before the tick never paid. Now every
 * switch reads the clock (timer_uptime_ns) and charges the time since the
 * last switch on that CPU to the thread that ran, and to the CPU's busy
 * or idle total, and to its level's pass (stride sharing, above). A
 * reader adds the current turn (now - switched_at) for a
 * running thread. The counters of a CPU change only on that CPU, under
 * its queue lock, inside a sequence count (acct_seq) so that readers on
 * other CPUs can take a consistent picture without the lock. Time spent
 * in interrupts is charged to the thread they interrupted, as before.
 *
 * PRECISE SLEEPS (v0.3)
 * Deadlines are in nanoseconds of the clock. A thread with a deadline is
 * put on the timer list of the CPU it blocks on, and if it is the new
 * front, that CPU's one-shot timer is armed for it (timer_event_request,
 * drivers/timer.c). The timer's interrupt wakes it (sched_wake_due). As a
 * safety net every tick, on every CPU, looks at the front of EVERY CPU's
 * list, so a sleeper on a CPU that stopped taking interrupts (a virtual
 * CPU the host didn't run) is still woken by the others' ticks.
 *
 * TICKLESS IDLE (v0.4, K203)
 * An idle CPU stops its tick (timer_nohz_enter, in the idle loop) and
 * its timer is armed for its next real event: the front of its timer
 * list, or its stretched tick once a second. Every deadline is on the
 * list of the CPU where its thread blocked, added by that CPU itself,
 * so no other CPU ever needs to move an idle CPU's event earlier. What
 * idle CPUs used to notice at their tick now comes to them: a thread
 * made ready on an idle CPU brings a reschedule IPI (notify_cpu, as
 * before), a busy CPU with waiting threads kicks an idle one
 * (wake_tickless_helper). Leaving the idle thread restarts the tick
 * (timer_nohz_exit, in account_previous). CPU time needs nothing: it
 * was already measured with the clock, not counted in ticks.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "arch/x86_64/spec.h"
#include "sched/thread.h"
#include "arch/x86_64/cpu_idle.h"
#include "sched/wait.h"
#include "sched/preempt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/probe.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "arch/x86_64/user_mode.h"
#include "proc/process.h"
#include "sched/rgroup.h"
#include "drivers/sensors/watchdog.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/kprintf.h"
#include "sched/sched_internal.h"

/* In context_switch.asm. */
void context_switch(uint64_t *save_rsp, uint64_t load_rsp);

/* In smp.c: called once a CPU schedules threads. */
void smp_cpu_online(struct cpu *c);

#define THREAD_MAGIC      0x5448524541444f4bull   /* "THREADOK" */
#define THREAD_DEAD_MAGIC 0x4445414454485244ull   /* freed descriptor */

/* Stride scheduling between the levels (see "SHARING BETWEEN THE LEVELS").
 * STRIDE_BIG / weight is exact for every weight (all are powers of two).
 * A pass grows by at most STRIDE_BIG per slice-length of CPU time (one
 * charge is capped at STRIDE_CAP_NS), so 64-bit passes never wrap. */
#define STRIDE_BIG (1u << 20)
#define STRIDE_SLICE_NS ((uint64_t)SCHED_SLICE_MS * NS_PER_MS)
#define STRIDE_CAP_NS   (1000ull * NS_PER_MS)
static const uint32_t level_weight[SCHED_PRIORITY_LEVELS] = { 1, 4, 16, 32 };

/* How often (in ticks) a busy CPU looks for a better balance. Each CPU
 * starts at a different point of the period, so they don't all look at
 * the same moment. */
#define BALANCE_TICKS 8

/* A CPU whose tick has not come for this long is STUCK (a virtual CPU the
 * host is not running, or one with interrupts held off): its waiting
 * threads are pulled by others whatever the weights (balance_pull). */
#define STUCK_NS (30ull * NS_PER_MS)

struct run_queue sched_run_queues[MAX_CPUS];

/* See "THE LOCKS". All taken with the raw_ functions: they are held with
 * interrupts off, so preemption is impossible anyway, and a run queue's
 * lock is released by a different thread than the one that took it - the
 * per-CPU preemption counter must not count them. */
struct spinlock sched_wait_lock = SPINLOCK_INIT("scheduler wait");
struct spinlock sched_threads_lock = SPINLOCK_INIT("thread list");

struct list_node sched_all_threads = LIST_INIT(sched_all_threads);  /* threads_lock */
static uint64_t next_thread_id = 1;                            /* threads_lock */
uint64_t sched_thread_count;                                  /* threads_lock */
uint64_t sched_context_switches;                              /* atomic */
/* Thread descriptors allocated and not yet freed - unlike thread_count,
 * which drops as soon as a thread is off the list, this one drops only
 * when the very last piece (the descriptor, freed after the stack) is
 * gone. Atomic: descriptors are freed outside every lock. */
uint64_t sched_descriptors_live;
/* Of them, threads that have ended but whose descriptor (and, for a
 * program's thread, its process's clean-up) is not freed yet. Leak tests
 * wait for 0 before they count (sched_dead_threads). */
uint64_t sched_descriptors_dead;

/* The CPUs that run their idle thread right now (a hint for choosing a
 * CPU; the truth is each CPU's `current`, under its queue lock). */
static volatile uint64_t idle_cpus;

volatile bool sched_running;             /* has sched_init() run?       */
static uint32_t slice_ticks;

/* --------------------------------------------------------------------------
 * Small helpers and sanity checks
 * -------------------------------------------------------------------------- */

static inline void assert_irqs_off(void)
{
    KASSERT(!interrupts_enabled());
}

__attribute__((noreturn)) void preempt_count_underflow(void)
{
    panic("preempt_count underflow: a spinlock was released that wasn't held");
}

/* A damaged thread descriptor means memory corruption: stop immediately,
 * before the scheduler jumps to a garbage stack pointer. */
static void check_thread(const struct thread *t)
{
    if (t->magic != THREAD_MAGIC)
        panic("scheduler: thread descriptor %p is corrupted (magic %lx)",
              (const void *)t, t->magic);
}

/* When a thread is switched out, its stack pointer must be inside its own
 * stack. If not, something overwrote it or it ran off its stack. */
static void check_saved_stack(const struct thread *t)
{
    uint64_t low = (uint64_t)t->stack;
    uint64_t high = low + t->stack_pages * PAGE_SIZE;
    if (t->saved_rsp < low || t->saved_rsp >= high)
        panic("scheduler: thread '%s' has stack pointer %lx outside its stack %lx-%lx",
              t->name, t->saved_rsp, low, high);
}



/* This CPU's run queue (interrupts off, or the answer may be stale). */
static inline struct run_queue *this_rq(void)
{
    return rq_of(this_cpu_index());
}

/* Take a second run queue lock only if it is free right now (see "THE
 * LOCKS": two queue locks are never waited for at once). Raw, like every
 * scheduler lock. */
static bool rq_trylock(struct run_queue *rq)
{
    return raw_spin_trylock(&rq->lock);
}

static inline uint32_t weight_of(const struct thread *t)
{
    return level_weight[t->priority];
}


bool sched_started(void)
{
    return sched_running;
}

struct thread *thread_current(void)
{
    /* One instruction (percpu.h): correct even if the caller is moved to
     * another CPU right before or after it. */
    return this_cpu_current();
}

/*
 * Is `t` readable and does it look like a thread? Crash reports call this
 * with whatever `current` holds, which after memory damage may point at an
 * unmapped page; a plain `t->magic` read would then fault inside the panic
 * path and lose the original report. probe_read_u64 turns that fault into
 * an error return instead.
 */
static bool thread_pointer_plausible(const struct thread *t)
{
    uint64_t magic = 0;
    if (t == NULL || ((uintptr_t)t & 7) != 0)
        return false;
    if (probe_read_u64(&t->magic, &magic) != 0 || magic != THREAD_MAGIC)
        return false;
    /* The name is read as text by the caller: make sure it is mapped too
     * (it lies within the same small structure, but check its last word). */
    uint64_t ignored;
    return probe_read_u64((const uint8_t *)t->name + sizeof t->name - 8, &ignored) == 0;
}

struct thread *thread_current_checked(void)
{
    struct thread *t = this_cpu_current();
    if (!sched_running || !thread_pointer_plausible(t))
        return NULL;
    return t;
}

const char *thread_current_name(void)
{
    /* Used by crash reports: must work even if `current` is damaged. */
    struct thread *t = thread_current_checked();
    return t != NULL ? t->name : "(none)";
}

const char *thread_state_name(enum thread_state state)
{
    switch (state) {
    case THREAD_READY:   return "ready";
    case THREAD_RUNNING: return "running";
    case THREAD_BLOCKED: return "blocked";
    case THREAD_DEAD:    return "dead";
    }
    return "?";
}

bool sched_may_block(void)
{
    return sched_running && !in_interrupt() && interrupts_enabled() && this_cpu_preempt_count() == 0;
}

void sched_assert_may_block(void)
{
    if (!sched_running)
        panic("cannot block before the scheduler has started");
    if (in_interrupt())
        panic("cannot block inside an interrupt handler");
    if (!interrupts_enabled())
        panic("thread '%s' tried to block with interrupts disabled", thread_current_name());
    if (this_cpu_preempt_count() != 0)
        panic("thread '%s' tried to block while holding a spinlock", thread_current_name());
}

/* --------------------------------------------------------------------------
 * One run queue (its lock held)
 * -------------------------------------------------------------------------- */

/* What `ran_ns` of CPU time adds to level `level`'s pass (capped). */
uint64_t sched_stride_charge(uint8_t level, uint64_t ran_ns)
{
    KASSERT(level < SCHED_PRIORITY_LEVELS);
    if (ran_ns > STRIDE_CAP_NS)
        ran_ns = STRIDE_CAP_NS;
    return ran_ns * (STRIDE_BIG / level_weight[level]) / STRIDE_SLICE_NS;
}

/* The rule of rq_pass_now as a pure function, so the scheduler's tests
 * can run the real arithmetic on a model queue (K453): the current time
 * is the pass of the last turn given, or - if larger - the running
 * level's pass plus what its thread has run since its turn began.
 * running_level == SCHED_PRIORITY_LEVELS: nothing (or the idle thread)
 * runs. */
uint64_t sched_join_pass(uint64_t pass_now, uint8_t running_level, uint64_t running_pass,
                         uint64_t ran_ns)
{
    if (running_level >= SCHED_PRIORITY_LEVELS)
        return pass_now;
    uint64_t running_now = running_pass + sched_stride_charge(running_level, ran_ns);
    return running_now > pass_now ? running_now : pass_now;
}

/* rq_pop's choice as a pure function: among the levels whose bit is set
 * in `ready`, the one with the smallest pass, on a tie the higher level.
 * -1 if none is ready. */
int sched_stride_pick(const uint64_t pass[SCHED_PRIORITY_LEVELS], uint32_t ready)
{
    int best = -1;
    for (int level = SCHED_PRIORITY_LEVELS - 1; level >= 0; level--) {
        if (!(ready & (1u << level)))
            continue;
        if (best < 0 || pass[level] < pass[best])
            best = level;
    }
    return best;
}

/*
 * The current "time" of rq (locked), for a level that joins (SHARING
 * BETWEEN THE LEVELS): the pass of the last turn given, or - if larger -
 * the running thread's level's pass with what that thread has used so
 * far, up to its CPU's last tick, charged as its switch will charge it.
 * c->current and switched_at_ns change only under rq's lock.
 */
static uint64_t rq_pass_now(struct run_queue *rq)
{
    uint64_t pass = rq->pass_now;
    struct cpu *c = cpu_at(rq->index);
    const struct thread *running = c != NULL ? c->current : NULL;
    if (running == NULL || running == c->idle || running->priority >= SCHED_PRIORITY_LEVELS)
        return pass;
    uint64_t tick = __atomic_load_n(&rq->last_tick_ns, __ATOMIC_RELAXED);
    uint64_t ran = tick > rq->switched_at_ns ? tick - rq->switched_at_ns : 0;
    return sched_join_pass(pass, running->priority, rq->level_pass[running->priority], ran);
}

static void rq_push(struct run_queue *rq, struct thread *t)
{
    KASSERT(t->priority < SCHED_PRIORITY_LEVELS);
    struct list_node *queue = &rq->levels[t->priority];
    /* An empty level joins at the current time: no saved-up turns. */
    if (list_empty(queue)) {
        uint64_t now = rq_pass_now(rq);
        if (rq->level_pass[t->priority] < now)
            rq->level_pass[t->priority] = now;
    }
    list_push_back(queue, &t->run_node);
    t->cpu = (int32_t)rq->index;
    __atomic_store_n(&rq->ready, rq->ready + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&rq->ready_weight, rq->ready_weight + weight_of(t), __ATOMIC_RELAXED);
}

/* Take `t` (which is in rq's queues) out. */
static void rq_remove(struct run_queue *rq, struct thread *t)
{
    KASSERT(list_node_linked(&t->run_node) && t->cpu == (int32_t)rq->index);
    list_remove(&t->run_node);
    __atomic_store_n(&rq->ready, rq->ready - 1, __ATOMIC_RELAXED);
    __atomic_store_n(&rq->ready_weight, rq->ready_weight - weight_of(t), __ATOMIC_RELAXED);
}

/* The next thread to run: the front of the non-empty level with the
 * smallest pass (on a tie the higher level), whose pass then moves on by
 * its stride. NULL if nothing is ready. */
static struct thread *rq_pop(struct run_queue *rq)
{
    uint32_t ready = 0;
    for (int level = 0; level < SCHED_PRIORITY_LEVELS; level++)
        if (!list_empty(&rq->levels[level]))
            ready |= 1u << level;
    int best = sched_stride_pick(rq->level_pass, ready);
    if (best < 0)
        return NULL;
    struct thread *t = list_entry(rq->levels[best].next, struct thread, run_node);
    rq_remove(rq, t);
    rq->pass_now = rq->level_pass[best];
    return t;
}

/* Charge the level of `t`, which ran for `ran_ns` on rq's CPU, for that
 * time (rq locked). A level that has no thread waiting here (the thread
 * came by stealing) first joins at the current time, as in rq_push. At
 * least 1 is charged, so a thread that gives up the CPU at once still
 * moves its level on. */
static void charge_level(struct run_queue *rq, const struct thread *t, uint64_t ran_ns)
{
    uint8_t level = t->priority;
    if (level >= SCHED_PRIORITY_LEVELS)
        return;
    if (list_empty(&rq->levels[level]) && rq->level_pass[level] < rq->pass_now)
        rq->level_pass[level] = rq->pass_now;
    uint64_t charge = sched_stride_charge(level, ran_ns);
    rq->level_pass[level] += charge ? charge : 1;
}

/*
 * Tell CPU `index` (not this one) that a switch is due: its need_resched,
 * and an interrupt so it acts now. If need_resched was set already, the
 * interrupt is skipped (K868): whoever set it sent one that has not been
 * taken yet (the CPU clears the flag only in schedule_locked, under its
 * queue's lock, and then looks at the queue afresh), or the CPU set it
 * itself and switches at the end of its interrupt or at preempt_enable.
 * Either way it will look at its queue after this - a second interrupt
 * only cost it an entry and an exit. Counted: sched_stats.kicks_saved.
 * Unless the interrupt that went with the flag could not be sent (the
 * sender's ICR stayed busy, lapic_send_ipi): then the CPU owes one
 * (kick_owed), and the next kick sends it - otherwise an idle CPU with
 * its tick stopped could sleep on with the flag set, every later kick
 * skipped. Two kickers at once send two at worst; an owed kick stays
 * owed until one gets through.
 */
static uint64_t kicks_saved;

static void kick_to_switch(struct cpu *c, uint32_t index)
{
    if (__atomic_exchange_n(&c->need_resched, 1, __ATOMIC_ACQ_REL) != 0 &&
        __atomic_load_n(&c->kick_owed, __ATOMIC_ACQUIRE) == 0) {
        __atomic_add_fetch(&kicks_saved, 1, __ATOMIC_RELAXED);
        return;
    }
    __atomic_store_n(&c->kick_owed, 0, __ATOMIC_RELAXED);
    if (!smp_kick(index))
        __atomic_store_n(&c->kick_owed, 1, __ATOMIC_RELEASE);
}

uint64_t sched_kicks_saved(void)
{
    return __atomic_load_n(&kicks_saved, __ATOMIC_RELAXED);
}

void sched_test_kick_to_switch(uint32_t index)
{
    struct cpu *c = cpu_at(index);
    KASSERT(c != NULL && index != this_cpu_index());
    kick_to_switch(c, index);
}

/* `t` was just put on rq's queue: make its CPU notice (rq locked). A CPU
 * that idles is woken; one that runs a lower level is told to switch now
 * rather than at the end of its slice (the switch still goes through the
 * levels' passes, so this can't starve anyone; it only shortens the
 * wait). Otherwise the thread waits for a slice to end. */
static void notify_cpu(struct run_queue *rq, const struct thread *t)
{
    struct cpu *c = cpu_at(rq->index);
    if (c == NULL || c->current == NULL)
        return;
    bool idles = c->current == c->idle;
    if (!idles && t->priority <= c->current->priority)
        return;
    if (idles) {
        __atomic_and_fetch(&idle_cpus, ~cpu_bit(rq->index), __ATOMIC_RELAXED);
        /* Its tick may be stopped (tickless idle) for up to a second: the
         * STUCK test in balance_pull counts from this kick instead. */
        if (rq->index != this_cpu_index())
            __atomic_store_n(&rq->last_tick_ns, timer_uptime_ns(), __ATOMIC_RELAXED);
    }
    if (rq->index == this_cpu_index()) {
        this_cpu_set_need_resched(true);    /* at the end of the interrupt, or soon */
        return;
    }
    kick_to_switch(c, rq->index);
}

/* Put READY thread `t`, in no queue, on CPU `target`'s queue. */
static void enqueue_on(struct thread *t, uint32_t target)
{
    struct run_queue *rq = rq_of(target);
    raw_spin_lock(&rq->lock);
    t->state = THREAD_READY;
    rq_push(rq, t);
    notify_cpu(rq, t);
    raw_spin_unlock(&rq->lock);
}

/* Is CPU `index` online and scheduling? */
static inline bool cpu_usable(uint32_t index, uint64_t online)
{
    return index < MAX_CPUS && (online & cpu_bit(index)) != 0;
}

/* Of the idle CPUs in `idle`, the first one after `after` (round robin, so
 * that wake-ups spread). */
static uint32_t pick_idle(uint64_t idle, uint32_t after)
{
    uint32_t start = (after + 1) % MAX_CPUS;
    uint64_t rotated = start == 0 ? idle : (idle >> start) | (idle << (MAX_CPUS - start));
    return (start + (uint32_t)__builtin_ctzll(rotated)) % MAX_CPUS;
}

/* Where a new thread starts: an idle CPU (this one first), else the least
 * loaded (this one on a tie). */
static uint32_t cpu_for_new(void)
{
    uint64_t online = smp_online_cpus();
    uint32_t me = this_cpu_index();
    uint64_t idle = __atomic_load_n(&idle_cpus, __ATOMIC_RELAXED) & online;
    if (idle & cpu_bit(me))
        return me;
    if (idle)
        return pick_idle(idle, me);
    uint32_t best = me;
    uint32_t best_load = rq_load(rq_of(me));
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        if (!cpu_usable(i, online) || i == me)
            continue;
        uint32_t load = rq_load(rq_of(i));
        if (load < best_load) {
            best = i;
            best_load = load;
        }
    }
    return best;
}

/* Where a woken thread goes ("ONE RUN QUEUE PER CPU" above). */
static uint32_t cpu_for_woken(const struct thread *t)
{
    uint64_t online = smp_online_cpus();
    uint32_t me = this_cpu_index();
    if (t->cpu < 0 || !cpu_usable((uint32_t)t->cpu, online))
        return me;
    uint32_t previous = (uint32_t)t->cpu;
    if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE))
        return previous;                /* still leaving it: see above */
    uint64_t idle = __atomic_load_n(&idle_cpus, __ATOMIC_RELAXED) & online;
    if (idle & cpu_bit(previous))
        return previous;
    if (idle & cpu_bit(me))
        return me;
    if (idle)
        return pick_idle(idle, previous);
    /* Everybody is busy. A thread above what one of the two runs goes
     * there (it will run at once); else to the less loaded one. What a
     * CPU runs is read from its run queue's running_weight (the weight of
     * its level, published at every switch), never through its `current`:
     * without that CPU's queue lock, the thread there may end and be
     * freed while we look (G2). Weights grow with the level. */
    uint32_t previous_weight = __atomic_load_n(&rq_of(previous)->running_weight,
                                               __ATOMIC_RELAXED);
    uint32_t my_weight = __atomic_load_n(&rq_of(me)->running_weight, __ATOMIC_RELAXED);
    if (weight_of(t) > previous_weight && previous_weight <= my_weight)
        return previous;
    if (weight_of(t) > my_weight)
        return me;
    return rq_load(rq_of(me)) < rq_load(rq_of(previous)) ? me : previous;
}

/* --------------------------------------------------------------------------
 * Timer lists (wait_lock held)
 * -------------------------------------------------------------------------- */

static void update_next_wake(struct run_queue *rq)
{
    uint64_t wake = list_empty(&rq->sleepers)
        ? UINT64_MAX
        : list_entry(rq->sleepers.next, struct thread, sleep_node)->wake_ns;
    __atomic_store_n(&rq->next_wake_ns, wake, __ATOMIC_RELEASE);
}

/* Put the running thread on this CPU's timer list, sorted; threads with
 * equal deadlines stay in arrival order (fair). Arms the one-shot timer
 * if it is the new front. */
static void add_sleeper(struct thread *t, uint64_t deadline_ns)
{
    struct run_queue *rq = this_rq();
    t->wake_ns = deadline_ns;
    struct list_node *position = &rq->sleepers;     /* default: at the end */
    list_for_each(node, &rq->sleepers) {
        if (list_entry(node, struct thread, sleep_node)->wake_ns > deadline_ns) {
            position = node;
            break;
        }
    }
    list_insert_before(position, &t->sleep_node);
    bool front = rq->sleepers.next == &t->sleep_node;
    update_next_wake(rq);
    if (front)
        timer_event_request(deadline_ns);
}

/* --------------------------------------------------------------------------
 * The core: making threads ready, and switching
 * -------------------------------------------------------------------------- */

/* SYNC WAKE-UPS (wait_queue_wake_one_sync, K364): where a thread woken by
 * a waker that is about to wait itself goes - the waker's own CPU, which
 * the waker is just leaving: no IPI, no CPU leaving its idle sleep, the
 * caches warm with what the two share. A thread still leaving its old
 * CPU (on_cpu) must still go back there (see above). */
static uint32_t cpu_for_sync(const struct thread *t)
{
    if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) && t->cpu >= 0)
        return (uint32_t)t->cpu;
    return this_cpu_index();
}

/* A blocked thread becomes ready (woken up, timed out or interrupted).
 * wait_lock held. `sync`: see SYNC WAKE-UPS. */
static void make_ready_where(struct thread *t, int wait_result, bool sync);

static void make_ready(struct thread *t, int wait_result)
{
    make_ready_where(t, wait_result, false);
}

static void make_ready_where(struct thread *t, int wait_result, bool sync)
{
    KASSERT(spin_is_locked(&sched_wait_lock));
    check_thread(t);
    KASSERT(t->state == THREAD_BLOCKED);
    KASSERT(t->cpu >= 0 && t->cpu < MAX_CPUS);

    list_remove(&t->run_node);          /* off its wait queue, if any    */
    if (list_node_linked(&t->sleep_node)) {
        list_remove(&t->sleep_node);    /* off its CPU's timer list      */
        update_next_wake(rq_of((uint32_t)t->cpu));
    }
    t->waiting_on = NULL;
    t->wait_result = wait_result;
    /* The power kit's wake-up counts (thread.h): the wait lock is held,
     * readers load them without it. */
    __atomic_store_n(&t->wakeups, t->wakeups + 1, __ATOMIC_RELAXED);
    if (wait_result == -ETIMEDOUT)
        __atomic_store_n(&t->timer_wakeups, t->timer_wakeups + 1, __ATOMIC_RELAXED);
    enqueue_on(t, sync ? cpu_for_sync(t) : cpu_for_woken(t));
}

static void free_descriptor(struct thread *t)
{
    bool died = t->state == THREAD_DEAD;
    t->magic = THREAD_DEAD_MAGIC;       /* a later use is caught by check_thread */
    kfree(t);
    if (died)
        __atomic_sub_fetch(&sched_descriptors_dead, 1, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&sched_descriptors_live, 1, __ATOMIC_RELEASE);
}

/* Drop one reference. Atomic: the two holders (the thread being alive,
 * the creator's handle) may let go at the same moment on two CPUs. */
static void thread_put(struct thread *t)
{
    uint32_t left = __atomic_sub_fetch(&t->references, 1, __ATOMIC_ACQ_REL);
    if (left == UINT32_MAX)
        panic("thread '%s': reference count underflow", t->name);
    if (left == 0)
        free_descriptor(t);
}

/*
 * Runs in the NEW thread right after every switch, with this CPU's queue
 * lock still held by the switch (see "THE RUN QUEUE LOCK IS HANDED ACROSS
 * THE SWITCH"). It marks the old thread's registers as saved, releases
 * the lock, and if the old thread has exited, frees its stack: we are no
 * longer running on it. (A thread can't free its own stack - it would
 * pull the floor from under its own feet.) The freeing happens with
 * interrupts still off but no scheduler lock held; no thread is ever
 * switched out while holding a spinlock, so the memory manager's locks
 * can be taken.
 */
static void finish_switch(void)
{
    struct cpu *c = this_cpu();
    struct thread *previous = c->switching_from;
    c->switching_from = NULL;
    bool dead = previous != NULL && previous->state == THREAD_DEAD;
    if (previous != NULL)               /* its registers are saved now */
        __atomic_store_n(&previous->on_cpu, false, __ATOMIC_RELEASE);
    raw_spin_unlock(&rq_of(c->index)->lock);
    if (!dead)
        return;

    /* Gone from `ps` (which reads the list under threads_lock, and the
     * stack's depth) before its stack goes. */
    raw_spin_lock(&sched_threads_lock);
    list_remove(&previous->all_node);
    sched_thread_count--;
    uint8_t *stack = previous->stack;
    size_t stack_pages = previous->stack_pages;
    previous->stack = NULL;
    raw_spin_unlock(&sched_threads_lock);

    vmm_free(stack, stack_pages);
    if (previous->process != NULL) {
        /* Its FPU registers are meaningless now. Thread ids are never
         * reused, so a CPU whose fpu_owner_id still names it can never
         * mistake them for someone else's. */
        fpu_state_free(previous->fpu_block);
        previous->fpu_state = NULL;
        previous->fpu_block = NULL;
        struct process *process = previous->process;
        previous->process = NULL;
        process_thread_released(process);
    }
    thread_put(previous);               /* the "alive" reference */
}

/*
 * Prepare the hardware for running `next` on CPU `c`:
 *  - its kernel stack, for interrupts and syscalls from user mode
 *  - its address space (CR3): its process's, or the kernel's
 *  - its FPU/SSE registers.
 *
 * THE FPU REGISTERS
 * The kernel itself never touches the FPU, so the registers in a CPU
 * always belong to the last PROGRAM thread that ran there. When a program
 * thread is switched out, its registers are saved (a thread may continue
 * on another CPU, which must find them in memory). When one is switched
 * IN, they are loaded - unless they are still in this CPU untouched: it
 * was the last program thread here (fpu_owner_id) and has not run on any
 * other CPU since (fpu_cpu). The usual case - a program, a short kernel
 * task such as the disk flusher, the same program again - then costs no
 * load at all. Moving a thread to another run queue changes nothing
 * here: the check is made at the switch, wherever it happens.
 * With XSAVE (arch/x86_64/fpu.c) the same holds for the AVX/AVX-512
 * registers; xsaveopt then writes only what changed since the load.
 */
bool sched_thread_loads_program_space(const struct thread *t)
{
    return t->process != NULL && !__atomic_load_n(&t->left_process, __ATOMIC_ACQUIRE);
}

static void switch_hardware(struct cpu *c, struct thread *previous, struct thread *next)
{
    if (previous->process != NULL && previous->state != THREAD_DEAD) {
        fpu_save(previous->fpu_state);
        c->fpu_owner_id = previous->id;
        previous->fpu_cpu = (int32_t)c->index;
    }

    /*
     * A kernel thread keeps whatever address space is loaded ("lazy TLB",
     * as in Linux): it only ever touches the kernel half, which is the
     * same in every address space. Loading the kernel's CR3 would throw
     * away the TLB entries of the program that ran before - and when that
     * program is next, they would all have to be refilled.
     * vmm_space_destroy() copes with a space still loaded this way after
     * its process has gone (on any CPU: see vmm.c, active_cpus).
     */
    if (next->process == NULL)
        return;
    user_mode_set_kernel_stack((uint64_t)(next->stack + next->stack_pages * PAGE_SIZE));
    /* A thread that has LEFT its program (process.c leave_locked) runs
     * only kernel code until it is dead, so it keeps whatever space is
     * loaded, as a kernel thread does. It must not load its program's:
     * the exiter waits only for every other thread to have left, then
     * frees the space - a left thread switched in on another CPU could
     * read p->space just before and load freed page tables just after
     * vmm_space_destroy found no CPU in it (audit 7, K961). */
    if (sched_thread_loads_program_space(next))
        vmm_activate(process_address_space(next->process));
    spec_switch_to(next->process);      /* IBPB on a change of account or agent */
    /* Each program thread has its own FS base (its thread-local storage,
     * see SYS_THREAD). The kernel never uses FS, so the register simply
     * holds the value of the last program thread that ran here; one wrmsr
     * per switch to a program thread is cheaper than tracking it. */
    wrmsr(MSR_FS_BASE, next->fs_base);
    if (c->fpu_owner_id != next->id || next->fpu_cpu != (int32_t)c->index) {
        fpu_restore(next->fpu_state);
        fpu_count_restore(next->fpu_cpu >= 0 && next->fpu_cpu != (int32_t)c->index);
        c->fpu_owner_id = next->id;
        next->fpu_cpu = (int32_t)c->index;
    }
}

/* An idle CPU takes a waiting thread from another CPU's queue (`mine`
 * locked). Only tried, never waited for (see "THE LOCKS"). */
static struct thread *steal_work(struct run_queue *mine)
{
    uint64_t online = smp_online_cpus();
    for (uint32_t step = 1; step < MAX_CPUS; step++) {
        uint32_t v = (mine->index + step) % MAX_CPUS;
        if (!cpu_usable(v, online))
            continue;
        struct run_queue *victim = rq_of(v);
        if (__atomic_load_n(&victim->ready, __ATOMIC_RELAXED) == 0 || !rq_trylock(victim))
            continue;
        struct thread *t = rq_pop(victim);
        /* With the victim's lock free, nothing in its queue can still be
         * on a CPU (it would be the victim's own switch, which holds the
         * lock); checked anyway, a wrong guess must not run a thread twice. */
        if (t != NULL && __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
            rq_push(victim, t);
            t = NULL;
        }
        if (t != NULL)
            victim->stolen++;
        raw_spin_unlock(&victim->lock);
        if (t != NULL)
            return t;
    }
    return NULL;
}

/* Charge `t`, running on rq's CPU, to its resource group for the time
 * since the later of its turn's start and its last charge (rq's CPU, with
 * interrupts off: the switch or the tick). Charging at the tick too keeps
 * a group's count at most a tick behind on every CPU: a busy member that
 * never leaves its CPU would otherwise not be charged at all, and a cap
 * on several CPUs let the group run twice its share (measured, G2). */
static void charge_rgroup(struct run_queue *rq, struct thread *t, uint64_t now)
{
    uint64_t from = rq->switched_at_ns > t->rgroup_charged_ns ? rq->switched_at_ns
                                                              : t->rgroup_charged_ns;
    if (now > from)
        rgroup_charge(t->process->rgroup, now - from, now);
    t->rgroup_charged_ns = now;
}

/* Charge the time since the last switch on this CPU to the thread that
 * ran, to the CPU's busy or idle time and to the thread's level's pass
 * (rq locked; see "CPU TIME"). */
static void account_previous(struct run_queue *rq, struct cpu *c, struct thread *previous)
{
    uint64_t now = timer_uptime_ns();
    uint64_t delta = now > rq->switched_at_ns ? now - rq->switched_at_ns : 0;
    __atomic_store_n(&rq->acct_seq, rq->acct_seq + 1, __ATOMIC_RELAXED);    /* odd */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    previous->cpu_ns += delta;
    if (previous == c->idle) {
        rq->idle_ns += delta;
        cpu_idle_switched_out(now);     /* a sleep ended here (cpu_idle.c) */
        timer_nohz_exit(now);           /* the tick again (tickless idle) */
        __atomic_store_n(&rq->last_tick_ns, now, __ATOMIC_RELAXED);
    } else {
        rq->busy_ns += delta;
        charge_level(rq, previous, delta);
        /* Its resource group (sched/rgroup.h): what the tick has not
         * charged yet - one atomic add, plus the cap's period for a capped
         * group (its leaf lock). The group outlives every thread of its
         * members. */
        if (previous->process != NULL && previous->process->rgroup != NULL)
            charge_rgroup(rq, previous, now);
    }
    rq->switched_at_ns = now > rq->switched_at_ns ? now : rq->switched_at_ns;
    __atomic_store_n(&rq->acct_seq, rq->acct_seq + 1, __ATOMIC_RELEASE);    /* even */
}

/* Make `next` the thread running on this CPU (rq locked). */
static void set_current(struct run_queue *rq, struct cpu *c, struct thread *next)
{
    __atomic_store_n(&rq->acct_seq, rq->acct_seq + 1, __ATOMIC_RELAXED);    /* odd */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    /* Atomic: other processors read it without a lock (load figures,
     * the mutex's spinners: mutex.c). */
    __atomic_store_n(&c->current, next, __ATOMIC_RELAXED);
    __atomic_store_n(&rq->running_weight, next == c->idle ? 0 : weight_of(next), __ATOMIC_RELAXED);
    __atomic_store_n(&rq->acct_seq, rq->acct_seq + 1, __ATOMIC_RELEASE);    /* even */
}

/*
 * Pick the next thread and switch to it. Interrupts must be off, this
 * CPU's queue lock held (it is released before this returns - by
 * finish_switch, in whatever thread runs next on this CPU), and no other
 * spinlock held. The caller has already set current->state:
 *   RUNNING (preempted or yielding): it goes to the back of the queue
 *   BLOCKED (waiting) or DEAD (exited): it doesn't
 * Returns when the calling thread is chosen again (on any CPU).
 */
static void schedule_locked(struct run_queue *rq)
{
    assert_irqs_off();
    struct cpu *c = this_cpu();
    KASSERT(rq == rq_of(c->index) && spin_is_locked(&rq->lock));
    if (this_cpu_preempt_count() != 0)
        panic("schedule() called while holding a spinlock (preempt_count %u)",
              this_cpu_preempt_count());

    struct thread *previous = c->current;
    check_thread(previous);
    this_cpu_set_need_resched(false);
    account_previous(rq, c, previous);  /* before it joins the queue again */

    if (previous->state == THREAD_RUNNING) {
        previous->state = THREAD_READY;
        if (previous != c->idle)        /* idle is the fallback, never queued */
            rq_push(rq, previous);
    }

    struct thread *next = rq_pop(rq);
    if (next == NULL)
        next = steal_work(rq);
    /* idle_cpus is one word every CPU reads and writes: change it only
     * when this CPU's bit really changes, so a busy CPU switching between
     * its own threads doesn't pull the word away from the others' caches
     * at every switch (G2). Only this CPU sets its bit; others clear it
     * (notify_cpu), so a stale "set" here only costs the clear. */
    if (next == NULL) {
        next = c->idle;
        if (!(__atomic_load_n(&idle_cpus, __ATOMIC_RELAXED) & cpu_bit(c->index)))
            __atomic_or_fetch(&idle_cpus, cpu_bit(c->index), __ATOMIC_RELAXED);
    } else if (__atomic_load_n(&idle_cpus, __ATOMIC_RELAXED) & cpu_bit(c->index)) {
        __atomic_and_fetch(&idle_cpus, ~cpu_bit(c->index), __ATOMIC_RELAXED);
    }
    check_thread(next);
    KASSERT(next->state == THREAD_READY);
    /* A queue holds only threads whose registers are saved; one still
     * marked on a CPU would run twice at once. */
    if (next != previous && __atomic_load_n(&next->on_cpu, __ATOMIC_ACQUIRE))
        panic("scheduler: thread '%s' picked on CPU %u while still running on CPU %d",
              next->name, c->index, next->cpu);

    next->state = THREAD_RUNNING;
    next->slice_left = slice_ticks;
    next->cpu = (int32_t)c->index;
    set_current(rq, c, next);
    if (next == previous) {
        raw_spin_unlock(&rq->lock);
        return;
    }

    __atomic_add_fetch(&sched_context_switches, 1, __ATOMIC_RELAXED);
    next->on_cpu = true;
    c->switching_from = previous;
    switch_hardware(c, previous, next);
    context_switch(&previous->saved_rsp, next->saved_rsp);

    /* We are back: some thread switched to us - possibly on another CPU,
     * so `c` above may be stale; finish_switch reads this_cpu() again. */
    check_saved_stack(this_cpu_current());
    finish_switch();
}

/* Lock this CPU's queue and switch (interrupts off). */
static void reschedule_here(void)
{
    struct run_queue *rq = this_rq();
    raw_spin_lock(&rq->lock);
    schedule_locked(rq);
}

void sched_irq_exit(void)
{
    /* Interrupts are off here (we are at the end of an interrupt). If the
     * interrupted thread holds a spinlock, the switch waits until it
     * releases it (preempt_enable). */
    if (sched_running && this_cpu_need_resched() && this_cpu_preempt_count() == 0 &&
        this_cpu_current() != NULL)
        reschedule_here();
}

void sched_preempt(void)
{
    /* Called by preempt_check_resched() when a spinlock is released and a
     * switch was postponed. Not from interrupt handlers: sched_irq_exit()
     * handles those, at the end of the interrupt. */
    if (!sched_running || in_interrupt())
        return;
    uint64_t flags = irq_save();
    if (this_cpu_need_resched() && this_cpu_preempt_count() == 0)
        reschedule_here();
    irq_restore(flags);
}

/* Does any CPU's queue hold a waiting thread? (A hint, without locks.) */
static bool anyone_waiting(void)
{
    uint64_t online = smp_online_cpus();
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (cpu_usable(i, online) && __atomic_load_n(&rq_of(i)->ready, __ATOMIC_RELAXED) > 0)
            return true;
    return false;
}

/*
 * BALANCING: pull one waiting thread from the busiest CPU if that makes
 * the two loads more even: a thread of weight w moves only if w is less
 * than the difference, so the larger load gets smaller and nothing
 * bounces back. Runs in this CPU's tick, interrupts off.
 * A STUCK CPU (no tick for STUCK_NS) comes first, and its next waiting
 * thread moves whatever the loads: nobody there would run it.
 */
static void balance_pull(struct run_queue *mine, uint64_t now)
{
    uint64_t online = smp_online_cpus();
    struct run_queue *busiest = NULL;
    uint32_t busiest_load = 0;
    bool stuck = false;
    for (uint32_t i = 0; i < MAX_CPUS && !stuck; i++) {
        if (!cpu_usable(i, online) || i == mine->index)
            continue;
        struct run_queue *rq = rq_of(i);
        if (__atomic_load_n(&rq->ready, __ATOMIC_RELAXED) == 0)
            continue;
        uint64_t last = __atomic_load_n(&rq->last_tick_ns, __ATOMIC_RELAXED);
        uint32_t load = rq_load(rq);
        if (last != 0 && last + STUCK_NS < now) {
            busiest = rq;                   /* its threads wait for nothing */
            stuck = true;
        } else if (load > busiest_load) {
            busiest = rq;
            busiest_load = load;
        }
    }
    if (busiest == NULL || (!stuck && busiest_load <= rq_load(mine) + 1))
        return;

    raw_spin_lock(&mine->lock);
    if (!rq_trylock(busiest)) {
        raw_spin_unlock(&mine->lock);
        return;
    }
    uint32_t mine_load = rq_load(mine), their_load = rq_load(busiest);
    struct thread *chosen = NULL;
    if (stuck) {
        /* The front of its heaviest waiting level: the next it would run. */
        for (int level = SCHED_PRIORITY_LEVELS - 1; level >= 0 && chosen == NULL; level--) {
            if (list_empty(&busiest->levels[level]))
                continue;
            struct thread *t = list_entry(busiest->levels[level].next, struct thread, run_node);
            if (!__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE))
                chosen = t;
        }
    } else if (their_load > mine_load) {
        uint32_t difference = their_load - mine_load;
        /* The heaviest level that fits; its last thread (the one that
         * would wait longest there). "Fits" is strictly below the
         * difference: moving weight w leaves a gap of |difference - 2w|,
         * smaller only when 0 < w < difference. A thread of exactly the
         * difference would swap the two loads, not even them, and the next
         * balance would move it back (outside review, 1 January 2027,
         * SCHED-01: its ">" suggestion would bring that bounce back). */
        for (int level = SCHED_PRIORITY_LEVELS - 1; level >= 0 && chosen == NULL; level--) {
            if (level_weight[level] >= difference || list_empty(&busiest->levels[level]))
                continue;
            struct thread *t = list_entry(busiest->levels[level].prev, struct thread, run_node);
            if (!__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE))
                chosen = t;
        }
    }
    if (chosen != NULL) {
        rq_remove(busiest, chosen);
        busiest->pulled++;
        rq_push(mine, chosen);
        notify_cpu(mine, chosen);
    }
    raw_spin_unlock(&busiest->lock);
    raw_spin_unlock(&mine->lock);
}

/*
 * Threads wait in this busy CPU's queue (it ticks) while another CPU idles
 * with its tick stopped: that one no longer looks for work by itself
 * (its stretched tick comes once a second), so it is told, as an idle
 * CPU's own tick used to find out within a millisecond. One per tick.
 */
static void wake_tickless_helper(uint32_t me)
{
    uint64_t idle = __atomic_load_n(&idle_cpus, __ATOMIC_RELAXED) & smp_online_cpus() &
                    ~cpu_bit(me);
    if (idle == 0)
        return;
    uint32_t target = pick_idle(idle, me);
    struct cpu *c = cpu_at(target);
    if (c == NULL || !timer_tick_stopped(target))
        return;                         /* its own tick will look */
    kick_to_switch(c, target);
}

/*
 * The part of a timer tick that concerns THIS CPU: end the running
 * thread's turn when its slice is used up - but only if someone waits
 * here; let an idle CPU look for work anywhere; balance now and then.
 * (CPU time is no longer counted here: see "CPU TIME".) With several CPUs
 * every CPU's own local APIC timer calls this; with one, sched_tick()
 * does.
 */
void sched_local_tick(void)
{
    assert_irqs_off();
    if (!sched_running)
        return;
    struct cpu *c = this_cpu();
    struct thread *t = c->current;
    if (t == NULL)
        return;                         /* this CPU isn't scheduling yet */
    struct run_queue *rq = rq_of(c->index);
    uint64_t now = timer_uptime_ns();
    __atomic_store_n(&rq->last_tick_ns, now, __ATOMIC_RELAXED);
    watchdog_tick(now);                 /* once a second: lockups, sensors */

    if (t == c->idle) {
        /* The safety net: work waiting anywhere is stolen at the switch. */
        if (anyone_waiting())
            this_cpu_set_need_resched(true);
        return;
    }
    /* A member of a resource group is charged now (charge_rgroup); if
     * that runs a capped group out of its share, the group is marked, and
     * this tick's way back
     * to user mode (process_return_to_user_check) makes the thread wait
     * for the next period - and every other member at its own next tick. */
    if (t->process != NULL && t->process->rgroup != NULL)
        charge_rgroup(rq, t, now);
    if (t->slice_left > 0 && --t->slice_left == 0) {
        if (__atomic_load_n(&rq->ready, __ATOMIC_RELAXED) > 0)
            this_cpu_set_need_resched(true);
        else
            t->slice_left = slice_ticks;     /* nobody waiting here: keep going */
    }
    if (smp_active() && __atomic_load_n(&rq->ready, __ATOMIC_RELAXED) > 0)
        wake_tickless_helper(c->index);
    if (smp_active() && --rq->balance_countdown == 0) {
        rq->balance_countdown = BALANCE_TICKS;
        balance_pull(rq, now);
    }
}

uint64_t sched_next_wake_ns(uint32_t index)
{
    if (!sched_running || index >= MAX_CPUS)
        return UINT64_MAX;
    return __atomic_load_n(&rq_of(index)->next_wake_ns, __ATOMIC_ACQUIRE);
}

void sched_wake_due(uint64_t now_ns)
{
    assert_irqs_off();
    if (!sched_running)
        return;
    uint64_t online = smp_online_cpus();
    bool due = false;
    for (uint32_t i = 0; i < MAX_CPUS && !due; i++)
        due = cpu_usable(i, online) && sched_next_wake_ns(i) <= now_ns;
    /* The common case - nobody due - is free of the lock. */
    if (!due)
        return;
    raw_spin_lock(&sched_wait_lock);
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        if (!cpu_usable(i, online))
            continue;
        struct run_queue *rq = rq_of(i);
        while (!list_empty(&rq->sleepers)) {
            struct thread *t = list_entry(rq->sleepers.next, struct thread, sleep_node);
            if (t->wake_ns > now_ns)
                break;
            make_ready(t, -ETIMEDOUT);
        }
    }
    raw_spin_unlock(&sched_wait_lock);
}

/* The machine-wide part of a timer tick: the PIT's (on the boot CPU), or
 * each CPU's own with several - see "PRECISE SLEEPS" for why every CPU's
 * tick looks at every timer list. */
void sched_tick(void)
{
    assert_irqs_off();
    if (!sched_running)
        return;
    sched_wake_due(timer_uptime_ns());
    if (!smp_active())
        sched_local_tick();
}

/* --------------------------------------------------------------------------
 * Wait queues (wait.h)
 * -------------------------------------------------------------------------- */

void wait_queue_init(struct wait_queue *queue, const char *name)
{
    list_init(&queue->waiters);
    queue->name = name;
}

/*
 * The heart of every wait. Called with interrupts off and wait_lock held;
 * `lock` (if any) is the caller's, held as well. Queues the calling thread,
 * releases `lock`, and switches away. Returns - with BOTH locks released -
 * when woken, timed out or interrupted (or at once, if there's no need to
 * wait at all).
 */
/* block_locked's `interruptible`: what may end the wait early. */
#define WAIT_UNINTERRUPTIBLE  0
#define WAIT_KILLABLE         1         /* a stop request                    */
#define WAIT_SIGNALS          2         /* a stop request or a signal        */
#define WAIT_KIND_MASK        0x03
#define WAIT_IDLE             0x80      /* or'ed in: the wait is idle (K126)  */

static int block_locked(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline_ns,
                        uint8_t interruptible)
{
    KASSERT(spin_is_locked(&sched_wait_lock));
    struct thread *self = this_cpu_current();
    KASSERT(self != this_cpu()->idle);  /* the idle thread must never block */

    bool idle = (interruptible & WAIT_IDLE) != 0;
    interruptible &= WAIT_KIND_MASK;
    int early = 0;
    if ((interruptible != WAIT_UNINTERRUPTIBLE && self->stop_requested) ||
        (interruptible == WAIT_SIGNALS && self->signal_pending))
        early = -EINTR;                 /* asked to stop: don't start waiting */
    else if (deadline_ns != WAIT_FOREVER && deadline_ns <= timer_uptime_ns())
        early = -ETIMEDOUT;             /* already too late: don't sleep */
    if (early != 0) {
        raw_spin_unlock(&sched_wait_lock);
        if (lock != NULL)
            spin_unlock(lock);
        return early;
    }

    self->state = THREAD_BLOCKED;
    self->wait_result = 0;
    self->interruptible = interruptible;
    self->idle_wait = idle;
    if (queue != NULL) {
        list_push_back(&queue->waiters, &self->run_node);
        self->waiting_on = queue;
    }
    if (deadline_ns != WAIT_FOREVER)
        add_sleeper(self, deadline_ns);

    /* Now that we are on the queue, a wake-up can't be lost: whoever wakes
     * us needs wait_lock, which we hold until we hold our CPU's queue lock
     * - and a waker that then finds us still on this CPU waits for that
     * lock, until our switch is complete. So the caller's lock can go now
     * (interrupts stay off: spin_unlock won't switch threads). */
    if (lock != NULL)
        spin_unlock(lock);
    struct run_queue *rq = this_rq();
    raw_spin_lock(&rq->lock);
    raw_spin_unlock(&sched_wait_lock);
    schedule_locked(rq);
    self->interruptible = WAIT_UNINTERRUPTIBLE;
    self->idle_wait = false;
    return self->wait_result;
}

static int block_current(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline_ns,
                         uint8_t interruptible)
{
    assert_irqs_off();
    if (!sched_running)
        panic("wait_queue_wait() before the scheduler started");
    if (in_interrupt())
        panic("wait_queue_wait() inside an interrupt handler");
    /* The only spinlock allowed is the one we are about to release. */
    if (this_cpu_preempt_count() != (lock ? 1u : 0u))
        panic("thread '%s' tried to sleep while holding a spinlock", thread_current_name());
    if (lock != NULL)
        KASSERT(spin_is_locked(lock));
    KASSERT(queue != NULL || deadline_ns != WAIT_FOREVER);   /* would sleep forever */

    raw_spin_lock(&sched_wait_lock);
    int result = block_locked(queue, lock, deadline_ns, interruptible);
    if (lock != NULL)
        spin_lock(lock);
    /* The contract every caller builds on (wait.h, and the outside
     * review of src/sync): back with interrupts still off - so the
     * caller's spin_unlock_irqrestore restores what it saved - and its
     * lock held again, by this CPU. */
    assert_irqs_off();
    KASSERT(lock == NULL || __atomic_load_n(&lock->holder, __ATOMIC_RELAXED) ==
                                this_cpu_index() + 1);
    return result;
}

int wait_queue_wait(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline)
{
    return block_current(queue, lock, timer_tick_deadline_to_ns(deadline), WAIT_UNINTERRUPTIBLE);
}

int wait_queue_wait_idle(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline)
{
    return block_current(queue, lock, timer_tick_deadline_to_ns(deadline),
                         WAIT_UNINTERRUPTIBLE | WAIT_IDLE);
}

int wait_queue_wait_interruptible(struct wait_queue *queue, struct spinlock *lock,
                                  uint64_t deadline)
{
    return block_current(queue, lock, timer_tick_deadline_to_ns(deadline), WAIT_SIGNALS);
}

int wait_queue_wait_killable(struct wait_queue *queue, struct spinlock *lock,
                             uint64_t deadline)
{
    return block_current(queue, lock, timer_tick_deadline_to_ns(deadline), WAIT_KILLABLE);
}

int wait_queue_wait_ns(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline_ns)
{
    return block_current(queue, lock, deadline_ns, WAIT_UNINTERRUPTIBLE);
}

int wait_queue_wait_interruptible_ns(struct wait_queue *queue, struct spinlock *lock,
                                     uint64_t deadline_ns)
{
    return block_current(queue, lock, deadline_ns, WAIT_SIGNALS);
}

static struct thread *wake_one_where(struct wait_queue *queue, bool sync)
{
    if (list_empty(&queue->waiters))
        return NULL;
    struct thread *t = list_entry(queue->waiters.next, struct thread, run_node);
    KASSERT(t->waiting_on == queue);
    make_ready_where(t, 0, sync);
    return t;
}

static struct thread *wake_one_locked(struct wait_queue *queue)
{
    return wake_one_where(queue, false);
}

static size_t wake_all_locked(struct wait_queue *queue)
{
    size_t woken = 0;
    while (wake_one_locked(queue) != NULL)
        woken++;
    return woken;
}

struct thread *wait_queue_wake_one(struct wait_queue *queue)
{
    assert_irqs_off();
    raw_spin_lock(&sched_wait_lock);
    struct thread *t = wake_one_locked(queue);
    raw_spin_unlock(&sched_wait_lock);
    return t;
}

struct thread *wait_queue_wake_one_sync(struct wait_queue *queue)
{
    assert_irqs_off();
    raw_spin_lock(&sched_wait_lock);
    struct thread *t = wake_one_where(queue, true);
    raw_spin_unlock(&sched_wait_lock);
    return t;
}

size_t wait_queue_wake_all(struct wait_queue *queue)
{
    assert_irqs_off();
    raw_spin_lock(&sched_wait_lock);
    size_t woken = wake_all_locked(queue);
    raw_spin_unlock(&sched_wait_lock);
    return woken;
}

/* --------------------------------------------------------------------------
 * Creating and ending threads
 * -------------------------------------------------------------------------- */

/*
 * The first code every new thread runs (reached by the "ret" at the end
 * of context_switch). Interrupts are still off, and the queue lock still
 * held, from the switch.
 */
__attribute__((noreturn)) static void thread_start(void)
{
    finish_switch();                    /* as after every switch */
    interrupts_enable();
    struct thread *self = this_cpu_current();
    int code = self->entry(self->argument);
    thread_exit(code);
}

static void copy_name(char *destination, const char *name)
{
    strlcpy(destination, name ? name : "(unnamed)", THREAD_NAME_MAX);
}

/* Fill in the fields every thread descriptor starts with. */
static void init_descriptor(struct thread *t, const char *name)
{
    t->magic = THREAD_MAGIC;
    copy_name(t->name, name);
    t->cpu = -1;
    t->fpu_cpu = -1;
    list_node_init(&t->run_node);
    list_node_init(&t->sleep_node);
    list_node_init(&t->all_node);
    list_node_init(&t->process_node);
    wait_queue_init(&t->exit_waiters, "thread exit");
    t->priority = SCHED_PRIORITY_NORMAL;
}

/* Allocate a thread with a fresh stack, prepared so that switching to it
 * starts thread_start(). Not yet in any list. */
static struct thread *thread_allocate(const char *name, thread_entry_t entry, void *argument)
{
    struct thread *t = kzalloc(sizeof *t);
    if (t == NULL)
        return NULL;
    uint8_t *stack = vmm_alloc(THREAD_STACK_PAGES, VMM_WRITE);
    if (stack == NULL) {
        kfree(t);
        return NULL;
    }

    init_descriptor(t, name);
    __atomic_add_fetch(&sched_descriptors_live, 1, __ATOMIC_RELAXED);
    t->stack = stack;
    t->stack_pages = THREAD_STACK_PAGES;
    t->entry = entry;
    t->argument = argument;
    t->state = THREAD_READY;

    /*
     * The fake stack, from the top down (the top is 16-byte aligned):
     *   top - 8    0                 "return address" of thread_start: it
     *                                never returns; also keeps the stack
     *                                aligned the way C functions expect
     *   top - 16   thread_start      popped by context_switch's "ret"
     *   top - 24   0x2               RFLAGS (popfq): only the always-one
     *                                bit; interrupts off, AC/DF clear
     *   top - 72   six zeroed registers r15, r14, r13, r12, rbx, rbp
     *                                (rbp = 0 also ends stack traces)
     */
    uint64_t *top = (uint64_t *)(stack + THREAD_STACK_PAGES * PAGE_SIZE);
    top[-1] = 0;
    top[-2] = (uint64_t)thread_start;
    top[-3] = 0x2;
    for (int i = 4; i <= 9; i++)
        top[-i] = 0;
    t->saved_rsp = (uint64_t)&top[-9];
    return t;
}

/* Allocate and fill in a thread that is not yet runnable (see
 * thread_prepare_for_process): two references, alive and the creator's. */
static struct thread *prepare_thread(const char *name, thread_entry_t entry,
                                     void *argument, struct process *process)
{
    KASSERT(sched_running);
    KASSERT(entry != NULL);

    struct thread *t = thread_allocate(name, entry, argument);
    if (t == NULL)
        return NULL;
    t->references = 2;                  /* alive + the creator's handle */
    struct thread *creator = thread_current();
    t->cred = creator != NULL ? creator->cred : CRED_ROOT;

    if (process != NULL) {
        /* A clean FPU (default control word and MXCSR, all registers
         * zero), whoever creates the thread: a new program and a new
         * thread of a running one start the same. fpu_state_cost() bytes
         * (1 KiB with AVX, 512 without), given back when it ends. */
        t->fpu_state = fpu_state_alloc(&t->fpu_block);
        if (t->fpu_state == NULL) {
            vmm_free(t->stack, t->stack_pages);
            free_descriptor(t);
            return NULL;
        }
        t->process = process;
        t->cred = process_cred(process);
        process_thread_acquired(process);
    }
    return t;
}

uint64_t thread_prepared_id(struct thread *t)
{
    check_thread(t);
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_threads_lock);
    if (t->id == 0)
        t->id = next_thread_id++;
    uint64_t id = t->id;
    raw_spin_unlock(&sched_threads_lock);
    irq_restore(flags);
    return id;
}

void thread_start_prepared(struct thread *t)
{
    check_thread(t);
    KASSERT(t->state == THREAD_READY && !list_node_linked(&t->all_node));
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_threads_lock);
    if (t->id == 0)                     /* (thread_prepared_id may have) */
        t->id = next_thread_id++;
    list_push_back(&sched_all_threads, &t->all_node);
    sched_thread_count++;
    raw_spin_unlock(&sched_threads_lock);
    enqueue_on(t, cpu_for_new());
    irq_restore(flags);
    /* If this CPU was chosen and should switch, do it now. */
    preempt_check_resched();
}

void thread_discard_prepared(struct thread *t)
{
    check_thread(t);
    KASSERT(t->state == THREAD_READY && !list_node_linked(&t->all_node));
    vmm_free(t->stack, t->stack_pages);
    t->stack = NULL;
    if (t->process != NULL) {
        fpu_state_free(t->fpu_block);
        t->fpu_state = NULL;
        t->fpu_block = NULL;
        struct process *process = t->process;
        t->process = NULL;
        process_thread_released(process);
    }
    free_descriptor(t);                 /* both references: it never ran */
}

struct thread *thread_prepare_for_process(const char *name, thread_entry_t entry,
                                          void *argument, struct process *process,
                                          uint8_t priority)
{
    KASSERT(process != NULL && priority < SCHED_PRIORITY_LEVELS);
    struct thread *t = prepare_thread(name, entry, argument, process);
    if (t != NULL)
        t->priority = priority;
    return t;
}

static struct thread *create_thread(const char *name, thread_entry_t entry,
                                    void *argument, struct process *process)
{
    struct thread *t = prepare_thread(name, entry, argument, process);
    if (t != NULL)
        thread_start_prepared(t);
    return t;
}

struct thread *thread_create(const char *name, thread_entry_t entry, void *argument)
{
    return create_thread(name, entry, argument, NULL);
}

struct thread *thread_create_at(const char *name, thread_entry_t entry, void *argument,
                                uint8_t priority)
{
    KASSERT(priority < SCHED_PRIORITY_LEVELS);
    struct thread *t = prepare_thread(name, entry, argument, NULL);
    if (t != NULL) {
        t->priority = priority;
        thread_start_prepared(t);
    }
    return t;
}

struct thread *thread_create_for_process(const char *name, thread_entry_t entry,
                                         void *argument, struct process *process)
{
    KASSERT(process != NULL);
    return create_thread(name, entry, argument, process);
}

static void release_handle(struct thread *t)
{
    check_thread(t);
    /* An atomic exchange, so two CPUs releasing at once are caught too. */
    if (__atomic_exchange_n(&t->handle_released, true, __ATOMIC_ACQ_REL))
        panic("thread '%s': handle released twice (joined or detached twice)", t->name);
    thread_put(t);
}

int thread_join(struct thread *t)
{
    sched_assert_may_block();
    check_thread(t);
    if (t == this_cpu_current())
        panic("thread '%s' tried to join itself (it would wait forever)", t->name);

    /* DEAD is set under wait_lock, and thread_exit() wakes exit_waiters
     * under it: checking and queueing under the same lock can't miss the
     * exit. */
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_wait_lock);
    while (t->state != THREAD_DEAD) {
        block_locked(&t->exit_waiters, NULL, WAIT_FOREVER, WAIT_UNINTERRUPTIBLE | WAIT_IDLE);
        raw_spin_lock(&sched_wait_lock);
    }
    int code = t->exit_code;
    raw_spin_unlock(&sched_wait_lock);
    irq_restore(flags);
    release_handle(t);
    return code;
}

void thread_detach(struct thread *t)
{
    release_handle(t);
}

void thread_exit(int exit_code)
{
    interrupts_disable();
    struct cpu *c = this_cpu();
    struct thread *self = c->current;
    if (self == c->idle)
        panic("the idle thread must never exit");
    if (this_cpu_preempt_count() != 0)
        panic("thread '%s' exited while holding a spinlock", self->name);
    /* A capture it left running (a test that returned early) would hold
     * a buffer on the stack that goes now: free it (K443). */
    kprintf_capture_thread_exit(self->id);

    raw_spin_lock(&sched_wait_lock);
    self->exit_code = exit_code;
    self->state = THREAD_DEAD;
    __atomic_add_fetch(&sched_descriptors_dead, 1, __ATOMIC_RELAXED);
    wake_all_locked(&self->exit_waiters);
    struct run_queue *rq = rq_of(c->index);
    raw_spin_lock(&rq->lock);
    raw_spin_unlock(&sched_wait_lock);
    schedule_locked(rq);                /* never comes back: we are DEAD */
    panic("dead thread '%s' was scheduled again", self->name);
}

/* `t` runs on another CPU right now: interrupt that CPU. On the way back
 * to the program the interrupt passes through process_return_to_user_check,
 * which acts on a kill or a suspend. (A hint: if t has just moved, the
 * kicked CPU finds nothing to do, and t passes the check anyway.) */
static void kick_running(struct thread *t)
{
    int32_t cpu = __atomic_load_n(&t->cpu, __ATOMIC_RELAXED);
    if (__atomic_load_n(&t->state, __ATOMIC_RELAXED) == THREAD_RUNNING && cpu >= 0 &&
        (uint32_t)cpu != this_cpu_index())
        smp_kick((uint32_t)cpu);
}

void thread_interrupt(struct thread *t)
{
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_wait_lock);
    check_thread(t);
    /* Set under the lock that block_locked() checks it under: a thread
     * that is just about to wait either sees the request, or is already
     * queued and gets woken here. */
    t->stop_requested = true;
    if (t->state == THREAD_BLOCKED && t->interruptible != WAIT_UNINTERRUPTIBLE)
        make_ready(t, -EINTR);
    else
        kick_running(t);
    raw_spin_unlock(&sched_wait_lock);
    irq_restore(flags);
}

void thread_signal(struct thread *t)
{
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_wait_lock);
    check_thread(t);
    /* As thread_interrupt, for a signal: only waits that accept signals
     * end (block_locked checks the flag under this lock). */
    t->signal_pending = true;
    if (t->state == THREAD_BLOCKED && t->interruptible == WAIT_SIGNALS)
        make_ready(t, -EINTR);
    else
        kick_running(t);
    raw_spin_unlock(&sched_wait_lock);
    irq_restore(flags);
}

void thread_kick(struct thread *t)
{
    check_thread(t);
    uint64_t flags = irq_save();
    kick_running(t);
    irq_restore(flags);
}

bool thread_finished(struct thread *t)
{
    check_thread(t);
    return __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_DEAD;
}

void thread_set_priority(struct thread *t, uint8_t priority)
{
    KASSERT(priority < SCHED_PRIORITY_LEVELS);
    uint64_t flags = irq_save();
    /* Under wait_lock a thread can't block, wake or die; it can still
     * move between READY and RUNNING and between queues, which happens
     * under its queue's lock: find that queue, lock it, and check again. */
    raw_spin_lock(&sched_wait_lock);
    check_thread(t);
    KASSERT(t->process != NULL);        /* only program threads (idle threads keep theirs) */
    for (;;) {
        if (t->state == THREAD_BLOCKED || t->state == THREAD_DEAD || t->cpu < 0) {
            t->priority = priority;     /* used the next time it is queued */
            break;
        }
        int32_t cpu = t->cpu;
        struct run_queue *rq = rq_of((uint32_t)cpu);
        raw_spin_lock(&rq->lock);
        if (t->cpu != cpu || t->state == THREAD_BLOCKED || t->state == THREAD_DEAD) {
            raw_spin_unlock(&rq->lock);
            continue;                   /* it moved meanwhile */
        }
        if (t->state == THREAD_READY && list_node_linked(&t->run_node)) {
            /* Waiting for a CPU: move it to its new level's queue. */
            rq_remove(rq, t);
            t->priority = priority;
            rq_push(rq, t);
            notify_cpu(rq, t);
        } else {
            t->priority = priority;
            if (cpu_at((uint32_t)cpu) != NULL && cpu_at((uint32_t)cpu)->current == t)
                __atomic_store_n(&rq->running_weight, weight_of(t), __ATOMIC_RELAXED);
        }
        raw_spin_unlock(&rq->lock);
        break;
    }
    raw_spin_unlock(&sched_wait_lock);
    irq_restore(flags);
    preempt_check_resched();
}

void thread_yield(void)
{
    if (!sched_running)
        return;
    sched_assert_may_block();
    uint64_t flags = irq_save();
    reschedule_here();
    irq_restore(flags);
}

void thread_sleep_ms(uint64_t milliseconds)
{
    sched_assert_may_block();
    uint64_t deadline = timer_deadline_ms(milliseconds);
    uint64_t flags = irq_save();
    /* Nobody wakes this queue-less wait early, so it always times out;
     * the loop is a safety net that guarantees the full duration. */
    while (wait_queue_wait(NULL, NULL, deadline) != -ETIMEDOUT)
        ;
    irq_restore(flags);
}

void thread_sleep_ns(uint64_t nanoseconds)
{
    sched_assert_may_block();
    uint64_t deadline = timer_deadline_ns(nanoseconds);
    uint64_t flags = irq_save();
    while (wait_queue_wait_ns(NULL, NULL, deadline) != -ETIMEDOUT)
        ;
    irq_restore(flags);
}

/* --------------------------------------------------------------------------
 * Start-up and the idle threads
 * -------------------------------------------------------------------------- */

/*
 * Each CPU's idle thread runs this when no other thread is ready. It halts
 * the CPU until an interrupt comes; if that interrupt made a thread ready,
 * the scheduler switches to it at the end of the interrupt. The check and
 * the halt happen with interrupts off, and "sti; hlt" re-enables them in
 * one step, so a wake-up between the check and the halt can't be missed:
 * a thread queued here after the check comes with a kick (IPI, or this
 * CPU's need_resched if the interrupt was its own), which stays pending
 * and ends the halt at once. Work waiting on other CPUs is stolen at the
 * switch; if that fails (their lock was busy), the CPU halts anyway and
 * a busy CPU's tick kicks it again (wake_tickless_helper). Before the
 * sleep its tick is stopped (TICKLESS IDLE, above).
 * The sleep itself is cpu_idle_enter (arch/x86_64/cpu_idle.h): `hlt`, or
 * `mwait` into the C-state its governor picks, entered with the same
 * "sti; <sleep>" step.
 */
__attribute__((noreturn)) static void idle_loop(void)
{
    uint32_t me = this_cpu_index();
    struct run_queue *rq = rq_of(me);
    for (;;) {
        interrupts_disable();
        raw_spin_lock(&rq->lock);
        if (rq->ready > 0 || anyone_waiting()) {
            schedule_locked(rq);        /* releases the lock */
            /* Back in the idle thread: either it found nothing to steal,
             * or it ran threads and they are all done. Halt either way;
             * a CPU with work is kicked, and the tick checks again. */
            raw_spin_lock(&rq->lock);
            if (rq->ready > 0) {
                schedule_locked(rq);
                continue;
            }
        }
        /* Nothing to do: be found by the next wake-up. */
        __atomic_or_fetch(&idle_cpus, cpu_bit(me), __ATOMIC_RELAXED);
        raw_spin_unlock(&rq->lock);
        timer_nohz_enter();             /* stop the tick: drivers/timer.c */
        cpu_idle_enter();               /* hlt or mwait: arch/x86_64/cpu_idle.h */
    }
}

static int idle_main(void *argument)
{
    (void)argument;
    idle_loop();
}

/* Describe the code running right now, on the stack it already runs on,
 * as a thread (for kmain's "main" and every other CPU's idle thread). */
static struct thread *adopt_running_code(const char *name, uint8_t *stack, size_t stack_pages)
{
    struct thread *t = kzalloc(sizeof *t);
    if (t == NULL)
        return NULL;
    init_descriptor(t, name);
    __atomic_add_fetch(&sched_descriptors_live, 1, __ATOMIC_RELAXED);
    t->stack = stack;
    t->stack_pages = stack_pages;
    t->state = THREAD_RUNNING;
    t->on_cpu = true;
    /* A full time slice, like every thread gets when it is switched in.
     * Left at 0 (kzalloc), the first timer tick would see "slice used up"
     * and preempt immediately - harmless, but not what was meant. */
    t->slice_left = slice_ticks;
    t->references = 1;                  /* alive; nobody holds a handle */
    t->handle_released = true;
    return t;
}

/* A CPU's run queue starts its life: empty, accounting from `now`. */
static void start_run_queue(struct run_queue *rq, uint64_t now)
{
    rq->switched_at_ns = now;
    rq->online_ns = now;
    rq->busy_ns = 0;
    rq->idle_ns = 0;
}

void sched_init(uint8_t *boot_stack, size_t boot_stack_pages)
{
    assert_irqs_off();
    KASSERT(!sched_running);

    slice_ticks = (uint32_t)timer_ms_to_ticks(SCHED_SLICE_MS);
    if (slice_ticks == 0)
        slice_ticks = 1;

    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct run_queue *rq = rq_of(i);
        rq->lock = (struct spinlock)SPINLOCK_INIT("run queue");
        rq->index = i;
        for (int level = 0; level < SCHED_PRIORITY_LEVELS; level++)
            list_init(&rq->levels[level]);
        list_init(&rq->sleepers);
        rq->next_wake_ns = UINT64_MAX;
        rq->balance_countdown = BALANCE_TICKS + i % BALANCE_TICKS;
    }

    /* The code running right now becomes thread 1, "main". It already has
     * a stack (allocated in kmain); its registers get saved the first time
     * it is switched out, like any other thread. */
    struct thread *main_thread = adopt_running_code("main", boot_stack, boot_stack_pages);
    if (main_thread == NULL)
        panic("sched_init: out of memory");
    main_thread->id = next_thread_id++;
    main_thread->cpu = 0;
    list_push_back(&sched_all_threads, &main_thread->all_node);
    sched_thread_count++;

    /* The boot CPU's idle thread: id 0, never in a run queue, never
     * exits. (Every CPU's idle thread has id 0; `ps` shows the CPU.) */
    struct thread *idle = thread_allocate("idle", idle_main, NULL);
    if (idle == NULL)
        panic("sched_init: out of memory");
    idle->id = 0;
    idle->cpu = 0;
    idle->references = 1;
    idle->handle_released = true;
    list_push_back(&sched_all_threads, &idle->all_node);
    sched_thread_count++;

    struct cpu *c = this_cpu();
    KASSERT(c->index == 0);
    c->idle = idle;
    c->current = main_thread;
    c->online_since = timer_ticks();
    start_run_queue(rq_of(0), timer_uptime_ns());
    /* The boot CPU schedules threads from now on: `online` says so, as
     * smp_cpu_online says it for the others. Without it smp_kick refused
     * CPU 0 (G2, December 2026): a thread woken onto an idle CPU 0 by
     * another CPU, or a higher level queued there, waited for CPU 0's
     * next tick - up to a second with tickless idle. */
    __atomic_store_n(&c->online, true, __ATOMIC_RELEASE);
    sched_running = true;
}

bool sched_prepare_cpu(struct cpu *c)
{
    KASSERT(sched_running && c->index < MAX_CPUS);
    /* The CPU already runs on c->boot_stack (smp.c); that code becomes its
     * idle thread, so the thread needs no stack of its own. */
    struct thread *idle = adopt_running_code("idle", c->boot_stack, c->boot_stack_pages);
    if (idle == NULL)
        return false;
    idle->id = 0;
    idle->cpu = (int32_t)c->index;
    c->idle = idle;

    uint64_t flags = irq_save();
    raw_spin_lock(&sched_threads_lock);
    list_push_back(&sched_all_threads, &idle->all_node);
    sched_thread_count++;
    raw_spin_unlock(&sched_threads_lock);
    irq_restore(flags);
    return true;
}

void sched_enter_cpu(struct cpu *c)
{
    assert_irqs_off();
    KASSERT(c == this_cpu() && c->idle != NULL);
    struct run_queue *rq = rq_of(c->index);
    raw_spin_lock(&rq->lock);
    start_run_queue(rq, timer_uptime_ns());
    c->current = c->idle;
    raw_spin_unlock(&rq->lock);
    c->online_since = timer_ticks();
    smp_cpu_online(c);                  /* the boot CPU may stop waiting */
    idle_loop();
}
