/*
 * format.c - the printf formatting engine, shared by the kernel AND user
 * programs (the user C library compiles this very file). It needs nothing
 * but the compiler's own <stdarg.h>, so it works anywhere.
 *
 * DESIGN
 * All the formatting logic lives in ONE function, kvformat(). It doesn't
 * know where the characters go: it calls an "emit" function for each one.
 *   - kprintf  uses an emit function that draws on screen + serial port
 *   - ksnprintf uses one that stores characters into a buffer
 *   - the user library's printf sends them to a system call
 * One engine, many outputs, no duplicated code.
 *
 * RUNS (K468)
 * An output that can take several characters at once gets them as runs
 * (kvformat_runs): the literal text up to the next '%' in one piece, a
 * %s whole, a number's digits whole, padding from a constant string.
 * ksnprintf is such an output (one memcpy a run). The console stays
 * character by character (kprintf): the serial port and the screen take
 * one character at a time, and their cost is the device, not the call.
 *
 * VARIABLE ARGUMENTS
 * <stdarg.h> comes with the compiler (it needs no C library): va_start
 * begins reading the extra arguments, va_arg takes the next one, va_end
 * finishes. va_arg MUST be given exactly the type that was passed in -
 * that's why we parse the size letters carefully.
 *
 * WHAT IS SUPPORTED (the C99 integer subset; no floating point)
 *   flags      - 0 + space #
 *   width      digits or *        (capped at FORMAT_MAX_FIELD)
 *   precision  .digits or .*      (minimum digits for integers, maximum
 *                                  bytes for %s)
 *   size       hh h l ll z j t    (all consumed with the right va_arg type)
 *   conversion d i u x X o c s p %
 * '*' widths and precisions are always consumed. An unknown letter is
 * printed verbatim and consumes nothing - except %n, which -Wformat lets
 * through: its pointer is consumed (and never written), so it cannot
 * shift every argument after it (the outside audit of src/lib; this
 * comment once promised that for every letter).
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include "lib/format.h"
#include "lib/string.h"

/* ========================================================== the engine === */

/* One conversion's settings, parsed from e.g. "%-08.3lx". */
/* No field is wider or more precise than this: a corrupt or hostile
 * "%*d" (width INT_MIN, say) can't make us emit billions of characters. */
#define FORMAT_MAX_FIELD 4096

struct format_spec {
    bool     left_align;    /* '-' flag                                    */
    bool     zero_pad;      /* '0' flag                                    */
    bool     plus;          /* '+' flag: "+5" for positive numbers         */
    bool     space;         /* ' ' flag: " 5" for positive numbers         */
    bool     alternate;     /* '#' flag: "0x" for %x, "0" for %o           */
    size_t   width;         /* minimum field width                         */
    bool     has_precision; /* was ".N" given?                             */
    size_t   precision;
};

/* Helper that counts what it emits: to `run` a piece at a time when the
 * output takes runs, else to `emit` a character at a time. */
struct emitter {
    format_emit_fn emit;
    format_run_fn  run;
    format_run_fn  argument;    /* %s and %c text, when set (kvformat_args) */
    void          *context;
    size_t         count;
};

static void out_run(struct emitter *e, const char *text, size_t length)
{
    if (length == 0)
        return;
    if (e->run != NULL) {
        e->run(text, length, e->context);
    } else {
        for (size_t i = 0; i < length; i++)
            e->emit(text[i], e->context);
    }
    e->count += length;
}

static void out(struct emitter *e, char c)
{
    out_run(e, &c, 1);
}

/* Padding, from a constant string a piece at a time. */
static void out_repeat(struct emitter *e, char c, size_t times)
{
    static const char spaces[] = "                                ";
    static const char zeros[]  = "00000000000000000000000000000000";
    const char *from = c == '0' ? zeros : spaces;
    while (times > 0) {
        size_t n = times < sizeof spaces - 1 ? times : sizeof spaces - 1;
        out_run(e, from, n);
        times -= n;
    }
}

/* An argument's text (%s, %c): to `argument` when the output tells them
 * apart, else like any run. */
static void out_argument(struct emitter *e, const char *text, size_t length)
{
    if (length == 0)
        return;
    if (e->argument == NULL) {
        out_run(e, text, length);
        return;
    }
    e->argument(text, length, e->context);
    e->count += length;
}

/* Emit `text` (of length len), an argument's, padded to the field width. */
static void out_padded(struct emitter *e, const struct format_spec *spec,
                       const char *text, size_t len)
{
    size_t padding = spec->width > len ? spec->width - len : 0;
    if (!spec->left_align)
        out_repeat(e, ' ', padding);
    out_argument(e, text, len);
    if (spec->left_align)
        out_repeat(e, ' ', padding);
}

