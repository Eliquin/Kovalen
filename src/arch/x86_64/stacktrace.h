/* stacktrace.h - print the chain of function calls. See stacktrace.c. */
#ifndef ARCH_X86_64_STACKTRACE_H
#define ARCH_X86_64_STACKTRACE_H

#include <stdint.h>

/* Print the return addresses found by following the rbp chain. */
void stacktrace_print(uint64_t rbp);

#endif
