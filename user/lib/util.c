/*
 * util.c - exit, abort and small helpers for user programs.
 *
 * Also in the musl bridge (user/musl/musl.mk, KOVALEN_MUSL): there exit
 * is musl's, which runs atexit handlers and flushes stdio first.
 */
#include "kovalen.h"

#ifndef KOVALEN_MUSL
void exit(int code)
{
    syscall1(SYS_EXIT, code);
    /* SYS_EXIT never returns. If it somehow did, crash instead of running
     * off into whatever comes next. */
    for (;;)
        __asm__ volatile ("ud2");
}
#endif

void abort_with(const char *message)
{
    printf("\n*** %s: program stopped (pid %ld)\n", message, (long)getpid());
    exit(ABORT_EXIT_CODE);
}

bool parse_int(const char *text, int64_t *out)
{
    bool negative = *text == '-';
    if (negative)
        text++;
    if (*text == '\0')
        return false;
    uint64_t value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9')
            return false;
        uint64_t digit = (uint64_t)(*text - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return false;                   /* would overflow */
        value = value * 10 + digit;
    }
    if (value > (uint64_t)INT64_MAX + (negative ? 1 : 0))
        return false;
    *out = negative ? (int64_t)(0 - value) : (int64_t)value;
    return true;
}

void describe_exit_code(int code, char *buffer, size_t size)
{
    if (code == EXIT_KILLED)
        snprintf(buffer, size, "killed");
    else if (code == EXIT_OUT_OF_MEMORY)
        snprintf(buffer, size, "ended by the kernel: out of memory");
    else if (EXIT_IS_CRASH(code))
        snprintf(buffer, size, "crashed: %s", exception_name_of(EXIT_CRASH_VECTOR(code)));
    else if (EXIT_IS_SIGNAL(code))
        snprintf(buffer, size, "ended by signal %d", EXIT_SIGNAL_NUMBER(code));
    else if (code == ABORT_EXIT_CODE)
        snprintf(buffer, size, "aborted (exit code %d)", code);
    else
        snprintf(buffer, size, "exit code %d", code);
}

long program_log(unsigned level, const char *format, ...)
{
    char line[LOG_LINE_MAX + 1];
    va_list args;
    va_start(args, format);
    size_t n = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (n > LOG_LINE_MAX)
        n = LOG_LINE_MAX;               /* cut, as the kernel would */
    if (n == 0)
        return -EINVAL;
    return log_write(level, line, n);
}
