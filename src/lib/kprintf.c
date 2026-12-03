/*
 * kprintf.c - our own printf family.
 *
 * DESIGN
 * All the formatting logic lives in ONE function, kvformat(). It doesn't
 * know where the characters go: it calls an "emit" function for each one.
 *   - kprintf  uses an emit function that draws on screen + serial port
 *   - ksnprintf uses one that stores characters into a buffer
 * One engine, many outputs, no duplicated code.
 *
 * VARIABLE ARGUMENTS
 * <stdarg.h> comes with the compiler (it needs no C library): va_start
 * begins reading the extra arguments, va_arg takes the next one, va_end
 * finishes. va_arg MUST be given exactly the type that was passed in -
 * that's why we parse the size letters (l, ll, z) carefully.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include "lib/kprintf.h"
#include "lib/string.h"
#include "drivers/screen.h"
#include "drivers/serial.h"
#include "sync/spinlock.h"
#include "arch/x86_64/idt.h"

/* ========================================================== the engine === */

/* One conversion's settings, parsed from e.g. "%-08.3lx". */
struct format_spec {
    bool     left_align;    /* '-' flag                                    */
    bool     zero_pad;      /* '0' flag                                    */
    size_t   width;         /* minimum field width                         */
    bool     has_precision; /* was ".N" given?                             */
    size_t   precision;
};

/* Helper that counts what it emits. */
struct emitter {
    format_emit_fn emit;
    void          *context;
    size_t         count;
};

static void out(struct emitter *e, char c)
{
    e->emit(c, e->context);
    e->count++;
}

static void out_repeat(struct emitter *e, char c, size_t times)
{
    for (size_t i = 0; i < times; i++)
        out(e, c);
}

/* Emit `text` (of length len) padded to the field width. */
static void out_padded(struct emitter *e, const struct format_spec *spec,
                       const char *text, size_t len)
{
    size_t padding = spec->width > len ? spec->width - len : 0;
    if (!spec->left_align)
        out_repeat(e, ' ', padding);
    for (size_t i = 0; i < len; i++)
        out(e, text[i]);
    if (spec->left_align)
        out_repeat(e, ' ', padding);
}

/*
 * Emit a number. `prefix` is "-" for negative numbers, "0x" for %p, or "".
 * We produce the digits backwards (lowest first, using % base) into a small
 * buffer, then emit them in the right order.
 */
static void out_number(struct emitter *e, const struct format_spec *spec,
                       uint64_t value, unsigned base, bool uppercase,
                       const char *prefix)
{
    const char *digits = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    char buffer[24];        /* 2^64 has 20 decimal digits: plenty of room */
    size_t len = 0;

    do {
        buffer[len++] = digits[value % base];
        value /= base;
    } while (value != 0);

    size_t prefix_len = strlen(prefix);
    size_t total = prefix_len + len;
    size_t padding = spec->width > total ? spec->width - total : 0;

    if (spec->left_align) {
        /* "-12   " : prefix, digits, then spaces */
        for (size_t i = 0; i < prefix_len; i++) out(e, prefix[i]);
        while (len > 0) out(e, buffer[--len]);
        out_repeat(e, ' ', padding);
    } else if (spec->zero_pad) {
        /* "-0012" : the zeros go BETWEEN the prefix and the digits */
        for (size_t i = 0; i < prefix_len; i++) out(e, prefix[i]);
        out_repeat(e, '0', padding);
        while (len > 0) out(e, buffer[--len]);
    } else {
        /* "  -12" : spaces first */
        out_repeat(e, ' ', padding);
        for (size_t i = 0; i < prefix_len; i++) out(e, prefix[i]);
        while (len > 0) out(e, buffer[--len]);
    }
}

