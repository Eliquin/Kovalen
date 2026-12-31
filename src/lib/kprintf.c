/*
 * kprintf.c - printing to the console (screen + serial port).
 * The formatting itself (turning "%d" into digits) is in format.c.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include "lib/kprintf.h"
#include "lib/string.h"
#include "drivers/screen.h"
#include "drivers/serial.h"
#include "sync/spinlock.h"
#include "lib/panic.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "proc/terminal.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "drivers/timer.h"

/* ================================== output to the screen + serial port === */

/*
 * The console lock. Without it, two threads printing at the same time would
 * have their texts mixed together character by character. Holding the lock
 * makes each kprintf call appear as one whole piece.
 *
 * The lock does NOT block interrupts. Printing is slow (the serial port
 * sends ~11 characters per millisecond; scrolling the screen copies
 * megabytes), and with interrupts blocked that long the timer would lose
 * ticks and the clock would fall behind. Holding a spinlock already blocks
 * thread switches, which is all we need between threads.
 *
 * The one tricky case is printing from an INTERRUPT handler: the thread it
 * interrupted might be holding the lock, and would never get to release
 * it while the handler waits. So in an interrupt handler we only TRY to
 * take the lock. If it's busy, the handler must not touch the screen
 * either: the interrupted thread may be half-way through drawing a
 * character or scrolling, and two drawers at once corrupt each other's
 * cursor and state (in the worst case writing outside the screen). So
 * the message is PARKED in a small buffer, and the thread that holds the
 * lock prints it when it is done (console_unlock).
 *
 * NOT IN INTERRUPT CONTEXT (K1067). Even a free lock is a trap there:
 * printing from a handler runs with interrupts off for as long as the
 * printing takes, and that is long - a line that scrolls the screen
 * copies the whole window to the framebuffer (about 8 MB at 1080p:
 * milliseconds on the Legion), a full parking area is 2 KiB, and a real
 * 115200-baud serial port takes 87 us a byte. Measured in QEMU (audit 10):
 * up to 4.6 ms (1 CPU) and 13.7 ms (4 CPUs) with interrupts off for one
 * drain, 2.4 ms for one wheel step of the scrollback. So once the console
 * worker runs (console_worker_start, in the boot's interrupt step), a
 * handler only parks its text and notes its scroll, and wakes the
 * worker, a kernel thread that prints with interrupts on. Linux moved
 * printk's console output out of interrupt context into printing threads
 * for the same reason (nbcon); we do the same, much smaller. Only the
 * mouse pointer is still drawn by the handler (a small sprite: cheap).
 * Two exceptions keep the messages of a broken machine: during a panic,
 * and when parked text has waited CONSOLE_STARVED_MS without the worker
 * getting to it (a CPU stuck with preemption off, on one CPU), a handler
 * prints it itself, as before.
 */
static struct spinlock console_lock = SPINLOCK_INIT("console");

/*
 * Serial FIRST: it is the simplest and most reliable output. If the screen
 * code ever crashes, the character has already reached the serial log.
 */
void kputc(char c)
{
    serial_putc(c);
    screen_putc(c);
}

static void emit_to_console(char c, void *context)
{
    (void)context;
    kputc(c);
}

/* ------------------------------------------------ parked messages -- */

#define PARKED_SIZE 2048
static char parked[PARKED_SIZE];
/*
 * The parking area and the pending pointer position are written by
 * interrupt handlers (on the boot CPU) and read by whoever holds the
 * console (on any CPU): this small lock, always taken with interrupts
 * off, keeps them consistent. Never held while drawing.
 *
 * ATOMICS (G8c). parked_length and the pending_* flags below are changed
 * only under parked_lock, but console_catch_up and console_scroll_pending
 * look at them WITHOUT it, to decide quickly whether there is anything to
 * do. Those reads and the writes are atomic (__atomic, relaxed: the lock
 * orders the data itself; the unlocked look only has to see a whole,
 * current value) - before, they were `volatile`, which C does not define
 * for data shared between processors. parked_lost is only ever touched
 * under the lock: a plain variable.
 */
