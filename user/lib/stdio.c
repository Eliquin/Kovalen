/*
 * stdio.c - printf and friends for user programs.
 *
 * Output goes to the console through SYS_CONSOLE_WRITE. A system call is
 * much slower than an ordinary function call (the CPU switches to the
 * kernel and back), so printf collects its characters in a buffer and
 * makes ONE call per printf - which also keeps a line from being mixed up
 * with another program's output.
 *
 * The formatting itself (%d, %s, %x, ...) is the kernel's own code
 * (src/lib/format.c), compiled again for user mode: one implementation,
 * tested once.
 *
 * THREADS (debt K43)
 * A printf longer than the buffer takes several calls, and two threads
 * printing at once could interleave them. So output takes the OUTPUT
 * LOCK for a whole printf (and the keyboard buffer has an INPUT LOCK).
 * The lock is a 32-bit futex word holding its owner's token (a small
 * number each thread gets on first use) - taking a free one is one
 * atomic compare-and-swap, no system call; only contention sleeps in the
 * kernel (SYS_FUTEX). It is RECURSIVE per thread, counted in a
 * thread-local depth that goes up BEFORE the lock is taken and comes down
 * only AFTER it is given back (why: below).
 * A program that builds one line from several calls holds it around
 * them with stdio_lock / stdio_unlock (kovalen.h), like C's flockfile.
 *
 * SIGNAL HANDLERS (abi/signal.h) may call printf, puts and putchar - they
 * are async-signal-safe in the sense that they never deadlock: a handler
 * that interrupts its thread inside printf finds the depth already above
 * zero and goes on without waiting (it may land in the middle of the line
 * the interrupted printf was writing, or, if the thread had not got the
 * lock yet or has just given it back, between another thread's pieces).
 * The depth is above zero for the WHOLE time the thread may hold the
 * lock: it was once lowered first and the lock given back after, and a
 * handler arriving between the two found depth 0, asked for the lock its
 * own thread still held and slept forever (audit 14, M3). The order is
 * kept by compiler signal fences (a handler runs on the same CPU thread,
 * so no CPU fence is needed). Nothing in stdio keeps
 * shared state that a handler could damage (each printf formats into its
 * own buffer on the stack). getchar and readline are NOT safe in a
 * handler (they share the keyboard buffer); neither are malloc and the
 * mutexes.
 */
#include "kovalen.h"
#include "lib/line_edit.h"
#include "lib/format.h"

/* ------------------------------------------------------------- locks -- */

struct recursive_lock {
    volatile uint32_t state;    /* 0 free; else owner token | LOCK_WAITERS */
};
#define LOCK_WAITERS  0x80000000u

static struct recursive_lock output_lock, input_lock;
static uint32_t next_token;                 /* tokens handed out so far */
static __thread uint32_t my_token;
static __thread volatile uint32_t output_depth, input_depth;

/* This thread's token: 1, 2, 3, ... (wraps after 2^31 threads, by when
 * the first ones are long gone). */
static uint32_t token(void)
{
    if (my_token == 0) {
        uint32_t t = __atomic_add_fetch(&next_token, 1, __ATOMIC_RELAXED) & ~LOCK_WAITERS;
        my_token = t != 0 ? t : 1;
    }
    return my_token;
}