/*
 * Emit a number. `prefix` is "-" for negative numbers, "0x" for %p, or "".
 * We produce the digits lowest first (using % base), filling a small
 * buffer from its end, so they are then in order: one run.
 */
static void out_number(struct emitter *e, const struct format_spec *spec,
                       uint64_t value, unsigned base, bool uppercase,
                       const char *prefix, bool octal_alternate)
{
    const char *digits = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    char buffer[24];        /* 2^64 has 22 octal digits: enough room */
    size_t at = sizeof buffer;

    /* C rule: precision 0 and value 0 print no digits at all. */
    if (!(spec->has_precision && spec->precision == 0 && value == 0)) {
        do {
            buffer[--at] = digits[value % base];
            value /= base;
        } while (value != 0);
    }
    size_t len = sizeof buffer - at;

    /* Precision = minimum number of digits (leading zeros). */
    size_t zeros = spec->has_precision && spec->precision > len ? spec->precision - len : 0;
    /* '#' with %o: C asks for a first digit of 0, by raising the
     * precision - not a "0" added in front of digits that already start
     * with one (G8c: "%#.8o" of 0125406 gave "000125406", one 0 too
     * many; the host test against the C library found it). */
    if (octal_alternate && zeros == 0 && (len == 0 || buffer[at] != '0'))
        zeros = 1;
    size_t prefix_len = strlen(prefix);
    size_t total = prefix_len + zeros + len;
    size_t padding = spec->width > total ? spec->width - total : 0;
    /* With a precision, the '0' flag is ignored (C rule). */
    bool zero_pad = spec->zero_pad && !spec->has_precision && !spec->left_align;

    if (!spec->left_align && !zero_pad)
        out_repeat(e, ' ', padding);            /* "  -12"               */
    out_run(e, prefix, prefix_len);
    if (zero_pad)
        out_repeat(e, '0', padding);            /* "-0012": after the sign */
    out_repeat(e, '0', zeros);
    out_run(e, buffer + at, len);
    if (spec->left_align)
        out_repeat(e, ' ', padding);            /* "-12   "              */
}

