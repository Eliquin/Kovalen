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
 */
#include "learnos.h"
#include "lib/format.h"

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
    kvformat(emit, &out, format, args);
    flush(&out);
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
    return console_write(&ch, 1) == 1 ? (unsigned char)ch : -EIO;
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
    if (input_start == input_end) {
        long n = console_read(input, sizeof input);
        if (n < 0)
            return (int)n;
        input_start = 0;
        input_end = (size_t)n;
    }
    return (unsigned char)input[input_start++];
}

long readline(char *buffer, size_t capacity)
{
    if (capacity == 0)
        return -EINVAL;
    size_t length = 0;
    for (;;) {
        int c = getchar();
        if (c < 0)
            return c;
        if (c == '\n' || c == '\r') {
            putchar('\n');
            break;
        }
        if (c == '\b' || c == 127) {
            if (length > 0) {
                length--;
                console_write("\b", 1);         /* the console erases it */
            }
            continue;
        }
        if (c < ' ' || length + 1 >= capacity)
            continue;                         /* control key, or line full */
        buffer[length++] = (char)c;
        putchar(c);
    }
    buffer[length] = '\0';
    return (long)length;
}
