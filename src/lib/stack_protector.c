/*
 * stack_protector.c - the kernel's stack canary.
 *
 * The kernel is built with -fstack-protector-strong: every function with
 * an array (or whose locals' addresses escape) gets a secret value - the
 * "canary" - placed between its locals and its return address. Before
 * returning, the function checks the canary is still there. A buffer
 * overflow that runs up the stack towards the return address must go
 * through the canary first, so it is caught BEFORE the function returns
 * to an address an attacker chose; the kernel stops with a report.
 *
 * The canary must be secret, so it is random, picked at boot. Its lowest
 * byte is always 0: an overflow made by a string copy stops at a '\0',
 * so it can't write the canary back as it was.
 *
 * (-mstack-protector-guard=global: one value for the whole kernel, in
 * __stack_chk_guard. Linux keeps it per CPU; one value is simpler and
 * the protection is the same.)
 */
#include <stdint.h>
#include <stdbool.h>
#include "lib/stack_protector.h"
#include "lib/panic.h"

/* Until stack_protector_init: a fixed value (not secret, but never 0). */
uintptr_t __stack_chk_guard = 0x5e1f00d1c0a7ee00ull;

__attribute__((noreturn))
void __stack_chk_fail(void)
{
    panic("stack smashing detected: a function's stack canary was overwritten, "
          "i.e. something wrote past the end of an array on the kernel stack");
}

static bool cpu_has_rdrand(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    return (c & (1u << 30)) != 0;
}

/*
 * Not protected itself: it changes the value every protected function
 * compares against, so a protected caller still running would see a
 * different canary on its way out. Its callers (kmain) aren't protected
 * either, and everything it calls returns before the change.
 */
__attribute__((no_stack_protector))
void stack_protector_init(void)
{
    uint64_t value = 0;
    if (cpu_has_rdrand()) {
        for (int tries = 0; tries < 10; tries++) {
            uint8_t ok;
            __asm__ volatile ("rdrand %0; setc %1" : "=r"(value), "=qm"(ok) :: "cc");
            if (ok)
                break;
            value = 0;
        }
    }
    /* Without RDRAND (or if it failed): the time-stamp counter, mixed.
     * Weaker, but different on every boot. */
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t tsc = ((uint64_t)hi << 32) | lo;
    value ^= tsc * 0x9E3779B97F4A7C15ull;
    value ^= value >> 29;
    value *= 0xBF58476D1CE4E5B9ull;
    value ^= value >> 32;
    value &= ~0xffull;                  /* the '\0' byte (see the top) */
    if (value == 0)
        value = 0x1234567800ull;
    __stack_chk_guard = value;
}
