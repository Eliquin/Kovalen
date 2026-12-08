/*
 * memtest_cmds_test.c - the memory test finds a wrong word where one is,
 * none where none is, and the command gives every page back.
 */
#include "test/ktest.h"
#include "shell/memtest_cmds.h"
#include "proc/cred.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "lib/errno.h"

KTEST(memtest_patterns_find_a_flipped_bit)
{
    phys_addr_t at = pmm_alloc_pages(4);
    KCHECK(at != PHYS_NULL);
    if (at == PHYS_NULL)
        return;
    uint64_t *p = phys_to_virt(at);
    for (int pattern = 0; pattern < MEMTEST_PATTERNS; pattern++) {
        uint64_t bad = 0, expected = 0, actual = 0;
        memtest_fill(p, 4 * 4096, at, pattern, 1234);
        KCHECK_EQ(memtest_check(p, 4 * 4096, at, pattern, 1234, &bad, &expected, &actual), 0);
        p[777] ^= 1ull << 13;
        KCHECK_EQ(memtest_check(p, 4 * 4096, at, pattern, 1234, &bad, &expected, &actual), 1);
        KCHECK_EQ(bad, at + 777 * 8);
        KCHECK_EQ(expected ^ actual, 1ull << 13);
    }
    /* The patterns differ from word to word and from each other. */
    KCHECK(memtest_value(MEMTEST_OWN_ADDRESS, 8, 0) != memtest_value(MEMTEST_OWN_ADDRESS, 16, 0));
    KCHECK(memtest_value(MEMTEST_CHECKER, 0, 0) == ~memtest_value(MEMTEST_CHECKER_INVERTED, 0, 0));
    KCHECK(memtest_value(MEMTEST_WALKING_ONES, 8, 0) == 2);
    KCHECK(memtest_value(MEMTEST_RANDOM, 8, 1) != memtest_value(MEMTEST_RANDOM, 8, 2));
    pmm_free_pages(at, 4);
}

KTEST(memtest_command_tests_and_gives_the_pages_back)
{
    struct pmm_stats before, after;
    pmm_get_stats(&before);
    KCHECK_EQ(memtest_run("16 2"), 0);
    pmm_get_stats(&after);
    /* Every page back (others may free or take a few meanwhile: 16 MiB
     * kept would be 4096 pages short). */
    KCHECK(after.free_pages + 256 >= before.free_pages);
    KCHECK_EQ(memtest_run("x"), -EINVAL);
    KCHECK_EQ(memtest_run("16 0"), -EINVAL);
    struct cred was = cred_set_current(CRED_USER);
    KCHECK_EQ(memtest_run("16"), -EPERM);
    cred_set_current(was);
}
