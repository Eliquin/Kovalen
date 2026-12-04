/*
 * fuzz_test.c - random system calls from an ordinary user's program
 * (user/programs/fuzz.c) must leave the kernel standing, and give back
 * everything they took.
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/clipboard.h"
#include "sched/thread.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "fs/vfs.h"

static uint64_t free_pages(void)
{
    struct pmm_stats s;
    pmm_get_stats(&s);
    return s.free_pages;
}

static uint64_t live_allocations(void)
{
    struct kheap_stats s;
    kheap_get_stats(&s);
    return s.live_allocations;
}

/* Run fuzz SEED CALLS as `user`; its exit code (or -1). */
static int fuzz(const char *seed, const char *calls)
{
    const char *argv[] = { "fuzz", seed, calls };
    struct cred user = CRED_USER;
    struct process *p;
    if (process_spawn_as("fuzz", argv, 3, NULL, "/", 0, &user, &p) < 0)
        return -1;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(120000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -2;                      /* it hung */
    }
    process_release(p);
    clipboard_clear(0);                 /* what it may have copied */
    return code;
}

KTEST(random_system_calls_leave_the_kernel_standing)
{
    /* A warm-up run with the same calls: the kernel heap's caches, the
     * /tmp directory and the like grow once and stay. */
    KCHECK_EQ(fuzz("1", "3000"), 0);
    thread_sleep_ms(30);
    uint64_t pages = free_pages();
    uint64_t allocations = live_allocations();

    static const char *const seeds[] = { "1", "2", "3", "4", "5", "6" };
    for (size_t i = 0; i < sizeof seeds / sizeof seeds[0]; i++) {
        int code = fuzz(seeds[i], "3000");
        if (code != 0)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "fuzz seed %s: exit code %d",
                       seeds[i], code);
    }
    /* The same seed again: everything it took is back. */
    KCHECK_EQ(fuzz("1", "3000"), 0);
    thread_sleep_ms(30);
    KCHECK_EQ(live_allocations(), allocations);
    KCHECK_EQ(free_pages(), pages);
    struct file_info info;                  /* it tidied up after itself */
    KCHECK_EQ(vfs_stat("/tmp/fz1", &info), -ENOENT);
}

/* ------------------------------------------------------------- ASLR -- */

KTEST(each_program_gets_its_own_random_layout)
{
    enum { RUNS = 8 };
    uint64_t stacks[RUNS], maps[RUNS];
    for (int i = 0; i < RUNS; i++) {
        const char *argv[] = { "hello" };
        struct process *p;
        KCHECK_EQ(process_spawn("hello", argv, 1, NULL, &p), 0);
        int code = -1;
        process_wait(p, &code, false, WAIT_FOREVER);
        stacks[i] = p->stack_top;
        maps[i] = p->map_base;
        process_release(p);
        KCHECK_EQ(code, 0);                 /* and it ran fine there */
        KCHECK_EQ(stacks[i] % PAGE_SIZE, 0);
        KCHECK_EQ(maps[i] % PAGE_SIZE, 0);
        KCHECK(stacks[i] <= USER_STACK_TOP);
        KCHECK(stacks[i] > USER_STACK_TOP - ASLR_STACK_PAGES * PAGE_SIZE);
        KCHECK(maps[i] >= USER_MAP_START);
        KCHECK(maps[i] < USER_MAP_START + ASLR_MAP_PAGES * PAGE_SIZE);
    }
    /* Random: not all the same (the chance of 8 equal draws is nil). */
    int different_stacks = 0, different_maps = 0;
    for (int i = 1; i < RUNS; i++) {
        different_stacks += stacks[i] != stacks[0];
        different_maps += maps[i] != maps[0];
    }
    KCHECK(different_stacks >= RUNS - 2);
    KCHECK(different_maps >= RUNS - 2);
}
