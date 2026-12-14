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
static volatile size_t parked_length;
static volatile uint64_t parked_lost;   /* characters that didn't fit */
/* The parking area and the pending pointer position are written by
 * interrupt handlers (on the boot CPU) and read by whoever holds the
 * console (on any CPU): this small lock, always taken with interrupts
 * off, keeps them consistent. Never held while drawing. */
static struct spinlock parked_lock = SPINLOCK_INIT("console parking");

static void park_char_locked(char c)
{
    if (parked_length < PARKED_SIZE)
        parked[parked_length++] = c;
    else
        parked_lost++;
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
        count = parked_length < sizeof chunk ? parked_length : sizeof chunk;
        memcpy(chunk, parked, count);
        memmove(parked, parked + count, parked_length - count);
        parked_length -= count;
        lost = parked_length == 0 ? parked_lost : 0;
        if (parked_length == 0)
            parked_lost = 0;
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
static volatile int64_t pending_x, pending_y;
static volatile bool    pending_pointer;
/* Scrolling the console back (console_scroll): the same way. */
static volatile int64_t pending_scroll;
static volatile bool    pending_scroll_set;

/* Do what interrupt handlers left for us, if the console is free. */
void console_catch_up(void)
{
    while (pending_pointer || pending_scroll_set || parked_length > 0) {
        if (!spin_trylock(&console_lock))
            return;                     /* the holder will do it */
        screen_update_begin();
        print_parked_locked();
        screen_update_end();
        /* Read the position as a pair, with no change in between. */
        uint64_t flags = spin_lock_irqsave(&parked_lock);
        int64_t x = pending_x, y = pending_y;
        bool move = pending_pointer;
        pending_pointer = false;
        int64_t scroll = pending_scroll;
        bool scroll_set = pending_scroll_set;
        pending_scroll = 0;
        pending_scroll_set = false;
        spin_unlock_irqrestore(&parked_lock, flags);
        if (scroll_set) {
            screen_update_begin();
            screen_scroll_view(scroll);
            screen_update_end();
        }
        if (move)
            screen_pointer_set(x, y);
        spin_unlock(&console_lock);
    }
}

bool console_scroll_pending(void)
{
    return pending_scroll_set;
}

void console_pointer_moved(int64_t x, int64_t y)
{
    uint64_t flags = spin_lock_irqsave(&parked_lock);
    pending_x = x;
    pending_y = y;
    pending_pointer = true;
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
    pending_scroll_set = true;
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

static struct {
    struct thread *thread;      /* whose text is kept; NULL: nobody's */
    char          *text;
    size_t         size, used;
} capture;

void kprintf_capture(char *text, size_t size)
{
    capture.thread = NULL;
    capture.text = text;
    capture.size = size;
    capture.used = 0;
    if (text != NULL && size > 0) {
        text[0] = '\0';
        capture.thread = thread_current();
    }
}

static bool capturing(void)
{
    return capture.thread != NULL && !in_interrupt() && !panic_in_progress() &&
           capture.thread == thread_current();
}

static void emit_to_capture(char c, void *context)
{
    (void)context;
    if (capture.used + 1 < capture.size) {
        capture.text[capture.used++] = c;
        capture.text[capture.used] = '\0';
    }
}

void kvprintf(const char *format, va_list args)
{
    if (capturing()) {
        va_list copy;
        va_copy(copy, args);
        kvformat(emit_to_capture, NULL, format, copy);
        va_end(copy);
    }
    struct terminal *t = redirected();
    if (t != NULL) {
        terminal_vprintf(t, format, args);
        return;
    }
    if (in_interrupt()) {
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
        if (!spin_trylock(&console_lock)) {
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

void console_write(const char *text, size_t length)
{
    KASSERT(!in_interrupt());
    if (capturing())
        for (size_t i = 0; i < length; i++)
            emit_to_capture(text[i], NULL);
    struct terminal *t = redirected();
    if (t != NULL) {
        terminal_write(t, text, length, false);
        return;
    }
    console_lock_for_output();
    for (size_t i = 0; i < length; i++)
        kputc(text[i]);
    console_unlock();
}
