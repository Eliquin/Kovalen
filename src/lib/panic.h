/*
 * panic.h - what the kernel does when it finds a bug in itself.
 *
 * A kernel can't "just crash" like a normal program - there's nobody above
 * it to clean up. If it continues after detecting broken internal state, it
 * may corrupt your files. So the safe answer is: STOP IMMEDIATELY, and print
 * as much information as possible to help find the bug.
 *
 *   panic("disk %d gave impossible size %lu", n, size);
 *       Print the message + a stack trace, then halt.
 *
 *   KASSERT(pointer != NULL);
 *       "This must be true. If it isn't, there's a bug." Panics with the
 *       condition's text, file and line number when it's false.
 *
 * Use KASSERT for things that can only go wrong because of a KERNEL BUG.
 * Never use it for things that can legitimately happen (a missing file, a
 * full disk, bad input from a user): those must return an error instead.
 */
#ifndef LIB_PANIC_H
#define LIB_PANIC_H

#include <stdint.h>
#include <stdbool.h>
#include "lib/kprintf.h"

__attribute__((noreturn)) void panic(const char *format, ...) KPRINTF_FORMAT(1, 2);

/*
 * Lower-level pieces, for the CPU exception handler which prints its own
 * report (registers etc.) first:
 *   panic_begin()  - claim the "panicking" state, stop interrupts. If we
 *                    were ALREADY panicking (a crash inside the crash
 *                    handler) it does not return: a bounded wait for the
 *                    first report, then (if that never finished) one serial
 *                    line, the end marker and the test runner's exit (K887).
 *   panic_finish() - the shared context (lib/crash_report.h), the final
 *                    message, notify the test runner, halt forever.
 */
void panic_begin(void);
__attribute__((noreturn)) void panic_finish(void);

/* True once a panic has started (e.g. so the screen code can skip locks). */
bool panic_in_progress(void);
/* True on the CPU that is printing the panic's report (idt.c: an NMI
 * there is ignored; on every other CPU it halts). */
bool panic_here(void);
/* The rule panic_here applies, apart (a test checks it): does the claim
 * `owner` (0 nobody, APIC id + 1, or PANIC_OWNER_EARLY) name `me`? */
#define PANIC_OWNER_EARLY 0xFFFFFFFFu
bool panic_owner_is(uint32_t owner, uint32_t me);
/* make test's nested-crash check only (kmain, "selftest
 * nested_crash_test"): the next report faults on purpose (K887). */
void panic_test_fault_in_report(void);

/*
 * __builtin_expect tells the compiler the condition is almost always true,
 * so it places the panic code out of the way of the fast path.
 */
#define KASSERT(condition)                                                   \
    do {                                                                     \
        if (__builtin_expect(!(condition), 0))                               \
            panic("assertion failed: %s\n  at %s:%d in %s()",                \
                  #condition, __FILE__, __LINE__, __func__);                 \
    } while (0)

/* Checks done when the code is COMPILED, e.g. that a struct has the exact
 * size the hardware expects. Costs nothing at runtime. */
#define STATIC_ASSERT(condition, message) _Static_assert(condition, message)

#endif