size_t kvformat(format_emit_fn emit, void *context, const char *format, va_list args)
{
    struct emitter e = { .emit = emit, .context = context, .count = 0 };

    /*
     * va_list can't be passed around by value safely on all platforms, so we
     * work on our own copy (va_copy) and clean it up at the end.
     */
    va_list ap;
    va_copy(ap, args);

    const char *p = format;
    while (*p != '\0') {
        if (*p != '%') {
            out(&e, *p++);
            continue;
        }
        const char *conversion_start = p;   /* to print bad specs verbatim */
        p++;                                /* skip the '%' */

        struct format_spec spec = { 0 };

        /* 1. flags */
        for (;;) {
            if (*p == '-')      { spec.left_align = true; p++; }
            else if (*p == '0') { spec.zero_pad = true;   p++; }
            else break;
        }

        /* 2. width: digits, or '*' meaning "the next int argument" */
        if (*p == '*') {
            int w = va_arg(ap, int);
            if (w < 0) {            /* C rule: negative width = left-align */
                spec.left_align = true;
                w = -w;
            }
            spec.width = (size_t)w;
            p++;
        } else {
            while (*p >= '0' && *p <= '9')
                spec.width = spec.width * 10 + (size_t)(*p++ - '0');
        }

        /* 3. precision */
        if (*p == '.') {
            p++;
            spec.has_precision = true;
            if (*p == '*') {
                int prec = va_arg(ap, int);
                spec.precision = prec < 0 ? 0 : (size_t)prec;
                p++;
            } else {
                while (*p >= '0' && *p <= '9')
                    spec.precision = spec.precision * 10 + (size_t)(*p++ - '0');
            }
        }

        /* 4. size: how big is the argument? */
        enum { SIZE_INT, SIZE_LONG, SIZE_SIZE_T } size = SIZE_INT;
        if (*p == 'l') {
            size = SIZE_LONG;
            p++;
            if (*p == 'l')          /* "ll" is also 64-bit here */
                p++;
        } else if (*p == 'z') {
            size = SIZE_SIZE_T;
            p++;
        }

        /* 5. the conversion letter */
        char letter = *p;
        if (letter == '\0') {
            /* Format ended in the middle of a %...: print what we saw. */
            while (conversion_start < p)
                out(&e, *conversion_start++);
            break;
        }
        p++;

        switch (letter) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (s == NULL)
                s = "(null)";
            size_t len = spec.has_precision ? strnlen(s, spec.precision) : strlen(s);
            out_padded(&e, &spec, s, len);
            break;
        }
        case 'c': {
            char c = (char)va_arg(ap, int);  /* chars are passed as int */
            out_padded(&e, &spec, &c, 1);
            break;
        }
        case 'd':
        case 'i': {
            int64_t v;
            if (size == SIZE_INT)       v = va_arg(ap, int);
            else if (size == SIZE_LONG) v = va_arg(ap, int64_t);
            else                        v = (int64_t)va_arg(ap, size_t);
            /* Negating the most negative number overflows in signed math,
             * so negate in unsigned math instead. */
            uint64_t magnitude = v < 0 ? -(uint64_t)v : (uint64_t)v;
            out_number(&e, &spec, magnitude, 10, false, v < 0 ? "-" : "");
            break;
        }
        case 'u':
        case 'x':
        case 'X': {
            uint64_t v;
            if (size == SIZE_INT)       v = va_arg(ap, unsigned int);
            else if (size == SIZE_LONG) v = va_arg(ap, uint64_t);
            else                        v = va_arg(ap, size_t);
            unsigned base = letter == 'u' ? 10 : 16;
            out_number(&e, &spec, v, base, letter == 'X', "");
            break;
        }
        case 'p': {
            uintptr_t v = (uintptr_t)va_arg(ap, void *);
            out_number(&e, &spec, v, 16, false, "0x");
            break;
        }
        case '%':
            out(&e, '%');
            break;
        default:
            /* Unknown conversion: print it unchanged so the bug is visible. */
            while (conversion_start < p)
                out(&e, *conversion_start++);
            break;
        }
    }

    va_end(ap);
    return e.count;
}

/* ============================================= output to a text buffer === */

struct buffer_context {
    char  *buffer;
    size_t size;        /* total capacity, including room for '\0'      */
    size_t used;        /* characters written so far (excluding '\0')   */
};

static void emit_to_buffer(char c, void *context)
{
    struct buffer_context *b = context;
    /* Keep the last byte free for the terminating '\0'. Characters beyond
     * the end are simply counted but not stored. */
    if (b->used + 1 < b->size)
        b->buffer[b->used++] = c;
}

size_t kvsnprintf(char *buffer, size_t size, const char *format, va_list args)
{
    struct buffer_context b = { .buffer = buffer, .size = size, .used = 0 };
    size_t total = kvformat(emit_to_buffer, &b, format, args);
    if (size > 0)
        buffer[b.used] = '\0';
    return total;
}

size_t ksnprintf(char *buffer, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    size_t total = kvsnprintf(buffer, size, format, args);
    va_end(args);
    return total;
}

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
