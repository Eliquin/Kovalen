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

/* CPUID leaf 7, EBX bit 18 (Intel SDM vol. 2, CPUID). Leaf 7 exists only
 * when leaf 0 says so. */
static bool cpu_has_rdseed(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    if (a < 7)
        return false;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    return (b & (1u << 18)) != 0;
}

/* What the canary was made from (stack_protector_sources). */
static unsigned canary_sources;

unsigned stack_protector_sources(void)
{
    return canary_sources;
}

/*
 * Not protected itself: it changes the value every protected function
 * compares against, so a protected caller still running would see a
 * different canary on its way out. Its callers (kmain) aren't protected
 * either, and everything it calls returns before the change.
 *
 * K887: RDSEED first (the hardware's entropy source itself, not its
 * generator's output), then RDRAND, each tried a few times as the SDM
 * advises (they may run dry for a moment), and the time-stamp counter
 * always mixed in - alone it is only "different on every boot". Plain
 * instructions: no MSR is read or written.
 */
__attribute__((no_stack_protector))
void stack_protector_init(void)
{
    uint64_t value = 0;
    unsigned sources = STACK_CANARY_TSC;
    if (cpu_has_rdseed()) {
        for (int tries = 0; tries < 10; tries++) {
            uint64_t seed;
            uint8_t ok;
            __asm__ volatile ("rdseed %0; setc %1" : "=r"(seed), "=qm"(ok) :: "cc");
            if (ok) {
                value ^= seed;
                sources |= STACK_CANARY_RDSEED;
                break;
            }
            __builtin_ia32_pause();
        }
    }
    if (cpu_has_rdrand()) {
        for (int tries = 0; tries < 10; tries++) {
            uint64_t random;
            uint8_t ok;
            __asm__ volatile ("rdrand %0; setc %1" : "=r"(random), "=qm"(ok) :: "cc");
            if (ok) {
                value ^= random;
                sources |= STACK_CANARY_RDRAND;
                break;
            }
        }
    }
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
    canary_sources = sources;
    __stack_chk_guard = value;
}
