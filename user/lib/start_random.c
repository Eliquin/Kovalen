/*
 * start_random.c - the secrets a native program starts with, and what
 * happens when its stack canary is found broken (audit 14, R4-M2).
 *
 * STACK CANARIES
 * Native programs are compiled with -fstack-protector-strong and
 * -mstack-protector-guard=global (GNUmakefile USER_CFLAGS, as the
 * kernel): every function with a local array, or a local whose address
 * is taken, puts __stack_chk_guard on its stack below the return address
 * when it starts, and compares it before it returns. A write past the end
 * of a stack buffer must go through the copy to reach the return address,
 * so the comparison fails and __stack_chk_fail ends the program - the
 * overflow is never returned through. One guard for every thread (the
 * kernel's way too): a thread's TCB (thread.c) needs no slot for it.
 *
 * WHERE THE SECRETS COME FROM
 * The kernel gives every program 16 unpredictable bytes from its random
 * generator (AT_RANDOM in the auxiliary vector, abi/program.h). crt0
 * copies them here BEFORE any C code runs - a protected function that
 * was running while the guard changed would fail its own check:
 *   bytes 0-7    __stack_chk_guard, its lowest byte set to zero (as glibc
 *                and musl do): a string overflow (strcpy, an unbounded
 *                scan) can't write the canary back, since it can't write
 *                a zero byte in the middle of a string
 *   bytes 8-15   kovalen_malloc_key: the key of malloc's header checks
 *                (malloc.c), so a fake block header can't be made
 * The values below are only for a program started without AT_RANDOM,
 * which Kovalen's loader never does.
 *
 * This file itself is never protected (no_stack_protector): the guard's
 * failure path must not check the guard again.
 */
#include "kovalen.h"

uintptr_t __stack_chk_guard = 0x5a17c0ffee00d500ull;
uint64_t kovalen_malloc_key;

/* Called by a protected function whose canary changed: its stack frame is
 * damaged, so nothing that might use it runs - no stdio (its lock may be
 * held by the damaged code), no exit handlers: a message straight to the
 * console and the program's end, with the abort code. */
__attribute__((noreturn, no_stack_protector)) void __stack_chk_fail(void);
__attribute__((noreturn, no_stack_protector)) void __stack_chk_fail(void)
{
    static const char message[] =
        "\n*** stack smashing detected: a buffer on the stack was overrun; program stopped\n";
    static const char logged[] = "stack smashing detected: a buffer on the stack was overrun; "
                                 "the program was stopped";
    console_write(message, sizeof message - 1);
    log_write(LOG_PROBLEM, logged, sizeof logged - 1);  /* also where no console is seen */
    syscall1(SYS_EXIT, ABORT_EXIT_CODE);
    for (;;)
        __asm__ volatile ("ud2");
}