static size_t parked_length;
static uint64_t parked_lost;            /* characters that didn't fit */
static struct spinlock parked_lock = SPINLOCK_INIT("console parking");
/* When the oldest parked character came (timer_uptime_ns, never 0; 0:
 * none parked). Under parked_lock. For the starved check (K1067). */
static uint64_t parked_since_ns;

/* The console worker (K1067, the top): woken under parked_lock. */
#define CONSOLE_STARVED_MS 200
static struct wait_queue worker_queue = WAIT_QUEUE_INIT(worker_queue, "console worker");
static bool worker_running;             /* atomic: handlers then only park */
static bool worker_paused;              /* tests (under parked_lock)       */
static uint64_t starved_ms = CONSOLE_STARVED_MS;   /* tests change it      */
/* Set (under parked_lock) when a handler found parked text starved; until
 * the worker next gets to run, handlers print themselves, as before the
 * worker - not only the line that noticed it. */
static bool worker_starved;
static uint64_t starved_count;          /* atomic: times it was set       */

static inline size_t parked_length_now(void)
{
    return __atomic_load_n(&parked_length, __ATOMIC_RELAXED);
}

static void park_char_locked(char c)
{
    size_t length = __atomic_load_n(&parked_length, __ATOMIC_RELAXED);
    if (length == 0 && parked_since_ns == 0)
        parked_since_ns = timer_uptime_ns() | 1;    /* never 0 */
    if (length < PARKED_SIZE) {
        parked[length] = c;
        __atomic_store_n(&parked_length, length + 1, __ATOMIC_RELAXED);
    } else {
        parked_lost++;
    }
}

/* Interrupt context (interrupts off). */
static void park_char(char c, void *context)
{
    (void)context;
    raw_spin_lock(&parked_lock);
    park_char_locked(c);
    raw_spin_unlock(&parked_lock);
}

/* Print the parked messages. The console lock must be held. */
static void print_parked_locked(void)
{
    for (;;) {
        char chunk[128];
        size_t count;
        uint64_t lost;
        /* Take a piece (a handler may be adding, here or on another CPU). */
        uint64_t flags = spin_lock_irqsave(&parked_lock);
        size_t length = __atomic_load_n(&parked_length, __ATOMIC_RELAXED);
        count = length < sizeof chunk ? length : sizeof chunk;
        memcpy(chunk, parked, count);
        memmove(parked, parked + count, length - count);
        length -= count;
        __atomic_store_n(&parked_length, length, __ATOMIC_RELAXED);
        lost = length == 0 ? parked_lost : 0;
        if (length == 0) {
            parked_lost = 0;
            parked_since_ns = 0;
        } else if (count > 0) {
            /* Progress: the starved clock measures how long NOBODY has
             * printed, not how long the area was never empty - under a
             * steady stream it never empties although the worker keeps
             * up, and handlers must not fall back to printing in their
             * interrupt then (fresh review, K1067). */
            parked_since_ns = timer_uptime_ns() | 1;
        }
        spin_unlock_irqrestore(&parked_lock, flags);

        for (size_t i = 0; i < count; i++)
            kputc(chunk[i]);
        if (lost > 0) {
            static const char note[] = "\n[console] some interrupt-time messages were lost\n";
            for (size_t i = 0; i < sizeof note - 1; i++)
                kputc(note[i]);
        }
        if (count < sizeof chunk)
            return;
    }
}

/* ------------------------------------------------- the mouse pointer -- */

/*
 * The pointer moves in interrupt handlers (input/input.c), but drawing
 * on the screen needs the console lock - which the interrupted thread may
 * hold. So the new position is parked here too; whoever can get the lock
 * draws it: the interrupt handler right away if the lock is free, else
 * the lock's holder when it lets go (console_unlock).
 */
