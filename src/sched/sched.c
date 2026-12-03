/*
 * sched.c - threads and the scheduler. Read thread.h and wait.h first.
 *
 * HOW THE PIECES FIT
 *   run_queue    READY threads, in the order they get the CPU (FIFO)
 *   sleep_list   BLOCKED threads that have a deadline, sorted by deadline,
 *                so the timer only has to look at the front
 *   all_threads  every thread that exists (for `ps`)
 *   current      the RUNNING thread
 *
 * schedule() is the only place that switches threads. It is reached in
 * three ways:
 *   - VOLUNTARILY: a thread blocks (wait_queue_wait), yields or exits
 *   - PREEMPTION: at the end of an interrupt (sched_irq_exit), if the
 *     timer decided the time slice is over, or a woken thread should run
 *   - POSTPONED PREEMPTION: when a spinlock is released (see preempt.h)
 *
 * PROTECTING THE SCHEDULER'S DATA
 * The lists above are changed by threads AND by interrupt handlers (the
 * timer wakes sleepers, the keyboard wakes readers). LearnOS runs on one
 * CPU, so turning interrupts off is enough to make a group of changes
 * atomic: nothing else can run. Every function here that touches the
 * lists requires interrupts off, and checks it (assert_irqs_off).
 * A multi-CPU kernel would need a real lock here as well.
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

#define THREAD_MAGIC      0x5448524541444f4bull   /* "THREADOK" */
#define THREAD_DEAD_MAGIC 0x4445414454485244ull   /* freed descriptor */

/* The counters from preempt.h. */
volatile uint32_t preempt_count;
volatile bool need_resched;

static struct list_node run_queue   = LIST_INIT(run_queue);
static struct list_node sleep_list  = LIST_INIT(sleep_list);
static struct list_node all_threads = LIST_INIT(all_threads);

static struct thread *current;
static struct thread *idle_thread;

/* The thread we are switching AWAY from; read by the thread we switch TO
 * (in finish_switch), which may need to clean it up. */
static struct thread *switching_from;

/* Whose FPU/SSE registers are in the CPU right now (see switch_hardware). */
static struct thread *fpu_owner;

static bool     running;            /* has sched_init() run? */
static uint64_t next_thread_id = 1;
static uint64_t thread_count;
static uint64_t context_switches;
static uint64_t start_tick;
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

bool sched_started(void)
{
    return running;
}

struct thread *thread_current(void)
{
    return current;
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
    if (!running || !thread_pointer_plausible(current))
        return NULL;
    return current;
}

