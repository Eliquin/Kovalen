/*
 * kprintf.c - our own small printf.
 *
 * How does a function take a variable number of arguments (like printf)?
 * C provides <stdarg.h> (it comes with the compiler, so it works without a
 * C library): va_start begins reading the extra arguments, va_arg takes the
 * next one, and va_end finishes.
 */
#include <stdarg.h>
#include <stdint.h>
#include "kprintf.h"
#include "screen.h"
#include "serial.h"
#include "io.h"

/* Every character goes to BOTH outputs. */
void kputc(char c)
{
    screen_putc(c);
    serial_putc(c);
}

static void kputs(const char *s)
{
    while (*s)
        kputc(*s++);
}

/*
 * Print a number in any base (10 = decimal, 16 = hexadecimal).
 * We get the digits backwards (lowest first, using % base), store them in a
 * buffer, then print the buffer in reverse.
 */
static void print_unsigned(uint64_t value, unsigned base)
{
    const char *digits = "0123456789abcdef";
    char buffer[32];
    int i = 0;

    do {
        buffer[i++] = digits[value % base];
        value /= base;
    } while (value != 0);

    while (i > 0)
        kputc(buffer[--i]);
}

void kprintf(const char *format, ...)
{
    va_list args;
    va_start(args, format);

    for (const char *p = format; *p != '\0'; p++) {
        if (*p != '%') {            /* ordinary character: just print it */
            kputc(*p);
            continue;
        }

        p++;                        /* look at the letter after the % */

        /*
         * Size: "%d" means an int (32 bits), "%ld" means a long (64 bits).
         * We MUST read exactly the type that was passed in, or we get
         * garbage. So check for an 'l' (or "ll") before the letter.
         */
        int is_long = 0;
        while (*p == 'l') {
            is_long = 1;
            p++;
        }

        switch (*p) {
        case 's': {
            const char *s = va_arg(args, const char *);
            kputs(s ? s : "(null)");
            break;
        }
        case 'c':
            kputc((char)va_arg(args, int));
            break;
        case 'd': {
            int64_t v = is_long ? va_arg(args, int64_t) : va_arg(args, int);
            uint64_t magnitude = (uint64_t)v;
            if (v < 0) {
                kputc('-');
                magnitude = -magnitude;   /* works even for the minimum value */
            }
            print_unsigned(magnitude, 10);
            break;
        }
        case 'u':
            print_unsigned(is_long ? va_arg(args, uint64_t) : va_arg(args, unsigned), 10);
            break;
        case 'x':
            print_unsigned(is_long ? va_arg(args, uint64_t) : va_arg(args, unsigned), 16);
            break;
        case 'p':
            kputs("0x");
            print_unsigned((uint64_t)va_arg(args, void *), 16);
            break;
        case '%':
            kputc('%');
            break;
        case '\0':                  /* format string ended right after % */
            p--;
            break;
        default:                    /* unknown: print it as-is */
            kputc('%');
            kputc(*p);
            break;
        }
    }

    va_end(args);
}

void panic(const char *message)
{
    interrupts_disable();
    screen_set_color(COLOR_RED);
    kprintf("\n*** KERNEL PANIC: %s ***\nSystem halted.\n", message);
    for (;;)
        cpu_halt();     /* interrupts are off, so this sleeps forever */
}
