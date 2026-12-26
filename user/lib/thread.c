/*
 * thread.c - threads, thread-local storage, mutexes, condition variables
 * and "once" for programs, on top of SYS_THREAD and SYS_FUTEX
 * (abi/thread.h).
 *
 * MEMORY OF A THREAD
 * thread_create makes ONE mapping per thread and lays it out as
 *
 *   base                                                 base + size
 *   | stack (grows down) ......... | TLS block | TCB | (rest of page)
 *                                  ^stack top  ^TP = the FS base
 *
 * The mapping area keeps an unmapped guard gap below every mapping, so a
 * stack overflow crashes instead of running into another thread's data.
 * When the thread ends, THREAD_EXIT unmaps the whole thing for it (a
 * thread can't free the stack it is running on), so neither a joiner nor
 * a detached thread leaves anything behind.
 *
 * THREAD-LOCAL STORAGE (`__thread int x;`)
 * The x86-64 "variant II" layout: the compiler addresses a TLS variable
 * at a fixed negative offset from the thread pointer TP, which is the FS
 * base; the word AT TP must hold TP itself (code reads %fs:0 to get it).
 * The linker script (user/user.ld) collects the initial values (.tdata)
 * and the zero-filled part (.tbss) between __tls_start and __tls_end, and
 * gives their alignment as __tls_align. Each thread's block is a copy:
 * .tdata copied, .tbss zeroed. The main thread's block is set up by
 * tls_init (called from crt0 before main), normally in a small static
 * area so a program without TLS costs nothing extra.
 *
 * THE LOCKS
 * A mutex is one 32-bit word: 0 free, 1 taken, 2 taken and somebody may
 * be sleeping (Ulrich Drepper's "Futexes Are Tricky", mutex 3). Taking a
 * free mutex and releasing one nobody waits for are single atomic
 * instructions - no system call. Only contention reaches the kernel.
 */
#include <kovalen.h>
#include "abi/thread.h"

/* The thread control block, at TP. `self` must be the first word. */
struct tcb {
    struct tcb *self;
    void       *map_base;       /* the thread's mapping; NULL: main thread */
    int       (*function)(void *);
    void       *argument;
};

extern char __tls_start[], __tdata_end[], __tls_end[], __tls_align[];

/* The TLS segment's own alignment. The compiler's offsets assume the
 * block ends exactly round_up(size, THIS) bytes below TP - not rounded to
 * anything larger - so it is used for that, and only TP itself is aligned
 * further, to 16, for the TCB. */
static size_t tls_segment_alignment(void)
{
    size_t a = (size_t)(uintptr_t)__tls_align;
    return a == 0 ? 1 : a;
}

static size_t tls_alignment(void)
{
    size_t a = tls_segment_alignment();
    return a < 16 ? 16 : a;     /* TP: at least what the TCB needs */
}

static size_t round_up(size_t value, size_t to)
{
    return (value + to - 1) & ~(to - 1);
}

/* Bytes a TLS area must have, wherever it starts. */
static size_t tls_area_size(void)
{
    size_t block = round_up((size_t)(__tls_end - __tls_start), tls_segment_alignment());
    return block + tls_alignment() + sizeof(struct tcb);
}

/* Lay out a TLS block and TCB in [area, area + tls_area_size()); return TP. */
static struct tcb *tls_place(unsigned char *area)
{
    size_t memsz = (size_t)(__tls_end - __tls_start);
    size_t filesz = (size_t)(__tdata_end - __tls_start);
    size_t block = round_up(memsz, tls_segment_alignment());
    uintptr_t tp = round_up((uintptr_t)area + block, tls_alignment());
    unsigned char *start = (unsigned char *)(tp - block);
    memcpy(start, __tls_start, filesz);
    memset(start + filesz, 0, block - filesz);
    struct tcb *tcb = (struct tcb *)tp;
    memset(tcb, 0, sizeof *tcb);
    tcb->self = tcb;
    return tcb;
}

static struct tcb *current_tcb(void)
{
    struct tcb *self;
    __asm__ volatile ("mov %%fs:0, %0" : "=r"(self));
    return self;
}

