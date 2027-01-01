/*
 * shim/kovalen.h - what the Terminal's models (grid.c, tabs.c, paste.c)
 * take from Kovalen's C library, from the host's instead, so the fuzzer
 * (fuzz_terminal.c) builds them unchanged on the host. glibc 2.38 and
 * later have strlcpy; nothing else here is Kovalen's own.
 */
#ifndef TERMINAL_FUZZ_SHIM_KOVALEN_H
#define TERMINAL_FUZZ_SHIM_KOVALEN_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#endif