static int64_t pending_x, pending_y;  /* under parked_lock               */
static bool    pending_pointer;        /* atomic (see ATOMICS above)      */
/* Scrolling the console back (console_scroll): the same way. */
static int64_t pending_scroll;         /* under parked_lock               */
static bool    pending_scroll_set;     /* atomic                          */

/* Anything an interrupt handler left (looked at without the lock)? */
static bool work_waiting(void)
{
    return __atomic_load_n(&pending_pointer, __ATOMIC_RELAXED) ||
           __atomic_load_n(&pending_scroll_set, __ATOMIC_RELAXED) || parked_length_now() > 0;
}

/* May a handler leave its printing to the worker (K1067, the top)? */
static bool worker_takes_it(void)
{
    return in_interrupt() && !panic_in_progress() &&
           __atomic_load_n(&worker_running, __ATOMIC_ACQUIRE);
}

/* parked_lock held: has parked text waited too long for the worker? */
static bool parked_starved_locked(void)
{
    if (!worker_starved && parked_length_now() > 0 && parked_since_ns != 0 &&
        timer_uptime_ns() - parked_since_ns > starved_ms * 1000000ull) {
        worker_starved = true;
        __atomic_add_fetch(&starved_count, 1, __ATOMIC_RELAXED);
    }
    return worker_starved;
}

/* console_catch_up in an interrupt handler while the worker runs: wake
 * it for the text and the scroll, and draw only the pointer (a small
 * sprite) - unless the parked text is starved, which is then printed
 * here, as before the worker. */
static void catch_up_in_handler(void)
{
    uint64_t flags = spin_lock_irqsave(&parked_lock);
    bool starved = parked_starved_locked();
    if (parked_length_now() > 0 || __atomic_load_n(&pending_scroll_set, __ATOMIC_RELAXED))
        wait_queue_wake_all(&worker_queue);
    spin_unlock_irqrestore(&parked_lock, flags);
    if (!starved && !__atomic_load_n(&pending_pointer, __ATOMIC_RELAXED))
        return;
    if (!spin_trylock(&console_lock))
        return;                         /* the holder will do it */
    if (starved) {
        screen_update_begin();
        print_parked_locked();
        screen_update_end();
    }
    flags = spin_lock_irqsave(&parked_lock);
    int64_t x = pending_x, y = pending_y;
    bool move = __atomic_load_n(&pending_pointer, __ATOMIC_RELAXED);
    __atomic_store_n(&pending_pointer, false, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&parked_lock, flags);
    if (move)
        screen_pointer_set(x, y);
    spin_unlock(&console_lock);
}

/* Do what interrupt handlers left for us, if the console is free.
 * False when it stopped because another holds the console (that holder
 * prints the rest when it lets go, console_unlock). */
static bool catch_up(void)
{
    /*
     * A full fence first. A handler parks its text (under parked_lock),
     * then tries the console lock and finds it held; the holder lets go
     * of the console lock (a plain store on x86), then comes here and
     * looks for parked work. Without the fence the holder's look may be
     * done before its store is seen - each side then believes the other
     * will print, and the text waits for the next print (store-buffer
     * reordering: Intel SDM vol. 3, 9.2.3.4). The handler's side is
     * already fenced: its try is a locked instruction.
     */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (worker_takes_it()) {
        catch_up_in_handler();
        return true;
    }
    while (work_waiting()) {
        if (!spin_trylock(&console_lock))
            return false;               /* the holder will do it */
        screen_update_begin();
        print_parked_locked();
        screen_update_end();
        /* Read the position as a pair, with no change in between. */
        uint64_t flags = spin_lock_irqsave(&parked_lock);
        int64_t x = pending_x, y = pending_y;
        bool move = __atomic_load_n(&pending_pointer, __ATOMIC_RELAXED);
        __atomic_store_n(&pending_pointer, false, __ATOMIC_RELAXED);
        int64_t scroll = pending_scroll;
        bool scroll_set = __atomic_load_n(&pending_scroll_set, __ATOMIC_RELAXED);
        pending_scroll = 0;
        __atomic_store_n(&pending_scroll_set, false, __ATOMIC_RELAXED);
        spin_unlock_irqrestore(&parked_lock, flags);
        if (scroll_set) {
            screen_update_begin();
            screen_scroll_view(scroll);
            screen_update_end();
        }
        if (move)
            screen_pointer_set(x, y);
        spin_unlock(&console_lock);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* as at the top */
    }
    return true;
}