const char *thread_current_name(void)
{
    /* Used by crash reports: must work even if `current` is damaged. */
    if (!running || !thread_pointer_plausible(current))
        return "(none)";
    return current->name;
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

void sched_assert_may_block(void)
{
    if (!running)
        panic("cannot block before the scheduler has started");
    if (in_interrupt())
        panic("cannot block inside an interrupt handler");
    if (!interrupts_enabled())
        panic("thread '%s' tried to block with interrupts disabled", current->name);
    if (preempt_count != 0)
        panic("thread '%s' tried to block while holding a spinlock", current->name);
}

/* --------------------------------------------------------------------------
 * The core: making threads ready, and switching
 * -------------------------------------------------------------------------- */

/* A blocked thread becomes ready (woken up or timed out). */
static void make_ready(struct thread *t, int wait_result)
{
    assert_irqs_off();
    check_thread(t);
    KASSERT(t->state == THREAD_BLOCKED);

    list_remove(&t->run_node);          /* off its wait queue, if any    */
    list_remove(&t->sleep_node);        /* off the timeout list, if any  */
    t->waiting_on = NULL;
    t->wait_result = wait_result;
    t->state = THREAD_READY;
    list_push_back(&run_queue, &t->run_node);

    /* If the CPU is idling, switch to the woken thread right away (at the
     * end of the current interrupt, or the next scheduling point). */
    if (current == idle_thread)
        need_resched = true;
}

static void free_descriptor(struct thread *t)
{
    t->magic = THREAD_DEAD_MAGIC;       /* a later use is caught by check_thread */
    kfree(t);
}

/* Drop one reference (interrupts off). */
static void thread_put(struct thread *t)
{
    assert_irqs_off();
    KASSERT(t->references > 0);
    if (--t->references == 0)
        free_descriptor(t);
}

/*
 * Runs in the NEW thread right after every switch. If the old thread has
 * exited, its stack can be freed now: we are no longer running on it.
 * (A thread can't free its own stack - it would pull the floor from under
 * its own feet.) This is safe with interrupts off: no thread is ever
 * switched out while holding a spinlock, so the memory manager's locks are
 * all free at this moment.
 */
static void finish_switch(void)
{
    struct thread *previous = switching_from;
    switching_from = NULL;
    if (previous == NULL || previous->state != THREAD_DEAD)
        return;

    list_remove(&previous->all_node);
    thread_count--;
    vmm_free(previous->stack, previous->stack_pages);
    previous->stack = NULL;
    if (previous->process != NULL) {
        /* Its FPU registers in the CPU are now meaningless. */
        if (fpu_owner == previous)
            fpu_owner = NULL;
        kfree(previous->fpu_state);
        previous->fpu_state = NULL;
        struct process *process = previous->process;
        previous->process = NULL;
        process_thread_released(process);
    }
    thread_put(previous);               /* the "alive" reference */
}

/*
 * Prepare the hardware for running `next`:
 *  - its kernel stack, for interrupts and syscalls from user mode
 *  - its address space (CR3): its process's, or the kernel's
 *  - its FPU/SSE registers. Done LAZILY: the kernel never uses the FPU,
 *    so when we switch from program A to kernel threads and back to A,
 *    A's registers are still in the CPU and nothing needs to be copied.
 *    Only when a DIFFERENT program runs do we save the old owner's
 *    registers and load the new one's.
 */
static void switch_hardware(struct thread *next)
{
    /*
     * A kernel thread keeps whatever address space is loaded ("lazy TLB",
     * as in Linux): it only ever touches the kernel half, which is the
     * same in every address space. Loading the kernel's CR3 would throw
     * away the TLB entries of the program that ran before - and when that
     * program is next (the usual case: a program, a short kernel task such
     * as the disk flusher, the program again), they would all have to be
     * refilled. vmm_space_destroy() copes with a space still loaded this
     * way after its process has gone.
     */
    if (next->process == NULL)
        return;
    user_mode_set_kernel_stack((uint64_t)(next->stack + next->stack_pages * PAGE_SIZE));
    vmm_activate(process_address_space(next->process));
    if (fpu_owner != next) {
        if (fpu_owner != NULL)
            fpu_save(fpu_owner->fpu_state);
        fpu_restore(next->fpu_state);
        fpu_owner = next;
    }
}

/*
 * Pick the next thread and switch to it. Interrupts must be off, and no
 * spinlock may be held. The caller has already set current->state:
 *   RUNNING (preempted or yielding): it goes to the back of the run queue
 *   BLOCKED (waiting) or DEAD (exited): it doesn't
 * Returns when the calling thread is chosen again.
 */
static void schedule(void)
{
    assert_irqs_off();
    if (preempt_count != 0)
        panic("schedule() called while holding a spinlock (preempt_count %u)",
              preempt_count);

    struct thread *previous = current;
    check_thread(previous);
    need_resched = false;

    if (previous->state == THREAD_RUNNING) {
        previous->state = THREAD_READY;
        if (previous != idle_thread)    /* idle is the fallback, never queued */
            list_push_back(&run_queue, &previous->run_node);
    }

    struct list_node *node = list_pop_front(&run_queue);
    struct thread *next = node ? list_entry(node, struct thread, run_node) : idle_thread;
    check_thread(next);
    KASSERT(next->state == THREAD_READY || next == idle_thread);

    next->state = THREAD_RUNNING;
    next->slice_left = slice_ticks;
    if (next == previous)
        return;

    context_switches++;
    switching_from = previous;
    current = next;
    switch_hardware(next);
    context_switch(&previous->saved_rsp, next->saved_rsp);

    /* We are back: some other thread switched to us. */
    check_saved_stack(current);
    finish_switch();
}

void sched_irq_exit(void)
{
    /* Interrupts are off here (we are at the end of an interrupt). If the
     * interrupted thread holds a spinlock, the switch waits until it
     * releases it (preempt_enable). */
    if (running && need_resched && preempt_count == 0)
        schedule();
}

void sched_preempt(void)
{
    /* Called by preempt_check_resched() when a spinlock is released and a
     * switch was postponed. Not from interrupt handlers: sched_irq_exit()
     * handles those, at the end of the interrupt. */
    if (!running || in_interrupt())
        return;
    uint64_t flags = irq_save();
    if (need_resched && preempt_count == 0)
        schedule();
    irq_restore(flags);
}

void sched_tick(uint64_t now)
{
    assert_irqs_off();
    if (!running)
        return;

    /* Wake every thread whose deadline has come. The list is sorted, so
     * we stop at the first one that has to wait longer. */
    while (!list_empty(&sleep_list)) {
        struct thread *t = list_entry(sleep_list.next, struct thread, sleep_node);
        if (t->wake_tick > now)
            break;
        make_ready(t, -ETIMEDOUT);
    }

    /* Charge this tick to the running thread, and end its turn when its
     * slice is used up - but only if someone else is waiting. */
    current->cpu_ticks++;
    if (current == idle_thread) {
        if (!list_empty(&run_queue))
            need_resched = true;
    } else if (current->slice_left > 0 && --current->slice_left == 0) {
        if (!list_empty(&run_queue))
            need_resched = true;
        else
            current->slice_left = slice_ticks;   /* nobody waiting: keep going */
    }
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
}

static int block_current(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline,
                         bool interruptible)
{
    assert_irqs_off();
    if (!running)
        panic("wait_queue_wait() before the scheduler started");
    if (in_interrupt())
        panic("wait_queue_wait() inside an interrupt handler");
    /* The only spinlock allowed is the one we are about to release. */
    if (preempt_count != (lock ? 1u : 0u))
        panic("thread '%s' tried to sleep while holding a spinlock", current->name);
    if (lock != NULL)
        KASSERT(spin_is_locked(lock));
    KASSERT(queue != NULL || deadline != WAIT_FOREVER);   /* would sleep forever */

    struct thread *self = current;
    KASSERT(self != idle_thread);          /* the idle thread must never block */

    /* Asked to stop? Then don't start an interruptible wait at all. */
    if (interruptible && self->stop_requested)
        return -EINTR;

    /* Already too late? Then don't sleep at all. */
    if (deadline != WAIT_FOREVER && deadline <= timer_ticks())
        return -ETIMEDOUT;

    self->state = THREAD_BLOCKED;
    self->wait_result = 0;
    self->interruptible = interruptible;
    if (queue != NULL) {
        list_push_back(&queue->waiters, &self->run_node);
        self->waiting_on = queue;
    }
    if (deadline != WAIT_FOREVER)
        add_to_sleep_list(self, deadline);

    /* Now that we are on the queue, a wake-up can't be lost: release the
     * lock (interrupts stay off) and let other threads run. */
    if (lock != NULL)
        spin_unlock(lock);
    schedule();
    self->interruptible = false;
    if (lock != NULL)
        spin_lock(lock);

    return self->wait_result;
}

int wait_queue_wait(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline)
{
    return block_current(queue, lock, deadline, false);
}

int wait_queue_wait_interruptible(struct wait_queue *queue, struct spinlock *lock,
                                  uint64_t deadline)
{
    return block_current(queue, lock, deadline, true);
}

struct thread *wait_queue_wake_one(struct wait_queue *queue)
{
    assert_irqs_off();
    if (list_empty(&queue->waiters))
        return NULL;
    struct thread *t = list_entry(queue->waiters.next, struct thread, run_node);
    KASSERT(t->waiting_on == queue);
    make_ready(t, 0);
    return t;
}

size_t wait_queue_wake_all(struct wait_queue *queue)
{
    size_t woken = 0;
    while (wait_queue_wake_one(queue) != NULL)
        woken++;
    return woken;
}

/* --------------------------------------------------------------------------
 * Creating and ending threads
 * -------------------------------------------------------------------------- */

/*
 * The first code every new thread runs (reached by the "ret" at the end
 * of context_switch). Interrupts are still off from schedule().
 */
__attribute__((noreturn)) static void thread_start(void)
{
    finish_switch();                    /* as after every switch */
    interrupts_enable();
    struct thread *self = current;
    int code = self->entry(self->argument);
    thread_exit(code);
}

static void copy_name(char *destination, const char *name)
{
    strlcpy(destination, name ? name : "(unnamed)", THREAD_NAME_MAX);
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

    t->magic = THREAD_MAGIC;
    copy_name(t->name, name);
    t->stack = stack;
    t->stack_pages = THREAD_STACK_PAGES;
    t->entry = entry;
    t->argument = argument;
    t->state = THREAD_READY;
    list_node_init(&t->run_node);
    list_node_init(&t->sleep_node);
    list_node_init(&t->all_node);
    wait_queue_init(&t->exit_waiters, "thread exit");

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

static struct thread *create_thread(const char *name, thread_entry_t entry,
                                    void *argument, struct process *process)
{
    KASSERT(running);
    KASSERT(entry != NULL);

    struct thread *t = thread_allocate(name, entry, argument);
    if (t == NULL)
        return NULL;
    t->references = 2;                  /* alive + the creator's handle */

    if (process != NULL) {
        t->fpu_state = kmalloc(FPU_STATE_SIZE);    /* kmalloc aligns to 16 */
        if (t->fpu_state == NULL) {
            vmm_free(t->stack, t->stack_pages);
            free_descriptor(t);
            return NULL;
        }
        fpu_init_state(t->fpu_state);
        t->process = process;
        process_thread_acquired(process);
    }

    uint64_t flags = irq_save();
    t->id = next_thread_id++;
    list_push_back(&all_threads, &t->all_node);
    thread_count++;
    list_push_back(&run_queue, &t->run_node);
    if (current == idle_thread)
        need_resched = true;
    irq_restore(flags);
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
    if (t->handle_released)
        panic("thread '%s': handle released twice (joined or detached twice)", t->name);
    t->handle_released = true;
    thread_put(t);
}

int thread_join(struct thread *t)
{
    sched_assert_may_block();
    check_thread(t);
    if (t == current)
        panic("thread '%s' tried to join itself (it would wait forever)", t->name);

    uint64_t flags = irq_save();
    while (t->state != THREAD_DEAD)
        wait_queue_wait(&t->exit_waiters, NULL, WAIT_FOREVER);
    int code = t->exit_code;
    release_handle(t);
    irq_restore(flags);
    return code;
}

void thread_detach(struct thread *t)
{
    uint64_t flags = irq_save();
    release_handle(t);
    irq_restore(flags);
}

void thread_exit(int exit_code)
{
    interrupts_disable();
    struct thread *self = current;
    if (self == idle_thread)
        panic("the idle thread must never exit");
    if (preempt_count != 0)
        panic("thread '%s' exited while holding a spinlock", self->name);

    self->exit_code = exit_code;
    self->state = THREAD_DEAD;
    wait_queue_wake_all(&self->exit_waiters);
    schedule();                         /* never comes back: we are DEAD */
    panic("dead thread '%s' was scheduled again", self->name);
}

void thread_interrupt(struct thread *t)
{
    uint64_t flags = irq_save();
    check_thread(t);
    t->stop_requested = true;
    if (t->state == THREAD_BLOCKED && t->interruptible)
        make_ready(t, -EINTR);
    irq_restore(flags);
}

void thread_yield(void)
{
    if (!running)
        return;
    sched_assert_may_block();
    uint64_t flags = irq_save();
    schedule();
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
 * Start-up and the idle thread
 * -------------------------------------------------------------------------- */

/*
 * Runs when no other thread is ready. It halts the CPU until an interrupt
 * comes; if that interrupt made a thread ready, the scheduler switches to
 * it at the end of the interrupt. The check and the halt happen with
 * interrupts off, and "sti; hlt" re-enables them in one step, so a wake-up
 * between the check and the halt can't be missed (see cpu.h).
 */
static int idle_main(void *argument)
{
    (void)argument;
    for (;;) {
        interrupts_disable();
        if (!list_empty(&run_queue))
            schedule();
        else
            cpu_enable_interrupts_and_halt();
    }
    __builtin_unreachable();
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
    struct thread *main_thread = kzalloc(sizeof *main_thread);
    if (main_thread == NULL)
        panic("sched_init: out of memory");
    main_thread->magic = THREAD_MAGIC;
    main_thread->id = next_thread_id++;
    copy_name(main_thread->name, "main");
    main_thread->stack = boot_stack;
    main_thread->stack_pages = boot_stack_pages;
    main_thread->state = THREAD_RUNNING;
    /* A full time slice, like every thread gets when it is switched in.
     * Left at 0 (kzalloc), the first timer tick would see "slice used up"
     * and preempt main immediately - harmless, but not what was meant. */
    main_thread->slice_left = slice_ticks;
    main_thread->references = 1;        /* alive; nobody holds a handle */
    main_thread->handle_released = true;
    list_node_init(&main_thread->run_node);
    list_node_init(&main_thread->sleep_node);
    wait_queue_init(&main_thread->exit_waiters, "thread exit");
    list_push_back(&all_threads, &main_thread->all_node);
    thread_count++;

    /* The idle thread: id 0, never in the run queue, never exits. */
    idle_thread = thread_allocate("idle", idle_main, NULL);
    if (idle_thread == NULL)
        panic("sched_init: out of memory");
    idle_thread->id = 0;
    idle_thread->references = 1;
    idle_thread->handle_released = true;
    list_push_back(&all_threads, &idle_thread->all_node);
    thread_count++;

    current = main_thread;
    start_tick = timer_ticks();
    running = true;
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
    list_for_each(node, &all_threads) {
        if (count == max)
            break;
        const struct thread *t = list_entry(node, struct thread, all_node);
        struct thread_info *info = &out[count++];
        info->id = t->id;
        memcpy(info->name, t->name, THREAD_NAME_MAX);
        info->state = t->state;
        info->cpu_ms = timer_ticks_to_ms(t->cpu_ticks);
        info->stack_size = t->stack_pages * PAGE_SIZE;
        info->stack_used = stack_high_water(t);
    }
    irq_restore(flags);
    return count;
}

void sched_get_stats(struct sched_stats *out)
{
    uint64_t flags = irq_save();
    out->threads = thread_count;
    out->context_switches = context_switches;
    out->idle_ms = running ? timer_ticks_to_ms(idle_thread->cpu_ticks) : 0;
    out->total_ms = running ? timer_ticks_to_ms(timer_ticks() - start_tick) : 0;
    irq_restore(flags);
}
