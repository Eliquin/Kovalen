/*
 * stack_protector_test.c - the stack canary is set and secret.
 *
 * (That an overwritten canary stops the kernel is shown by the shell's
 * `crash smash`: a test can't survive it.)
 */
#include <stddef.h>
#include "test/ktest.h"
#include "lib/stack_protector.h"
#include "lib/klog.h"

KTEST(stack_canary_is_random_and_starts_with_a_zero_byte)
{
    uintptr_t guard = __stack_chk_guard;
    KCHECK(guard != 0);
    KCHECK(guard != 0x5e1f00d1c0a7ee00ull);         /* not the build-time value */
    KCHECK_EQ(guard & 0xff, 0);                       /* stops string overflows */
    KCHECK((guard >> 8) != 0);                        /* and the rest is not empty */
}

/* A protected function that stays inside its array returns normally. */
__attribute__((noinline))
static int fill_array(char *out, size_t count)
{
    char buffer[32];
    for (size_t i = 0; i < count && i < sizeof buffer; i++)
        buffer[i] = (char)i;
    __asm__ volatile ("" : : "r"(buffer) : "memory");
    *out = buffer[count - 1];
    return (int)count;
}

KTEST(stack_protected_functions_run_normally)
{
    char last = 0;
    KCHECK_EQ(fill_array(&last, 32), 32);
    KCHECK_EQ(last, 31);
}

/* K887: the canary takes RDSEED and RDRAND when the processor has them,
 * not the time counter alone. (Telling only on a processor with them:
 * the Legion, KVM, TEST_CPU=max; QEMU's default one has neither.) */
KTEST(stack_canary_uses_rdseed_and_rdrand_when_there)
{
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    bool rdrand = (c & (1u << 30)) != 0;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    bool rdseed = false;
    if (a >= 7) {
        __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
        rdseed = (b & (1u << 18)) != 0;
    }
    unsigned sources = stack_protector_sources();
    KCHECK(sources & STACK_CANARY_TSC);
    /* (Ten tries each: a source that has it and still never answered
     * would be a broken processor, worth a failed test.) */
    KCHECK_EQ((sources & STACK_CANARY_RDRAND) != 0, rdrand);
    KCHECK_EQ((sources & STACK_CANARY_RDSEED) != 0, rdseed);
    klog_info("stack canary test: made from the TSC%s%s", rdrand ? ", RDRAND" : "",
              rdseed ? ", RDSEED" : "");
}
