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
 * take the lock; if it's busy, we print without it (text may get mixed,
 * but nothing hangs).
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

void kvprintf(const char *format, va_list args)
{
    if (in_interrupt()) {
        bool locked = spin_trylock(&console_lock);
        kvformat(emit_to_console, NULL, format, args);
        if (locked)
            spin_unlock(&console_lock);
        return;
    }
    spin_lock(&console_lock);
    kvformat(emit_to_console, NULL, format, args);
    spin_unlock(&console_lock);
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

void console_write(const char *text, size_t length)
{
    KASSERT(!in_interrupt());
    spin_lock(&console_lock);
    for (size_t i = 0; i < length; i++)
        kputc(text[i]);
    spin_unlock(&console_lock);
}
