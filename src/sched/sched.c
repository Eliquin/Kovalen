/*
 * sched.c - threads and the scheduler. Read thread.h and wait.h first.
 *
 * HOW THE PIECES FIT
 *   run_queues   READY threads, one queue per priority level, each in the
 *                order its threads get a CPU (FIFO). ONE set of queues for
 *                all CPUs: whichever CPU looks next takes the next thread,
 *                so the work spreads by itself.
 *   sleep_list   BLOCKED threads that have a deadline, sorted by deadline,
 *                so the timer only has to look at the front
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
 * PROTECTING THE SCHEDULER'S DATA: THE SCHEDULER LOCK
 * The lists above, every wait queue's list, and every thread's `state`
 * are changed by threads AND interrupt handlers on ALL CPUs at once.
 * Turning interrupts off only stops THIS CPU's interrupts; the others run
 * on. So they are protected by one spinlock, `sched_lock`, always taken
 * with interrupts off (an interrupt handler on the same CPU that wanted it
 * would otherwise wait forever for its own CPU).
 *
 * THE LOCK IS HANDED ACROSS THE SWITCH
 * The tricky moment is the switch itself. Thread A, preempted on CPU 0, is
 * put back on the run queue - but its registers are only saved a few
 * instructions LATER, inside context_switch. If CPU 1 took A from the
 * queue in between, it would resume A from stale registers, on the stack
 * CPU 0 is still using. So the lock stays held through context_switch:
 * the old thread takes it, the NEW thread (on the same CPU) releases it
 * in finish_switch(), when A's registers are safely stored. Nobody else
 * can pick A before that.
 *
 *    thread A (CPU 0)                    thread B (CPU 0)
 *    lock(sched_lock)
 *    put A on the run queue, pick B
 *    context_switch ---- registers ---->  finish_switch:
 *                         saved            unlock(sched_lock)
 *                                          ...runs on...
 *
 * LOCK ORDER
 * Code that waits holds its own lock (a port's, a mutex's) when it calls
 * wait_queue_wait(), which then takes the scheduler lock: so the order is
 * always "the caller's lock, then sched_lock", never the reverse. While
 * holding sched_lock the code here calls nothing that takes another lock
 * (freeing memory happens after it is released), and never waits for
 * another CPU.
 *
 * SHARING BETWEEN THE LEVELS (priorities, thread.h)
 * A plain "always run the highest level first" would let one busy high-
 * priority program starve everything else - and an idle-priority thread
 * would never run on a loaded machine. Instead the levels share the CPUs
 * by WEIGHT, with "stride scheduling": each level has a counter, its
 * PASS. Whenever a thread of level L gets a turn, L's pass grows by its
 * STRIDE = BIG / weight(L). The next turn goes to the non-empty level
 * with the SMALLEST pass. A level with twice the weight grows half as
 * fast, so over time it gets twice as many turns - exactly, not on
 * average - and every waiting level's pass is eventually the smallest.
 * Weights: idle 1, low 4, normal 16, high 32.
 * A level that was empty can't save up turns: when it gets a thread
 * again, its pass is moved up to the current "time" (the pass of the
 * last turn given), so it competes from now on, it doesn't get a burst.
 * Within one level threads take turns in order (round robin). With every
 * thread at the same level - the usual case - this is the old single
 * FIFO queue.
 * A thread woken at a level above what some CPU is running makes that
 * CPU switch at once (preempt_for), so a high-priority thread waiting for
 * a key doesn't wait for someone else's time slice to end.
 *
 * WHICH CPU RUNS A WOKEN THREAD?
 * A CPU with nothing to do halts in its idle thread and marks itself in
 * `idle_cpus`. Whoever makes a thread ready picks one marked CPU, takes
 * the mark away (so the next wake-up picks another one) and wakes it with
 * an inter-processor interrupt (smp_kick). A CPU that finds the queue
 * empty after all simply marks itself again. As a safety net, every timer
 * tick an idle CPU checks the queue too.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "sched/thread.h"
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
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

/* In context_switch.asm. */
void context_switch(uint64_t *save_rsp, uint64_t load_rsp);

/* In smp.c: called once a CPU schedules threads. */
void smp_cpu_online(struct cpu *c);

#define THREAD_MAGIC      0x5448524541444f4bull   /* "THREADOK" */
#define THREAD_DEAD_MAGIC 0x4445414454485244ull   /* freed descriptor */

/* See "THE SCHEDULER LOCK" above. Always taken with the raw_ functions:
 * it is held with interrupts off, so preemption is impossible anyway, and
 * it is released by a different thread than the one that took it - the
 * per-CPU preemption counter must not count it. */
static struct spinlock sched_lock = SPINLOCK_INIT("scheduler");