void console_catch_up(void)
{
    (void)catch_up();
}

/* While another thread holds the console, the worker waits this long
 * (or for a handler's next wake) before it looks again. */
#define CONSOLE_BUSY_RETRY_MS 2
static uint64_t worker_passes;          /* atomic; for the tests          */

/* The console worker (K1067, the top): prints what handlers parked and
 * draws their scrolls, with interrupts on. Sleeps until a handler wakes
 * it - no polling, no timer, so idle costs nothing. */
static int console_worker(void *unused)
{
    (void)unused;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&parked_lock);
        for (;;) {
            /* It runs: handlers may park again (a test's pause aside). */
            if (!worker_paused)
                worker_starved = false;
            if (!worker_paused && work_waiting())
                break;
            wait_queue_wait_idle(&worker_queue, &parked_lock, WAIT_FOREVER);
        }
        spin_unlock_irqrestore(&parked_lock, flags);
        __atomic_add_fetch(&worker_passes, 1, __ATOMIC_RELAXED);
        if (catch_up())                 /* not in a handler: prints it all */
            continue;
        /*
         * Another CPU holds the console: it prints the parked text when it
         * lets go (console_unlock). Looking again at once would spin for
         * as long as it prints - milliseconds of a CPU (fresh review,
         * K1067). So sleep a little, or until a handler's next wake, and
         * look again then: the timed retry covers a holder that leaves
         * work behind (a starved handler prints text, not a scroll).
         */
        flags = spin_lock_irqsave(&parked_lock);
        wait_queue_wait_idle(&worker_queue, &parked_lock,
                             timer_deadline_ms(CONSOLE_BUSY_RETRY_MS));
        spin_unlock_irqrestore(&parked_lock, flags);
    }
    return 0;
}

uint64_t console_worker_passes_for_tests(void)
{
    return __atomic_load_n(&worker_passes, __ATOMIC_RELAXED);
}

uint64_t console_starved_count_for_tests(void)
{
    return __atomic_load_n(&starved_count, __ATOMIC_RELAXED);
}

void console_worker_start(void)
{
    KASSERT(!in_interrupt());
    if (__atomic_load_n(&worker_running, __ATOMIC_ACQUIRE))
        return;
    struct thread *t = thread_create("console", console_worker, NULL);
    if (t == NULL) {
        /* Handlers go on printing themselves, as before: slower in an
         * interrupt, but nothing is lost. */
        kprintf("[console] can't start the console worker: interrupt-time messages are "
                "printed in their interrupt\n");
        return;
    }
    thread_detach(t);
    __atomic_store_n(&worker_running, true, __ATOMIC_RELEASE);
}

size_t console_parked_bytes(void)
{
    return parked_length_now();
}

bool console_worker_runs(void)
{
    return __atomic_load_n(&worker_running, __ATOMIC_ACQUIRE);
}

bool console_worker_pause_for_tests(bool paused)
{
    uint64_t flags = spin_lock_irqsave(&parked_lock);
    bool was = worker_paused;
    worker_paused = paused;
    if (!paused)
        wait_queue_wake_all(&worker_queue);
    spin_unlock_irqrestore(&parked_lock, flags);
    return was;
}

uint64_t console_starved_ms_for_tests(uint64_t ms)
{
    uint64_t flags = spin_lock_irqsave(&parked_lock);
    uint64_t was = starved_ms;
    starved_ms = ms;
    spin_unlock_irqrestore(&parked_lock, flags);
    return was;
}

