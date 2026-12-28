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
#include "mm/leakcheck.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "fs/vfs.h"
#include "fs/diskman.h"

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
        process_report_threads(p);      /* where it hangs (K823) */
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -2;                      /* it hung */
    }
    process_release(p);
    clipboard_clear(0);                 /* what it may have copied */
    return code;
}

/* How many entries /tmp has (-1: it can't be listed). */
static int tmp_entries(void)
{
    struct vfs_file *dir;
    if (vfs_open("/tmp", FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return -1;
    int count = 0;
    struct file_entry entry;
    while (vfs_readdir(dir, &entry) == 1)
        count++;
    vfs_close(dir);
    return count;
}

KTEST(random_system_calls_leave_the_kernel_standing)
{
    /* A warm-up run with the same calls: the kernel heap's caches, the
     * /tmp directory and the like grow once and stay. */
    struct mem_snapshot idle;
    mem_snapshot_now(&idle);
    KCHECK_EQ(fuzz("1", "3000"), 0);
    /*
     * The measurements are exact (mm/leakcheck.h explains how): wait until
     * every thread the run caused - its own, the shells of the terminals
     * it opened - is completely gone, and drop the heap's cached empty
     * slabs. A fixed sleep here used to make this check fail now and then
     * (debt K11): the clean-up after a run finishes a little later on a
     * busy machine, and a cached slab or a kernel page table could hold a
     * page that was not leaked at all.
     */
    struct mem_snapshot before;
    /* The disk manager describes the disks the first time a program looks
     * (the run's SYS_DISK calls), in its own thread, and keeps that
     * description: let it finish now, or it lands in the measurement. */
    diskman_settle(5000);
    KCHECK(mem_settle(idle.threads, 10000, &before));
    /* What the runs may make in /tmp includes names nobody chose: a path
     * argument pointing into the fuzzer's buffer, while its working
     * folder is /tmp. The fuzzer removes all it made, by listing /tmp;
     * a leftover would otherwise only show as a heap object or two
     * (its ramfs node) below. */
    int tmp_before = tmp_entries();

    static const char *const seeds[] = { "1", "2", "3", "4", "5", "6" };
    for (size_t i = 0; i < sizeof seeds / sizeof seeds[0]; i++) {
        int code = fuzz(seeds[i], "3000");
        if (code != 0)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "fuzz seed %s: exit code %d",
                       seeds[i], code);
    }
    /* The same seed again: everything it took is back. */
    KCHECK_EQ(fuzz("1", "3000"), 0);
    struct mem_snapshot after;
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK(after.threads <= before.threads); /* fewer: an earlier test's thread ended; no leak */
    KCHECK_EQ(tmp_entries(), tmp_before);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.empty_kernel_tables, 0);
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