/* Set once the main thread's TLS works: stdio.c's locks use TLS. */
bool tls_ready;

/* Room for the main thread's TLS when the program has little of it. */
static _Alignas(64) unsigned char main_tls_area[512];

void tls_init(void)
{
    unsigned char *area = main_tls_area;
    if (tls_area_size() > sizeof main_tls_area || tls_alignment() > 64) {
        int error;
        area = memory_map(tls_area_size(), &error);
        if (area == NULL)
            abort_with("no memory for thread-local storage");
    }
    struct tcb *tcb = tls_place(area);
    if (syscall2(SYS_THREAD, THREAD_SET_TLS, tcb) < 0)
        abort_with("could not set up thread-local storage");
    tls_ready = true;
}

/* --------------------------------------------------------------- threads -- */

void thread_exit(int code)
{
    struct tcb *tcb = current_tcb();
    syscall3(SYS_THREAD, THREAD_EXIT, code, tcb->map_base);
    /* Only an unmap error comes back (the mapping was not ours?): end
     * without freeing it, rather than not at all. */
    syscall3(SYS_THREAD, THREAD_EXIT, code, 0);
    for (;;)
        __asm__ volatile ("ud2");
}

/* Where a new thread starts: the kernel enters here with rdi = TP. */
static void __attribute__((noreturn)) thread_start(struct tcb *tcb)
{
    thread_exit(tcb->function(tcb->argument));
}

int thread_create_sized(thread_t *out, int (*function)(void *), void *argument,
                        size_t stack_bytes)
{
    if (out == NULL || function == NULL)
        return -EINVAL;
    if (stack_bytes < THREAD_STACK_MIN)
        stack_bytes = THREAD_STACK_MIN;
    if (stack_bytes > THREAD_STACK_MAX)
        return -EINVAL;
    size_t stack = round_up(stack_bytes, 4096);
    size_t total = stack + round_up(tls_area_size(), 4096);
    int error;
    unsigned char *base = memory_map(total, &error);
    if (base == NULL)
        return error;
    struct tcb *tcb = tls_place(base + stack);
    tcb->map_base = base;
    tcb->function = function;
    tcb->argument = argument;
    uintptr_t stack_top = (uintptr_t)(base + stack) & ~(uintptr_t)15;
    int64_t handle = syscall5(SYS_THREAD, THREAD_CREATE, (uint64_t)(uintptr_t)thread_start,
                              (uint64_t)(uintptr_t)tcb, stack_top, (uint64_t)(uintptr_t)tcb);
    if (handle < 0) {
        memory_unmap(base);     /* no thread was started */
        return (int)handle;
    }
    *out = (thread_t)handle;
    return 0;
}

int thread_create(thread_t *out, int (*function)(void *), void *argument)
{
    return thread_create_sized(out, function, argument, THREAD_STACK_DEFAULT);
}

int thread_join(thread_t thread, int *exit_code)
{
    /* A signal handler that ran meanwhile ends the wait with -EINTR
     * (abi/signal.h): wait on. (Being killed never comes back here.) */
    int r;
    do
        r = (int)syscall4(SYS_THREAD, THREAD_JOIN, thread, exit_code, TIMEOUT_FOREVER);
    while (r == -EINTR);
    return r;
}

int thread_join_timeout(thread_t thread, int *exit_code, uint64_t timeout_ms)
{
    return (int)syscall4(SYS_THREAD, THREAD_JOIN, thread, exit_code, timeout_ms);
}

int thread_detach(thread_t thread)
{
    return (int)syscall2(SYS_THREAD, THREAD_DETACH, thread);
}

int64_t thread_self(void)
{
    return syscall1(SYS_THREAD, THREAD_SELF);
}

int thread_set_name(int64_t id, const char *name)
{
    return (int)syscall3(SYS_THREAD, THREAD_SET_NAME, id, name);
}

long thread_get_name(int64_t id, char *out, size_t size)
{
    return syscall4(SYS_THREAD, THREAD_GET_NAME, id, out, size);
}

/* --------------------------------------------------------------- futexes -- */