/* All protected by sched_lock. */
static struct list_node run_queues[SCHED_PRIORITY_LEVELS] = {
    LIST_INIT(run_queues[0]), LIST_INIT(run_queues[1]),
    LIST_INIT(run_queues[2]), LIST_INIT(run_queues[3]),
};
/* Stride scheduling between the levels (see "SHARING BETWEEN THE LEVELS").
 * STRIDE_BIG / weight is exact for every weight (all are powers of two),
 * and 64-bit passes growing by at most STRIDE_BIG per turn never wrap. */
#define STRIDE_BIG (1u << 20)
static const uint32_t level_weight[SCHED_PRIORITY_LEVELS] = { 1, 4, 16, 32 };
static uint64_t level_pass[SCHED_PRIORITY_LEVELS];
static uint64_t pass_now;                   /* the pass of the last turn given */
static struct list_node sleep_list  = LIST_INIT(sleep_list);
static struct list_node all_threads = LIST_INIT(all_threads);
static uint64_t next_thread_id = 1;
static uint64_t thread_count;
static uint64_t context_switches;
/* Thread descriptors allocated and not yet freed - unlike thread_count,
 * which drops as soon as a thread is off the list, this one drops only
 * when the very last piece (the descriptor, freed after the stack) is
 * gone. Atomic: descriptors are freed outside the scheduler lock. */
static uint64_t descriptors_live;

/* Changed under sched_lock, but also READ without it, as a hint, by the
 * timer tick ("is anybody waiting for a CPU?"). */
static volatile uint32_t ready_count;     /* threads in run_queue        */
static volatile uint64_t idle_cpus;       /* see "WHICH CPU" above       */
static volatile uint64_t next_wake_tick = UINT64_MAX;  /* sleep_list's front */

static volatile bool running;             /* has sched_init() run?       */
static uint32_t slice_ticks;

/* --------------------------------------------------------------------------
 * Small helpers and sanity checks
 * -------------------------------------------------------------------------- */

static inline void assert_irqs_off(void)
{
    KASSERT(!interrupts_enabled());
}

static inline void assert_sched_locked(void)
{
    KASSERT(spin_is_locked(&sched_lock));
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

static inline uint64_t cpu_bit(uint32_t index)
{
    return 1ull << index;
}

bool sched_started(void)
{
    return running;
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
    if (!running || !thread_pointer_plausible(t))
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
    return running && !in_interrupt() && interrupts_enabled() && this_cpu_preempt_count() == 0;
}

void sched_assert_may_block(void)
{
    if (!running)
        panic("cannot block before the scheduler has started");
    if (in_interrupt())
        panic("cannot block inside an interrupt handler");
    if (!interrupts_enabled())
        panic("thread '%s' tried to block with interrupts disabled", thread_current_name());
    if (this_cpu_preempt_count() != 0)
        panic("thread '%s' tried to block while holding a spinlock", thread_current_name());
}

/* --------------------------------------------------------------------------
 * The run queue, and finding a CPU for new work
 * -------------------------------------------------------------------------- */

static void run_queue_push(struct thread *t)
{
    KASSERT(t->priority < SCHED_PRIORITY_LEVELS);
    struct list_node *queue = &run_queues[t->priority];
    /* An empty level joins at the current time: no saved-up turns. */
    if (list_empty(queue) && level_pass[t->priority] < pass_now)
        level_pass[t->priority] = pass_now;
    list_push_back(queue, &t->run_node);
    __atomic_store_n(&ready_count, ready_count + 1, __ATOMIC_RELAXED);
}

/* The next thread to run: the front of the non-empty level with the
 * smallest pass (on a tie the higher level), whose pass then moves on by
 * its stride. NULL if nothing is ready. */
static struct thread *run_queue_pop(void)
{
    int best = -1;
    for (int level = SCHED_PRIORITY_LEVELS - 1; level >= 0; level--) {
        if (list_empty(&run_queues[level]))
            continue;
        if (best < 0 || level_pass[level] < level_pass[best])
            best = level;
    }
    if (best < 0)
        return NULL;
    struct list_node *node = list_pop_front(&run_queues[best]);
    pass_now = level_pass[best];
    level_pass[best] += STRIDE_BIG / level_weight[best];
    __atomic_store_n(&ready_count, ready_count - 1, __ATOMIC_RELAXED);
    return list_entry(node, struct thread, run_node);
}

/*
 * A thread was just put on the run queue: make sure some CPU notices
 * soon (sched_lock held). Preference: this CPU, if it is idling (the
 * common case on one CPU: an interrupt woke a thread while the CPU
 * halted), else any other idling CPU. If none idles, all are busy, and the
 * thread waits until a time slice ends - nobody needs waking.
 */
static void claim_idle_cpu(void)
{
    assert_sched_locked();
    uint64_t candidates = idle_cpus & smp_online_cpus();
    if (candidates == 0)
        return;
    uint32_t me = this_cpu_index();
    uint32_t target = (candidates & cpu_bit(me)) ? me : (uint32_t)__builtin_ctzll(candidates);
    __atomic_and_fetch(&idle_cpus, ~cpu_bit(target), __ATOMIC_RELAXED);
    if (target == me) {
        this_cpu_set_need_resched(true);    /* switch at the end of the interrupt */
        return;
    }
    struct cpu *c = cpu_at(target);
    __atomic_store_n(&c->need_resched, 1, __ATOMIC_RELEASE);
    smp_kick(target);
}

/*
 * `t` just became ready, and no CPU idles (claim_idle_cpu found none).
 * If some CPU runs a thread of a LOWER level than t's, make the one
 * running the lowest switch now rather than at the end of its slice: a
 * high-priority thread that woke up shouldn't wait for a busy normal one
 * (sched_lock held). The switch itself still goes through the levels'
 * passes, so this can't starve anyone; it only shortens the wait.
 */
static void preempt_for(const struct thread *t)
{
    assert_sched_locked();
    if (t->priority == SCHED_PRIORITY_IDLE)
        return;
    uint64_t online = smp_online_cpus();
    int target = -1;
    uint8_t lowest = t->priority;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        if (!(online & cpu_bit(i)))
            continue;
        struct cpu *c = cpu_at(i);
        if (c == NULL || c->current == NULL || c->current == c->idle)
            continue;
        if (c->current->priority < lowest) {
            lowest = c->current->priority;
            target = (int)i;
        }
    }
    if (target < 0)
        return;
    if ((uint32_t)target == this_cpu_index()) {
        this_cpu_set_need_resched(true);
        return;
    }
    __atomic_store_n(&cpu_at((uint32_t)target)->need_resched, 1, __ATOMIC_RELEASE);
    smp_kick((uint32_t)target);
}