bool console_scroll_pending(void)
{
    return __atomic_load_n(&pending_scroll_set, __ATOMIC_RELAXED);
}

void console_pointer_moved(int64_t x, int64_t y)
{
    uint64_t flags = spin_lock_irqsave(&parked_lock);
    pending_x = x;
    pending_y = y;
    __atomic_store_n(&pending_pointer, true, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&parked_lock, flags);
    console_catch_up();
}

void console_scroll(int64_t lines)
{
    uint64_t flags = spin_lock_irqsave(&parked_lock);
    /* Add it to what is still waiting, without overflowing. */
    int64_t total;
    if (__builtin_add_overflow(pending_scroll, lines, &total))
        total = lines > 0 ? INT64_MAX : INT64_MIN;
    pending_scroll = total;
    __atomic_store_n(&pending_scroll_set, true, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&parked_lock, flags);
}

/* Take the console for a batch of output: hide the pointer. */
static void console_lock_for_output(void)
{
    spin_lock(&console_lock);
    screen_update_begin();
    print_parked_locked();              /* older messages first */
}

static void console_unlock(void)
{
    print_parked_locked();
    screen_update_end();
    spin_unlock(&console_lock);
    console_catch_up();                 /* anything that came meanwhile */
}

/* A terminal window's shell, or a program in one: its text goes to the
 * window (proc/terminal.h), not to the screen. Never during a panic. */
static struct terminal *redirected(void)
{
    if (panic_in_progress() || in_interrupt())
        return NULL;
    return terminal_current();
}

/* ---------------------------------------- capture (kprintf_capture) -- */

/*
 * K443 (G8c): the capture used to be four plain variables that any thread
 * could overwrite while kprintf, on every CPU, read them. A second capture
 * started meanwhile took the first one's place (its buffer, its count),
 * and the first thread then wrote at the second one's offsets.
 *
 * Now ONE word decides who captures: capture_owner, the capturing
 * thread's id (thread ids are never reused, so a thread that ended can
 * never be mistaken for a new one; 0 means free; idle threads, whose id
 * is 0, cannot capture). It is claimed with a compare-and-swap, so of two
 * threads starting at once exactly one wins and the other is refused.
 * Everything else (`capture`) is read and written ONLY by the owner thread
 * itself, in its own kprintf calls: other CPUs look at capture_owner and,
 * finding it is not them, never touch the rest. That is why no lock is
 * needed, and why kprintf on other CPUs, in interrupt handlers (which
 * never capture) and in an NMI pays one relaxed load and nothing else.
 * Claiming with acquire and freeing with release orders the owner's own
 * writes to `capture` against the next owner's, on whatever CPU it runs.
 */
static uint64_t capture_owner;      /* atomic: the owner's thread id; 0: free */
static struct {
    char   *text;
    size_t  size, used;
    bool    writing;                /* re-entry guard, see capture_vformat */
} capture;                          /* the owner's alone */

static uint64_t current_thread_id(void)
{
    struct thread *self = thread_current();
    return self != NULL ? self->id : 0;
}

bool kprintf_capture(char *text, size_t size)
{
    KASSERT(!in_interrupt());
    uint64_t me = current_thread_id();
    bool start = text != NULL && size > 0;
    if (start)
        text[0] = '\0';         /* a refused start leaves it empty, too */
    if (me == 0)
        return false;           /* an idle thread or before the scheduler */

    if (!start) {
        /* Stop: only the owner may; anyone else's capture is left alone. */
        if (__atomic_load_n(&capture_owner, __ATOMIC_RELAXED) != me)
            return false;
        capture.text = NULL;
        capture.size = capture.used = 0;
        __atomic_store_n(&capture_owner, 0, __ATOMIC_RELEASE);
        return true;
    }

    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(&capture_owner, &expected, me, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED) &&
        expected != me)
        return false;           /* another thread is capturing */
    /* Ours (newly, or again: a new buffer replaces the old one). */
    capture.text = text;
    capture.size = size;
    capture.used = 0;
    capture.writing = false;
    return true;
}

