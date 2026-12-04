/*
 * stack_protector_test.c - the stack canary is set and secret.
 *
 * (That an overwritten canary stops the kernel is shown by the shell's
 * `crash smash`: a test can't survive it.)
 */
#include <stddef.h>
#include "test/ktest.h"
#include "lib/stack_protector.h"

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