/* A thread was put on a run queue: find it a CPU (sched_lock held). */
static void find_cpu_for(const struct thread *t)
{
    uint64_t idle_before = idle_cpus & smp_online_cpus();
    claim_idle_cpu();
    if (idle_before == 0)
        preempt_for(t);
}

/* --------------------------------------------------------------------------
 * The core: making threads ready, and switching
 * -------------------------------------------------------------------------- */

/* Keep next_wake_tick equal to the earliest deadline (sched_lock held). */
static void update_next_wake(void)
{
    uint64_t tick = list_empty(&sleep_list)
        ? UINT64_MAX
        : list_entry(sleep_list.next, struct thread, sleep_node)->wake_tick;
    __atomic_store_n(&next_wake_tick, tick, __ATOMIC_RELAXED);
}

/* A blocked thread becomes ready (woken up or timed out). */
static void make_ready(struct thread *t, int wait_result)
{
    assert_sched_locked();
    check_thread(t);
    KASSERT(t->state == THREAD_BLOCKED);

    list_remove(&t->run_node);          /* off its wait queue, if any    */
    if (list_node_linked(&t->sleep_node)) {
        list_remove(&t->sleep_node);    /* off the timeout list          */
        update_next_wake();
    }
    t->waiting_on = NULL;
    t->wait_result = wait_result;
    t->state = THREAD_READY;
    run_queue_push(t);
    find_cpu_for(t);
}