static void lock_take(struct recursive_lock *l)
{
    uint32_t me = token();
    uint32_t c = 0;
    if (__atomic_compare_exchange_n(&l->state, &c, me, false, __ATOMIC_ACQUIRE,
                                    __ATOMIC_RELAXED))
        return;                             /* it was free: ours */
    /* Taken. Say "someone waits", sleep while it stays taken, and take it
     * marked as waited-for (others may still sleep: the unlock wakes one). */
    for (;;) {
        if (c == 0) {
            if (__atomic_compare_exchange_n(&l->state, &c, me | LOCK_WAITERS, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
                return;
            continue;                       /* c is the new value */
        }
        if (!(c & LOCK_WAITERS) &&
            !__atomic_compare_exchange_n(&l->state, &c, c | LOCK_WAITERS, false,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            continue;                       /* changed meanwhile: look again */
        futex_wait(&l->state, c | LOCK_WAITERS, TIMEOUT_FOREVER);
        c = 0;
        if (__atomic_compare_exchange_n(&l->state, &c, me | LOCK_WAITERS, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return;
    }
}

static void lock_give(struct recursive_lock *l)
{
    if (__atomic_exchange_n(&l->state, 0, __ATOMIC_RELEASE) & LOCK_WAITERS)
        futex_wake(&l->state, 1);
}

/* Before main's thread-local storage exists (tls_init failing and
 * printing why) there are no other threads: no lock needed. */
extern bool tls_ready;

/* Tests only (stdiotest in signaltest): called while this thread gives
 * the output lock back, where a signal used to deadlock (audit 14, M3). */
void (*stdio_release_hook_for_tests)(void);

/* Depth up, then (from 0) the lock: a handler in between sees depth > 0. */
static void enter(struct recursive_lock *l, volatile uint32_t *depth)
{
    uint32_t was = *depth;
    *depth = was + 1;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    if (was == 0)
        lock_take(l);
}

/* The lock back (at depth 1), THEN depth down: depth > 0 the whole time
 * the lock may be this thread's. */
static void leave(struct recursive_lock *l, volatile uint32_t *depth)
{
    uint32_t was = *depth;
    if (was == 1) {
        lock_give(l);
        if (stdio_release_hook_for_tests != NULL && l == &output_lock)
            stdio_release_hook_for_tests();
    }
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    *depth = was - 1;
}

static void output_begin(void)
{
    if (tls_ready)
        enter(&output_lock, &output_depth);
}

static void output_end(void)
{
    if (tls_ready)
        leave(&output_lock, &output_depth);
}

static void keyboard_begin(void)
{
    if (tls_ready)
        enter(&input_lock, &input_depth);
}

static void keyboard_end(void)
{
    if (tls_ready)
        leave(&input_lock, &input_depth);
}

void stdio_lock(void)
{
    output_begin();
}

void stdio_unlock(void)
{
    output_end();
}

/* ------------------------------------------------------------ output -- */

/* Collects output; flushes to the console when full or at the end. */
struct output_buffer {
    char   data[256];
    size_t used;
    size_t total;
};

static void flush(struct output_buffer *out)
{
    size_t done = 0;
    while (done < out->used) {
        long written = console_write(out->data + done, out->used - done);
        if (written <= 0)
            break;                      /* nothing sensible to do about it */
        done += (size_t)written;
    }
    out->used = 0;
}

static void emit(char c, void *context)
{
    struct output_buffer *out = context;
    if (out->used == sizeof out->data)
        flush(out);
    out->data[out->used++] = c;
    out->total++;
}

int vprintf(const char *format, va_list args)
{
    struct output_buffer out = { .used = 0, .total = 0 };
    output_begin();                     /* the whole text in one piece */
    kvformat(emit, &out, format, args);
    flush(&out);
    output_end();
    return (int)out.total;
}

int printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int n = vprintf(format, args);
    va_end(args);
    return n;
}

size_t vsnprintf(char *buffer, size_t size, const char *format, va_list args)
{
    return kvsnprintf(buffer, size, format, args);
}

size_t snprintf(char *buffer, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    size_t n = kvsnprintf(buffer, size, format, args);
    va_end(args);
    return n;
}

int putchar(int c)
{
    char ch = (char)c;
    output_begin();
    long written = console_write(&ch, 1);
    output_end();
    return written == 1 ? (unsigned char)ch : -EIO;
}

int puts(const char *text)
{
    return printf("%s\n", text);
}

/*
 * Keyboard input. The kernel gives us whatever characters are waiting
 * (at least one); we keep the extras for the next call.
 */
static char   input[64];
static size_t input_start, input_end;

int getchar(void)
{
    keyboard_begin();
    int c;
    if (input_start == input_end) {
        long n = console_read(input, sizeof input);
        if (n <= 0) {
            /* 0 would leave start > end: stop here. It means the end of
             * a redirected input (abi/pipe.h): like Ctrl+D, -EPIPE. */
            keyboard_end();
            return n < 0 ? (int)n : -EPIPE;
        }
        input_start = 0;
        input_end = (size_t)n;
    }
    c = (unsigned char)input[input_start++];
    keyboard_end();
    return c;
}

/* The program's history of entered lines (Up/Down bring them back). */
static struct line_history history;

static long readline_locked(char *buffer, size_t capacity);

static void echo(const char *text, size_t length, void *context)
{
    (void)context;
    console_write(text, length);
}

long readline(char *buffer, size_t capacity)
{
    if (capacity == 0)
        return -EINVAL;
    keyboard_begin();                   /* the history and the line are ours */
    long result = readline_locked(buffer, capacity);
    keyboard_end();
    return result;
}

static long readline_locked(char *buffer, size_t capacity)
{
    static const struct line_edit_io io = { .write = echo, .context = NULL };
    struct line_editor editor;
    line_edit_start(&editor, buffer, capacity, &history, &io);
    for (;;) {
        int c = getchar();
        if (c < 0)
            return c;
        enum line_edit_result result = line_edit_feed(&editor, (char)c);
        if (result == LINE_EDIT_DONE)
            return (long)editor.length;
        if (result == LINE_EDIT_END_OF_INPUT)
            return -EPIPE;              /* Ctrl+D on an empty line */
    }
}