int futex_wait(volatile uint32_t *address, uint32_t expected, uint64_t timeout_ms)
{
    return (int)syscall4(SYS_FUTEX, FUTEX_WAIT, address, expected, timeout_ms);
}

int futex_wake(volatile uint32_t *address, uint32_t count)
{
    return (int)syscall3(SYS_FUTEX, FUTEX_WAKE, address, count);
}

/* ---------------------------------------------------------------- mutexes -- */

static uint32_t cas(volatile uint32_t *word, uint32_t expected, uint32_t desired)
{
    __atomic_compare_exchange_n(word, &expected, desired, false,
                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    return expected;            /* the value that was there */
}

void mutex_lock(mutex_t *m)
{
    uint32_t c = cas(&m->state, 0, 1);
    if (c == 0)
        return;                 /* it was free: ours, no system call */
    /* Taken. Mark it "with waiters" (2) and sleep until it is released;
     * whoever takes it after sleeping keeps it at 2, because others may
     * still be asleep - the unlock then wakes one of them. */
    if (c != 2)
        c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        futex_wait(&m->state, 2, TIMEOUT_FOREVER);
        c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    }
}

bool mutex_try_lock(mutex_t *m)
{
    return cas(&m->state, 0, 1) == 0;
}

void mutex_unlock(mutex_t *m)
{
    /* 1 -> 0: nobody waited. 2 -> 0: wake one sleeper. */
    if (__atomic_fetch_sub(&m->state, 1, __ATOMIC_RELEASE) != 1) {
        __atomic_store_n(&m->state, 0, __ATOMIC_RELEASE);
        futex_wake(&m->state, 1);
    }
}

/* ---------------------------------------------------- condition variables -- */
/*
 * A sequence number: a waiter notes it, releases the mutex and sleeps
 * only if it is unchanged; signal and broadcast change it first. A signal
 * between "release" and "sleep" therefore can't be missed - the futex
 * wait sees the new number and returns at once. As with every condition
 * variable, a wake-up may be spurious: callers re-check their condition.
 */
int cond_wait_timeout(cond_t *c, mutex_t *m, uint64_t timeout_ms)
{
    uint32_t seen = __atomic_load_n(&c->sequence, __ATOMIC_ACQUIRE);
    mutex_unlock(m);
    int result = futex_wait(&c->sequence, seen, timeout_ms);
    /* Take the mutex "with waiters": others woken by a broadcast may be
     * queued on it behind us. */
    while (__atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE) != 0)
        futex_wait(&m->state, 2, TIMEOUT_FOREVER);
    return result == -ETIMEDOUT ? -ETIMEDOUT : 0;
}

void cond_wait(cond_t *c, mutex_t *m)
{
    cond_wait_timeout(c, m, TIMEOUT_FOREVER);
}

void cond_signal(cond_t *c)
{
    __atomic_add_fetch(&c->sequence, 1, __ATOMIC_RELEASE);
    futex_wake(&c->sequence, 1);
}

void cond_broadcast(cond_t *c)
{
    __atomic_add_fetch(&c->sequence, 1, __ATOMIC_RELEASE);
    futex_wake(&c->sequence, UINT32_MAX);
}

/* ------------------------------------------------------------------- once -- */

#define ONCE_NOT_YET  0u
#define ONCE_RUNNING  1u
#define ONCE_DONE     2u

void once(once_t *o, void (*function)(void))
{
    if (__atomic_load_n(&o->state, __ATOMIC_ACQUIRE) == ONCE_DONE)
        return;
    if (cas(&o->state, ONCE_NOT_YET, ONCE_RUNNING) == ONCE_NOT_YET) {
        function();
        __atomic_store_n(&o->state, ONCE_DONE, __ATOMIC_RELEASE);
        futex_wake(&o->state, UINT32_MAX);
        return;
    }
    /* Someone else runs it: wait until they are done. */
    while (__atomic_load_n(&o->state, __ATOMIC_ACQUIRE) == ONCE_RUNNING)
        futex_wait(&o->state, ONCE_RUNNING, TIMEOUT_FOREVER);
}
