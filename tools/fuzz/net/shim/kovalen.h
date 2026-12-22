/*
 * kovalen.h for the host fuzzers (tools/fuzz/net): what netk's protocol
 * code (user/programs/netk: dhcp.c, wpa.c, eapol.c, wpa_keys.c) and the
 * account service's (user/programs/accountk: accounts.c, throttle.c) and
 * Search's index (user/programs/search: store.c, index.c, query.c) take
 * from the Kovalen user library - the C types and a few string
 * functions - from the build machine's C library instead, and
 * error_name() from the kernel's lib/errno.h (the user library's is the
 * same file), so that code is fuzzed unchanged.
 */
#ifndef FUZZ_KOVALEN_H
#define FUZZ_KOVALEN_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include "lib/errno.h"

/* The user library's: print the message and stop (accountk's throttle.c
 * guards an internal assumption with it). Here: stderr and abort(), which
 * the fuzzer reports as a crash. */
static inline __attribute__((noreturn)) void abort_with(const char *message)
{
    fprintf(stderr, "%s\n", message);
    abort();
}

#endif