static size_t format_engine(struct emitter e, const char *format, va_list args)
{
    /*
     * va_list can't be passed around by value safely on all platforms, so we
     * work on our own copy (va_copy) and clean it up at the end.
     */
    va_list ap;
    va_copy(ap, args);

    const char *p = format;
    while (*p != '\0') {
        if (*p != '%') {
            /* The literal text up to the next conversion, as one run. */
            const char *start = p;
            while (*p != '\0' && *p != '%')
                p++;
            out_run(&e, start, (size_t)(p - start));
            continue;
        }
        const char *conversion_start = p;   /* to print bad specs verbatim */
        p++;                                /* skip the '%' */

        struct format_spec spec = { 0 };

        /* 1. flags */
        for (;;) {
            if (*p == '-')      { spec.left_align = true; p++; }
            else if (*p == '0') { spec.zero_pad = true;   p++; }
            else if (*p == '+') { spec.plus = true;       p++; }
            else if (*p == ' ') { spec.space = true;      p++; }
            else if (*p == '#') { spec.alternate = true;  p++; }
            else break;
        }

        /* 2. width: digits, or '*' meaning "the next int argument" */
        if (*p == '*') {
            int w = va_arg(ap, int);
            if (w < 0)              /* C rule: negative width = left-align */
                spec.left_align = true;
            /* |w| computed in unsigned math: -INT_MIN overflows an int. */
            spec.width = w < 0 ? 0u - (unsigned)w : (unsigned)w;
            p++;
        } else {
            while (*p >= '0' && *p <= '9') {
                if (spec.width <= FORMAT_MAX_FIELD)
                    spec.width = spec.width * 10 + (size_t)(*p - '0');
                p++;
            }
        }
        if (spec.width > FORMAT_MAX_FIELD)
            spec.width = FORMAT_MAX_FIELD;

        /* 3. precision */
        if (*p == '.') {
            p++;
            spec.has_precision = true;
            if (*p == '*') {
                int prec = va_arg(ap, int);
                if (prec < 0)               /* C rule: as if not given */
                    spec.has_precision = false;
                else
                    spec.precision = (size_t)prec;
                p++;
            } else {
                while (*p >= '0' && *p <= '9') {
                    if (spec.precision <= FORMAT_MAX_FIELD)
                        spec.precision = spec.precision * 10 + (size_t)(*p - '0');
                    p++;
                }
            }
            if (spec.precision > FORMAT_MAX_FIELD)
                spec.precision = FORMAT_MAX_FIELD;
        }

        /* 4. size: how big is the argument? On x86-64, char and short are
         *    passed as int (then narrowed), long, long long, size_t,
         *    intmax_t and ptrdiff_t are all 64 bits. */
        enum { SIZE_INT, SIZE_CHAR, SIZE_SHORT, SIZE_64 } size = SIZE_INT;
        switch (*p) {
        case 'h':
            p++;
            size = SIZE_SHORT;
            if (*p == 'h') {
                size = SIZE_CHAR;
                p++;
            }
            break;
        case 'l':
            p++;
            size = SIZE_64;
            if (*p == 'l')
                p++;
            break;
        case 'z': case 'j': case 't':
            p++;
            size = SIZE_64;
            break;
        default:
            break;
        }

        /* 5. the conversion letter */
        char letter = *p;
        if (letter == '\0') {
            /* Format ended in the middle of a %...: print what we saw. */
            out_run(&e, conversion_start, (size_t)(p - conversion_start));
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
            if (size == SIZE_64)         v = va_arg(ap, int64_t);
            else if (size == SIZE_SHORT) v = (short)va_arg(ap, int);
            else if (size == SIZE_CHAR)  v = (signed char)va_arg(ap, int);
            else                         v = va_arg(ap, int);
            /* Negating the most negative number overflows in signed math,
             * so negate in unsigned math instead. */
            uint64_t magnitude = v < 0 ? -(uint64_t)v : (uint64_t)v;
            const char *sign = v < 0 ? "-" : spec.plus ? "+" : spec.space ? " " : "";
            out_number(&e, &spec, magnitude, 10, false, sign, false);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            uint64_t v;
            if (size == SIZE_64)         v = va_arg(ap, uint64_t);
            else if (size == SIZE_SHORT) v = (unsigned short)va_arg(ap, unsigned int);
            else if (size == SIZE_CHAR)  v = (unsigned char)va_arg(ap, unsigned int);
            else                         v = va_arg(ap, unsigned int);
            unsigned base = letter == 'u' ? 10 : letter == 'o' ? 8 : 16;
            const char *prefix = "";
            if (spec.alternate && v != 0)
                prefix = letter == 'x' ? "0x" : letter == 'X' ? "0X" : "";
            out_number(&e, &spec, v, base, letter == 'X', prefix,
                       spec.alternate && letter == 'o');
            break;
        }
        case 'p': {
            uintptr_t v = (uintptr_t)va_arg(ap, void *);
            out_number(&e, &spec, v, 16, false, "0x", false);
            break;
        }
        case '%':
            out(&e, '%');
            break;
        case 'n':
            /* Writing through it is the classic format-string attack:
             * never. Shown verbatim, its argument taken off the list. */
            (void)va_arg(ap, void *);
            out_run(&e, conversion_start, (size_t)(p - conversion_start));
            break;
        default:
            /* Unknown conversion: print it unchanged so the bug is visible. */
            out_run(&e, conversion_start, (size_t)(p - conversion_start));
            break;
        }
    }

    va_end(ap);
    return e.count;
}

size_t kvformat(format_emit_fn emit, void *context, const char *format, va_list args)
{
    struct emitter e = { .emit = emit, .run = NULL, .argument = NULL, .context = context,
                         .count = 0 };
    return format_engine(e, format, args);
}

size_t kvformat_runs(format_run_fn run, void *context, const char *format, va_list args)
{
    struct emitter e = { .emit = NULL, .run = run, .argument = NULL, .context = context,
                         .count = 0 };
    return format_engine(e, format, args);
}

size_t kvformat_args(format_run_fn run, format_run_fn argument, void *context,
                     const char *format, va_list args)
{
    struct emitter e = { .emit = NULL, .run = run, .argument = argument, .context = context,
                         .count = 0 };
    return format_engine(e, format, args);
}

/* ============================================= output to a text buffer === */

struct buffer_context {
    char  *buffer;
    size_t size;        /* total capacity, including room for '\0'      */
    size_t used;        /* characters written so far (excluding '\0')   */
};

static void run_to_buffer(const char *text, size_t length, void *context)
{
    struct buffer_context *b = context;
    /* Keep the last byte free for the terminating '\0'. Characters beyond
     * the end are simply counted (by the engine) but not stored. */
    if (b->used + 1 >= b->size)
        return;
    size_t room = b->size - 1 - b->used;
    size_t n = length < room ? length : room;
    memcpy(b->buffer + b->used, text, n);
    b->used += n;
}

size_t kvsnprintf(char *buffer, size_t size, const char *format, va_list args)
{
    struct buffer_context b = { .buffer = buffer, .size = size, .used = 0 };
    size_t total = kvformat_runs(run_to_buffer, &b, format, args);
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