static void free_descriptor(struct thread *t)
{
    t->magic = THREAD_DEAD_MAGIC;       /* a later use is caught by check_thread */
    kfree(t);
    __atomic_sub_fetch(&descriptors_live, 1, __ATOMIC_RELEASE);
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
 * Runs in the NEW thread right after every switch, with sched_lock still
 * held by the switch (see "THE LOCK IS HANDED ACROSS THE SWITCH"). It
 * releases the lock, and if the old thread has exited, frees its stack:
 * we are no longer running on it. (A thread can't free its own stack - it
 * would pull the floor from under its own feet.) The freeing happens with
 * interrupts still off but the scheduler lock released; no thread is ever
 * switched out while holding a spinlock, so the memory manager's locks
 * can be taken.
 */
static void finish_switch(void)
{
    struct cpu *c = this_cpu();
    struct thread *previous = c->switching_from;
    c->switching_from = NULL;
    if (previous != NULL)
        previous->on_cpu = false;       /* its registers are saved now */

    bool dead = previous != NULL && previous->state == THREAD_DEAD;
    uint8_t *stack = NULL;
    size_t stack_pages = 0;
    if (dead) {
        /* Gone from `ps` (which reads the list under the lock) before its
         * stack goes. */
        list_remove(&previous->all_node);
        thread_count--;
        stack = previous->stack;
        stack_pages = previous->stack_pages;
        previous->stack = NULL;
    }
    raw_spin_unlock(&sched_lock);
    if (!dead)
        return;

    vmm_free(stack, stack_pages);
    if (previous->process != NULL) {
        /* Its FPU registers are meaningless now. Thread ids are never
         * reused, so a CPU whose fpu_owner_id still names it can never
         * mistake them for someone else's. */
        kfree(previous->fpu_state);
        previous->fpu_state = NULL;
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
 * load at all.
 */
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
    vmm_activate(process_address_space(next->process));
    /* Each program thread has its own FS base (its thread-local storage,
     * see SYS_THREAD). The kernel never uses FS, so the register simply
     * holds the value of the last program thread that ran here; one wrmsr
     * per switch to a program thread is cheaper than tracking it. */
    wrmsr(MSR_FS_BASE, next->fs_base);
    if (c->fpu_owner_id != next->id || next->fpu_cpu != (int32_t)c->index) {
        fpu_restore(next->fpu_state);
        c->fpu_owner_id = next->id;
        next->fpu_cpu = (int32_t)c->index;
    }
}

/*
 * Pick the next thread and switch to it. Interrupts must be off, sched_lock
 * held (it is released before this returns - by finish_switch, in whatever
 * thread runs next on this CPU), and no other spinlock held. The caller
 * has already set current->state:
 *   RUNNING (preempted or yielding): it goes to the back of the run queue
 *   BLOCKED (waiting) or DEAD (exited): it doesn't
 * Returns when the calling thread is chosen again (on any CPU).
 */
static void schedule_locked(void)
{
    assert_irqs_off();
    assert_sched_locked();
    if (this_cpu_preempt_count() != 0)
        panic("schedule() called while holding a spinlock (preempt_count %u)",
              this_cpu_preempt_count());

    struct cpu *c = this_cpu();
    struct thread *previous = c->current;
    check_thread(previous);
    this_cpu_set_need_resched(false);

    if (previous->state == THREAD_RUNNING) {
        previous->state = THREAD_READY;
        if (previous != c->idle)        /* idle is the fallback, never queued */
            run_queue_push(previous);
    }

    struct thread *next = run_queue_pop();
    if (next == NULL) {
        next = c->idle;
        __atomic_or_fetch(&idle_cpus, cpu_bit(c->index), __ATOMIC_RELAXED);
    } else {
        __atomic_and_fetch(&idle_cpus, ~cpu_bit(c->index), __ATOMIC_RELAXED);
    }
    check_thread(next);
    KASSERT(next->state == THREAD_READY);
    /* The run queue holds only threads whose registers are saved; one
     * still marked on a CPU would run twice at once. */
    if (next->on_cpu && next != previous)
        panic("scheduler: thread '%s' picked on CPU %u while still running on CPU %d",
              next->name, c->index, next->cpu);

    next->state = THREAD_RUNNING;
    next->slice_left = slice_ticks;
    next->cpu = (int32_t)c->index;
    if (next == previous) {
        raw_spin_unlock(&sched_lock);
        return;
    }

    context_switches++;
    next->on_cpu = true;
    c->switching_from = previous;
    c->current = next;
    switch_hardware(c, previous, next);
    context_switch(&previous->saved_rsp, next->saved_rsp);

    /* We are back: some thread switched to us - possibly on another CPU,
     * so `c` above may be stale; finish_switch reads this_cpu() again. */
    check_saved_stack(this_cpu_current());
    finish_switch();
}

void sched_irq_exit(void)
{
    /* Interrupts are off here (we are at the end of an interrupt). If the
     * interrupted thread holds a spinlock, the switch waits until it
     * releases it (preempt_enable). */
    if (running && this_cpu_need_resched() && this_cpu_preempt_count() == 0 &&
        this_cpu_current() != NULL) {
        raw_spin_lock(&sched_lock);
        schedule_locked();
    }
}

void sched_preempt(void)
{
    /* Called by preempt_check_resched() when a spinlock is released and a
     * switch was postponed. Not from interrupt handlers: sched_irq_exit()
     * handles those, at the end of the interrupt. */
    if (!running || in_interrupt())
        return;
    uint64_t flags = irq_save();
    if (this_cpu_need_resched() && this_cpu_preempt_count() == 0) {
        raw_spin_lock(&sched_lock);
        schedule_locked();
    }
    irq_restore(flags);
}

/*
 * The part of a timer tick that concerns THIS CPU: charge the tick to its
 * running thread, and end that thread's turn when its slice is used up -
 * but only if someone is waiting for a CPU. With several CPUs every CPU's
 * own local APIC timer calls this; with one, sched_tick() does.
 */
void sched_local_tick(void)
{
    assert_irqs_off();
    if (!running)
        return;
    struct cpu *c = this_cpu();
    struct thread *t = c->current;
    if (t == NULL)
        return;                         /* this CPU isn't scheduling yet */

    /* The CPU's total first, then the thread's: someone reading the idle
     * thread's count and THEN the total (sched_cpu_snapshot) never sees
     * more idle ticks than total ones. x86 keeps stores in program order
     * as seen by other CPUs; the compiler barrier keeps the compiler from
     * swapping them. */
    c->ticks_charged++;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    t->cpu_ticks++;
    bool waiting = __atomic_load_n(&ready_count, __ATOMIC_RELAXED) > 0;
    if (t == c->idle) {
        /* The safety net from "WHICH CPU RUNS A WOKEN THREAD?". */
        if (waiting)
            this_cpu_set_need_resched(true);
    } else if (t->slice_left > 0 && --t->slice_left == 0) {
        if (waiting)
            this_cpu_set_need_resched(true);
        else
            t->slice_left = slice_ticks;     /* nobody waiting: keep going */
    }
}

/* The machine-wide part of a timer tick (the PIT or the boot CPU's local
 * APIC timer, on the boot CPU - see timer.c). */
void sched_tick(uint64_t now)
{
    assert_irqs_off();
    if (!running)
        return;

    /* Wake every thread whose deadline has come. The list is sorted, so
     * we stop at the first one that has to wait longer. The peek at
     * next_wake_tick keeps the common case - nobody due - free of the
     * lock (a deadline added meanwhile is caught by the next tick). */
    if (__atomic_load_n(&next_wake_tick, __ATOMIC_RELAXED) > now)
        goto local;
    raw_spin_lock(&sched_lock);
    while (!list_empty(&sleep_list)) {
        struct thread *t = list_entry(sleep_list.next, struct thread, sleep_node);
        if (t->wake_tick > now)
            break;
        make_ready(t, -ETIMEDOUT);
    }
    raw_spin_unlock(&sched_lock);

local:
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

/* Insert into the timeout list, keeping it sorted by deadline. Threads
 * with equal deadlines stay in arrival order (fair). */
static void add_to_sleep_list(struct thread *t, uint64_t deadline)
{
    t->wake_tick = deadline;
    struct list_node *position = &sleep_list;     /* default: at the end */
    list_for_each(node, &sleep_list) {
        if (list_entry(node, struct thread, sleep_node)->wake_tick > deadline) {
            position = node;
            break;
        }
    }
    list_insert_before(position, &t->sleep_node);
    update_next_wake();
}

/*
 * The heart of every wait. Called with interrupts off and sched_lock held;
 * `lock` (if any) is the caller's, held as well. Queues the calling thread,
 * releases `lock`, and switches away. Returns - with BOTH locks released -
 * when woken, timed out or interrupted (or at once, if there's no need to
 * wait at all).
 */
/* block_locked's `interruptible`: what may end the wait early. */
#define WAIT_UNINTERRUPTIBLE  0
#define WAIT_KILLABLE         1         /* a stop request                    */
#define WAIT_SIGNALS          2         /* a stop request or a signal        */

static int block_locked(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline,
                        uint8_t interruptible)
{
    assert_sched_locked();
    struct thread *self = this_cpu_current();
    KASSERT(self != this_cpu()->idle);  /* the idle thread must never block */

    int early = 0;
    if ((interruptible != WAIT_UNINTERRUPTIBLE && self->stop_requested) ||
        (interruptible == WAIT_SIGNALS && self->signal_pending))
        early = -EINTR;                 /* asked to stop: don't start waiting */
    else if (deadline != WAIT_FOREVER && deadline <= timer_ticks())
        early = -ETIMEDOUT;             /* already too late: don't sleep */
    if (early != 0) {
        raw_spin_unlock(&sched_lock);
        if (lock != NULL)
            spin_unlock(lock);
        return early;
    }

    self->state = THREAD_BLOCKED;
    self->wait_result = 0;
    self->interruptible = interruptible;
    if (queue != NULL) {
        list_push_back(&queue->waiters, &self->run_node);
        self->waiting_on = queue;
    }
    if (deadline != WAIT_FOREVER)
        add_to_sleep_list(self, deadline);

    /* Now that we are on the queue, a wake-up can't be lost: whoever wakes
     * us needs sched_lock, which we hold until we are switched out. So the
     * caller's lock can go now (interrupts stay off: spin_unlock won't
     * switch threads). */
    if (lock != NULL)
        spin_unlock(lock);
    schedule_locked();
    self->interruptible = WAIT_UNINTERRUPTIBLE;
    return self->wait_result;
}

static int block_current(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline,
                         uint8_t interruptible)
{
    assert_irqs_off();
    if (!running)
        panic("wait_queue_wait() before the scheduler started");
    if (in_interrupt())
        panic("wait_queue_wait() inside an interrupt handler");
    /* The only spinlock allowed is the one we are about to release. */
    if (this_cpu_preempt_count() != (lock ? 1u : 0u))
        panic("thread '%s' tried to sleep while holding a spinlock", thread_current_name());
    if (lock != NULL)
        KASSERT(spin_is_locked(lock));
    KASSERT(queue != NULL || deadline != WAIT_FOREVER);   /* would sleep forever */

    raw_spin_lock(&sched_lock);
    int result = block_locked(queue, lock, deadline, interruptible);
    if (lock != NULL)
        spin_lock(lock);
    return result;
}

int wait_queue_wait(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline)
{
    return block_current(queue, lock, deadline, WAIT_UNINTERRUPTIBLE);
}

int wait_queue_wait_interruptible(struct wait_queue *queue, struct spinlock *lock,
                                  uint64_t deadline)
{
    return block_current(queue, lock, deadline, WAIT_SIGNALS);
}

int wait_queue_wait_killable(struct wait_queue *queue, struct spinlock *lock,
                             uint64_t deadline)
{
    return block_current(queue, lock, deadline, WAIT_KILLABLE);
}

static struct thread *wake_one_locked(struct wait_queue *queue)
{
    if (list_empty(&queue->waiters))
        return NULL;
    struct thread *t = list_entry(queue->waiters.next, struct thread, run_node);
    KASSERT(t->waiting_on == queue);
    make_ready(t, 0);
    return t;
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
    raw_spin_lock(&sched_lock);
    struct thread *t = wake_one_locked(queue);
    raw_spin_unlock(&sched_lock);
    return t;
}

size_t wait_queue_wake_all(struct wait_queue *queue)
{
    assert_irqs_off();
    raw_spin_lock(&sched_lock);
    size_t woken = wake_all_locked(queue);
    raw_spin_unlock(&sched_lock);
    return woken;
}

/* --------------------------------------------------------------------------
 * Creating and ending threads
 * -------------------------------------------------------------------------- */

/*
 * The first code every new thread runs (reached by the "ret" at the end
 * of context_switch). Interrupts are still off, and sched_lock still held,
 * from the switch.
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
    __atomic_add_fetch(&descriptors_live, 1, __ATOMIC_RELAXED);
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
    KASSERT(running);
    KASSERT(entry != NULL);

    struct thread *t = thread_allocate(name, entry, argument);
    if (t == NULL)
        return NULL;
    t->references = 2;                  /* alive + the creator's handle */
    struct thread *creator = thread_current();
    t->cred = creator != NULL ? creator->cred : CRED_ROOT;

    if (process != NULL) {
        t->fpu_state = kmalloc(FPU_STATE_SIZE);    /* kmalloc aligns to 16 */
        if (t->fpu_state == NULL) {
            vmm_free(t->stack, t->stack_pages);
            free_descriptor(t);
            return NULL;
        }
        fpu_init_state(t->fpu_state);
        t->process = process;
        t->cred = process_cred(process);
        process_thread_acquired(process);
    }
    return t;
}

void thread_start_prepared(struct thread *t)
{
    check_thread(t);
    KASSERT(t->state == THREAD_READY && !list_node_linked(&t->all_node));
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    t->id = next_thread_id++;
    list_push_back(&all_threads, &t->all_node);
    thread_count++;
    run_queue_push(t);
    find_cpu_for(t);
    raw_spin_unlock(&sched_lock);
    irq_restore(flags);
    /* If this CPU was idle (claim_idle_cpu chose it), switch now. */
    preempt_check_resched();
}

void thread_discard_prepared(struct thread *t)
{
    check_thread(t);
    KASSERT(t->state == THREAD_READY && !list_node_linked(&t->all_node));
    vmm_free(t->stack, t->stack_pages);
    t->stack = NULL;
    if (t->process != NULL) {
        kfree(t->fpu_state);
        t->fpu_state = NULL;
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

    /* `state` changes only under sched_lock, and thread_exit() wakes
     * exit_waiters under it: checking and queueing under the same lock
     * can't miss the exit. */
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    while (t->state != THREAD_DEAD) {
        block_locked(&t->exit_waiters, NULL, WAIT_FOREVER, false);
        raw_spin_lock(&sched_lock);
    }
    int code = t->exit_code;
    raw_spin_unlock(&sched_lock);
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

    raw_spin_lock(&sched_lock);
    self->exit_code = exit_code;
    self->state = THREAD_DEAD;
    wake_all_locked(&self->exit_waiters);
    schedule_locked();                  /* never comes back: we are DEAD */
    panic("dead thread '%s' was scheduled again", self->name);
}

/* `t` runs on another CPU right now: interrupt that CPU (sched_lock held).
 * On the way back to the program the interrupt passes through
 * process_return_to_user_check, which acts on a kill or a suspend. */
static void kick_locked(struct thread *t)
{
    if (t->state == THREAD_RUNNING && t->cpu >= 0 && (uint32_t)t->cpu != this_cpu_index())
        smp_kick((uint32_t)t->cpu);
}

void thread_interrupt(struct thread *t)
{
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    check_thread(t);
    /* Set under the lock that block_locked() checks it under: a thread
     * that is just about to wait either sees the request, or is already
     * queued and gets woken here. */
    t->stop_requested = true;
    if (t->state == THREAD_BLOCKED && t->interruptible != WAIT_UNINTERRUPTIBLE)
        make_ready(t, -EINTR);
    else
        kick_locked(t);
    raw_spin_unlock(&sched_lock);
    irq_restore(flags);
}

void thread_signal(struct thread *t)
{
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    check_thread(t);
    /* As thread_interrupt, for a signal: only waits that accept signals
     * end (block_locked checks the flag under this lock). */
    t->signal_pending = true;
    if (t->state == THREAD_BLOCKED && t->interruptible == WAIT_SIGNALS)
        make_ready(t, -EINTR);
    else
        kick_locked(t);
    raw_spin_unlock(&sched_lock);
    irq_restore(flags);
}

void thread_kick(struct thread *t)
{
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    check_thread(t);
    kick_locked(t);
    raw_spin_unlock(&sched_lock);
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
    raw_spin_lock(&sched_lock);
    check_thread(t);
    KASSERT(t->process != NULL);        /* only program threads (idle threads keep theirs) */
    if (t->priority != priority) {
        if (t->state == THREAD_READY && list_node_linked(&t->run_node)) {
            /* Waiting for a CPU: move it to its new level's queue. */
            list_remove(&t->run_node);
            __atomic_store_n(&ready_count, ready_count - 1, __ATOMIC_RELAXED);
            t->priority = priority;
            run_queue_push(t);
            find_cpu_for(t);
        } else {
            t->priority = priority;     /* used the next time it is queued */
        }
    }
    raw_spin_unlock(&sched_lock);
    irq_restore(flags);
    preempt_check_resched();
}

void thread_yield(void)
{
    if (!running)
        return;
    sched_assert_may_block();
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    schedule_locked();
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

/* --------------------------------------------------------------------------
 * Start-up and the idle threads
 * -------------------------------------------------------------------------- */

/*
 * Each CPU's idle thread runs this when no other thread is ready. It halts
 * the CPU until an interrupt comes; if that interrupt made a thread ready,
 * the scheduler switches to it at the end of the interrupt. The check and
 * the halt happen with interrupts off, and "sti; hlt" re-enables them in
 * one step, so a wake-up between the check and the halt can't be missed:
 * a kick (IPI) sent in that gap stays pending and ends the halt at once.
 */
__attribute__((noreturn)) static void idle_loop(void)
{
    uint32_t me = this_cpu_index();
    for (;;) {
        interrupts_disable();
        raw_spin_lock(&sched_lock);
        if (ready_count > 0) {
            schedule_locked();          /* releases the lock */
            continue;
        }
        /* Nothing to do: be found by the next wake-up. */
        __atomic_or_fetch(&idle_cpus, cpu_bit(me), __ATOMIC_RELAXED);
        raw_spin_unlock(&sched_lock);
        cpu_enable_interrupts_and_halt();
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
    __atomic_add_fetch(&descriptors_live, 1, __ATOMIC_RELAXED);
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

void sched_init(uint8_t *boot_stack, size_t boot_stack_pages)
{
    assert_irqs_off();
    KASSERT(!running);

    slice_ticks = (uint32_t)timer_ms_to_ticks(SCHED_SLICE_MS);
    if (slice_ticks == 0)
        slice_ticks = 1;

    /* The code running right now becomes thread 1, "main". It already has
     * a stack (allocated in kmain); its registers get saved the first time
     * it is switched out, like any other thread. */
    struct thread *main_thread = adopt_running_code("main", boot_stack, boot_stack_pages);
    if (main_thread == NULL)
        panic("sched_init: out of memory");
    main_thread->id = next_thread_id++;
    main_thread->cpu = 0;
    list_push_back(&all_threads, &main_thread->all_node);
    thread_count++;

    /* The boot CPU's idle thread: id 0, never in the run queue, never
     * exits. (Every CPU's idle thread has id 0; `ps` shows the CPU.) */
    struct thread *idle = thread_allocate("idle", idle_main, NULL);
    if (idle == NULL)
        panic("sched_init: out of memory");
    idle->id = 0;
    idle->references = 1;
    idle->handle_released = true;
    list_push_back(&all_threads, &idle->all_node);
    thread_count++;

    struct cpu *c = this_cpu();
    c->idle = idle;
    c->current = main_thread;
    c->online_since = timer_ticks();
    running = true;
}

bool sched_prepare_cpu(struct cpu *c)
{
    KASSERT(running);
    /* The CPU already runs on c->boot_stack (smp.c); that code becomes its
     * idle thread, so the thread needs no stack of its own. */
    struct thread *idle = adopt_running_code("idle", c->boot_stack, c->boot_stack_pages);
    if (idle == NULL)
        return false;
    idle->id = 0;
    idle->cpu = (int32_t)c->index;
    c->idle = idle;

    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    list_push_back(&all_threads, &idle->all_node);
    thread_count++;
    raw_spin_unlock(&sched_lock);
    irq_restore(flags);
    return true;
}

void sched_enter_cpu(struct cpu *c)
{
    assert_irqs_off();
    KASSERT(c == this_cpu() && c->idle != NULL);
    c->current = c->idle;
    c->online_since = timer_ticks();
    smp_cpu_online(c);                  /* the boot CPU may stop waiting */
    idle_loop();
}

/* --------------------------------------------------------------------------
 * Statistics
 * -------------------------------------------------------------------------- */

/*
 * How deep has this stack ever been? Stacks start out zero-filled
 * (vmm_alloc), so we look for the lowest non-zero word. A rough but
 * useful measure: it shows how close a thread came to overflowing.
 */
static size_t stack_high_water(const struct thread *t)
{
    if (t->stack == NULL)
        return 0;
    const uint64_t *word = (const uint64_t *)t->stack;
    size_t words = t->stack_pages * PAGE_SIZE / sizeof(uint64_t);
    size_t i = 0;
    while (i < words && word[i] == 0)
        i++;
    return (words - i) * sizeof(uint64_t);
}

size_t thread_snapshot(struct thread_info *out, size_t max)
{
    size_t count = 0;
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    list_for_each(node, &all_threads) {
        if (count == max)
            break;
        const struct thread *t = list_entry(node, struct thread, all_node);
        struct thread_info *info = &out[count++];
        info->id = t->id;
        memcpy(info->name, t->name, THREAD_NAME_MAX);
        info->state = t->state;
        info->cpu = t->state == THREAD_RUNNING ? t->cpu : -1;
        info->cpu_ms = timer_ticks_to_ms(t->cpu_ticks);
        info->stack_size = t->stack_pages * PAGE_SIZE;
        info->stack_used = stack_high_water(t);
    }
    raw_spin_unlock(&sched_lock);
    irq_restore(flags);
    return count;
}

uint64_t sched_thread_descriptors(void)
{
    return __atomic_load_n(&descriptors_live, __ATOMIC_ACQUIRE);
}

void sched_get_stats(struct sched_stats *out)
{
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    out->threads = thread_count;
    out->context_switches = context_switches;
    raw_spin_unlock(&sched_lock);
    irq_restore(flags);

    /* Idle and total time summed over the CPUs that schedule threads:
     * with 4 CPUs, one second of uptime is 4 seconds of CPU time. */
    uint64_t now = timer_ticks();
    uint64_t idle_ticks = 0, total_ticks = 0;
    uint32_t cpus = 0;
    uint64_t online = running ? smp_online_cpus() : 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !(online & cpu_bit(i)) || c->idle == NULL)
            continue;
        cpus++;
        idle_ticks += c->idle->cpu_ticks;
        total_ticks += now - c->online_since;
    }
    out->cpus = cpus;
    out->idle_ms = timer_ticks_to_ms(idle_ticks);
    out->total_ms = timer_ticks_to_ms(total_ticks);
}

size_t sched_cpu_snapshot(struct cpu_sched_info *out, size_t max)
{
    if (!running)
        return 0;
    uint64_t now = timer_ticks();
    uint64_t online = smp_online_cpus();
    size_t count = 0;
    /* Under the lock: a CPU's `current` changes only under it, and a
     * thread that is current somewhere can't be freed. */
    uint64_t flags = irq_save();
    raw_spin_lock(&sched_lock);
    for (uint32_t i = 0; i < MAX_CPUS && count < max; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !(online & cpu_bit(i)) || c->idle == NULL || c->current == NULL)
            continue;
        struct cpu_sched_info *info = &out[count++];
        info->index = c->index;
        info->apic_id = c->apic_id;
        memcpy(info->running, c->current->name, THREAD_NAME_MAX);
        uint64_t total = now - c->online_since;
        uint64_t idle = c->idle->cpu_ticks;
        info->busy_percent = total > idle ? (total - idle) * 100 / total : 0;
        /* The cumulative counters for SYS_CPU_STATS: idle FIRST, then the
         * total (see sched_local_tick), so idle <= total in every sample. */
        info->idle_ticks = __atomic_load_n(&c->idle->cpu_ticks, __ATOMIC_ACQUIRE);
        info->total_ticks = __atomic_load_n(&c->ticks_charged, __ATOMIC_ACQUIRE);
        info->online_ms = timer_ticks_to_ms(c->online_since);
        info->timer_ticks = c->timer_ticks;
        info->ipis = c->ipis_received;
        info->shootdowns = c->shootdowns;
    }
    raw_spin_unlock(&sched_lock);
    irq_restore(flags);
    return count;
}