void kprintf_capture_thread_exit(uint64_t thread_id)
{
    if (thread_id == 0)
        return;
    uint64_t expected = thread_id;
    /* Its buffer is probably on the stack that is about to go: forget it,
     * so the capture is free for the next thread. */
    __atomic_compare_exchange_n(&capture_owner, &expected, 0, false,
                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* Does this text go to the capture? True only in the owner thread. */
static bool capturing(void)
{
    if (__atomic_load_n(&capture_owner, __ATOMIC_RELAXED) == 0)
        return false;           /* the common case: one load */
    return !in_interrupt() && !panic_in_progress() &&
           __atomic_load_n(&capture_owner, __ATOMIC_ACQUIRE) == current_thread_id();
}

static void emit_to_capture(char c, void *context)
{
    (void)context;
    /* The bounds: at least one byte is always left for the NUL. */
    if (capture.used + 1 < capture.size) {
        capture.text[capture.used++] = c;
        capture.text[capture.used] = '\0';
    }
}

/*
 * Capture one piece of output. `writing` guards against the owner being
 * entered again while it is in here: an exception or NMI on its CPU does
 * not count as an interrupt (in_interrupt) and runs as the same thread,
 * so its print would otherwise write into the buffer half-way through
 * this one. Its text is then left out of the capture (it is still printed).
 */
static void capture_vformat(const char *format, va_list args)
{
    if (capture.writing)
        return;
    capture.writing = true;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    va_list copy;
    va_copy(copy, args);
    kvformat(emit_to_capture, NULL, format, copy);
    va_end(copy);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    capture.writing = false;
}

static void capture_write(const char *text, size_t length)
{
    if (capture.writing)
        return;
    capture.writing = true;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    for (size_t i = 0; i < length; i++)
        emit_to_capture(text[i], NULL);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    capture.writing = false;
}

void kvprintf(const char *format, va_list args)
{
    if (capturing())
        capture_vformat(format, args);
    struct terminal *t = redirected();
    if (t != NULL) {
        terminal_vprintf(t, format, args);
        return;
    }
    if (in_interrupt()) {
        if (worker_takes_it()) {
            kvformat(park_char, NULL, format, args);    /* K1067: the worker prints */
            console_catch_up();
            return;
        }
        if (!spin_trylock(&console_lock)) {
            kvformat(park_char, NULL, format, args);    /* see the top */
            /* The holder (maybe on another CPU) may have finished between
             * our try and the parking: then nobody would print it. */
            console_catch_up();
            return;
        }
        screen_update_begin();
        print_parked_locked();
        kvformat(emit_to_console, NULL, format, args);
        screen_update_end();
        spin_unlock(&console_lock);
        return;
    }
    console_lock_for_output();
    kvformat(emit_to_console, NULL, format, args);
    console_unlock();
}

void kprintf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    kvprintf(format, args);
    va_end(args);
}

void kprintf_unlocked(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    kvformat(emit_to_console, NULL, format, args);
    va_end(args);
}

void console_locked(void (*fn)(void *context), void *context)
{
    KASSERT(!in_interrupt());
    console_lock_for_output();
    fn(context);
    console_unlock();
}

void console_draw(void (*draw)(void *context), void *context)
{
    console_locked(draw, context);
}

/*
 * One finished log line: the screen gets `screen_text` (with colour escape
 * codes), the serial port `serial_text` (plain). If the screen's cursor is
 * in the middle of a line (a program was printing, someone is typing), a
 * line break comes first, so the message never sticks to other text.
 */
static void write_line_locked(const char *screen_text, size_t screen_length,
                              const char *serial_text, size_t serial_length)
{
    if (!screen_at_line_start())
        screen_putc('\n');
    for (size_t i = 0; i < serial_length; i++)
        serial_putc(serial_text[i]);
    for (size_t i = 0; i < screen_length; i++)
        screen_putc(screen_text[i]);
}

void console_write_line(const char *screen_text, size_t screen_length,
                        const char *serial_text, size_t serial_length)
{
    if (in_interrupt()) {
        /* K1067: with the worker running, always parked (the top). */
        if (worker_takes_it() || !spin_trylock(&console_lock)) {
            /* Busy: park the plain version (see the top). It starts with
             * a line break, as we can't look at the screen's cursor. */
            raw_spin_lock(&parked_lock);
            park_char_locked('\n');
            for (size_t i = 0; i < serial_length; i++)
                park_char_locked(serial_text[i]);
            raw_spin_unlock(&parked_lock);
            console_catch_up();         /* see kvprintf */
            return;
        }
        screen_update_begin();
        print_parked_locked();
        write_line_locked(screen_text, screen_length, serial_text, serial_length);
        screen_update_end();
        spin_unlock(&console_lock);
        return;
    }
    console_lock_for_output();
    write_line_locked(screen_text, screen_length, serial_text, serial_length);
    console_unlock();
}

static void write_text(const char *text, size_t length, bool program)
{
    KASSERT(!in_interrupt());
    if (capturing())
        capture_write(text, length);
    struct terminal *t = redirected();
    if (t != NULL) {
        terminal_write(t, text, length, false);
        return;
    }
    console_lock_for_output();          /* (kernel messages parked: drawn as the kernel's) */
    /* A program's text is decoded apart from the kernel's, and can't wipe
     * a kernel message off the screen without the scrollback keeping it
     * (drivers/screen.c, KERNEL MESSAGES SURVIVE, K1072). Back to the
     * kernel's before the lock goes: the messages parked meanwhile are
     * drawn by console_unlock. */
    if (program)
        screen_text_source(SCREEN_TEXT_PROGRAM);
    for (size_t i = 0; i < length; i++)
        kputc(text[i]);
    if (program)
        screen_text_source(SCREEN_TEXT_KERNEL);
    console_unlock();
}

void console_write(const char *text, size_t length)
{
    write_text(text, length, false);
}

void console_write_program(const char *text, size_t length)
{
    write_text(text, length, true);
}

/*
 * A secret for the person at the screen (audit 13: the encrypted homes'
 * recovery key). kprintf copies every byte to the serial port, which is a
 * log anyone with a cable - or the test host - reads; this writes `text`
 * to the screen only and puts `serial_note` (a line saying something was
 * left out) on the serial port instead. A kprintf_capture of the calling
 * thread gets the text (the tests check what the person saw), and so
 * does a terminal the thread's output is redirected to (the screen of
 * that terminal: it never reaches the serial port either).
 */
static void write_screen_only(const char *text, size_t length, const char *serial_note,
                              bool program)
{
    KASSERT(!in_interrupt());
    if (capturing())
        capture_write(text, length);
    struct terminal *t = redirected();
    if (t != NULL) {
        terminal_write(t, text, length, false);
        return;
    }
    console_lock_for_output();
    for (size_t i = 0; serial_note != NULL && serial_note[i] != '\0'; i++)
        serial_putc(serial_note[i]);
    if (program)
        screen_text_source(SCREEN_TEXT_PROGRAM);    /* as write_text (K1072) */
    screen_text_secret(true);           /* its rows are forgotten later (K1220) */
    for (size_t i = 0; i < length; i++)
        screen_putc(text[i]);
    screen_text_secret(false);
    if (program)
        screen_text_source(SCREEN_TEXT_KERNEL);
    console_unlock();
}

uint64_t console_forget_secrets(void)
{
    KASSERT(!in_interrupt());
    console_lock_for_output();
    uint64_t n = screen_forget_secrets();
    console_unlock();
    return n;
}

void console_write_screen_only(const char *text, size_t length, const char *serial_note)
{
    write_screen_only(text, length, serial_note, false);
}

void console_write_program_screen_only(const char *text, size_t length,
                                       const char *serial_note)
{
    write_screen_only(text, length, serial_note, true);
}
