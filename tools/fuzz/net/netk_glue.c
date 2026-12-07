/*
 * netk_glue.c - what netk's main.c gives its protocol code, for the host
 * fuzzers (tools/fuzz/net): the log and the pointer to the "kernel"
 * (struct netk_io), which each harness sets to its own recorder.
 *
 * The log lines are formatted into a buffer and thrown away: a format
 * string that reads past what it was given still shows up under the
 * sanitizers.
 */
#include <stdarg.h>
#include <stdio.h>
#include "netk.h"

const struct netk_io *netk_io;
bool netk_quiet = true;

void netk_log(const char *format, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
}
