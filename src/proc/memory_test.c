/*
 * memory_test.c - memory on demand, SYS_MEMORY, the page cache and futexes
 * shared between programs (debts K5, K42).
 *
 * Most checks run inside user/programs/maptest.c, the way a program uses
 * memory; the tests here run it in its various modes and measure from
 * the kernel side what a program can't see: how a program was ended, the
 * page cache's pages, the RAM given back afterwards.
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "mm/user_memory.h"
#include "mm/page_cache.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "mm/leakcheck.h"
#include "mm/kheap.h"
#include "mm/compressed.h"
#include "fs/vfs.h"
#include "sync/futex.h"
#include "proc/shm.h"
#include "arch/x86_64/tlb_stats.h"
#include "abi/memory.h"
#include "abi/file.h"
#include "abi/syscall.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sched/rgroup.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/string.h"

static struct process *start(const char *const *argv, size_t argc)
{
    struct cred user = CRED_USER;
    struct process *p;
    if (process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &user, &p) < 0)
        return NULL;
    return p;
}

/* Wait (at most `ms`) for p; its exit code, or -99999 if it hung (then it
 * is killed). Releases p. */
static int finish(struct process *p, uint64_t ms)
{
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    return code;
}

/* The same, as another ordinary account. */
static struct process *start_other(const char *const *argv, size_t argc)
{
    struct cred other = { UID_USER + 1, GID_USERS, 0 };
    struct process *p;
    if (process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &other, &p) < 0)
        return NULL;
    return p;
}

static int run(const char *const *argv, size_t argc)
{
    struct process *p = start(argv, argc);
    return p != NULL ? finish(p, 120000) : -1;
}

/* ---------------------------------------------- holding RAM for pressure -- */

/* Pages taken from the page allocator, chained through their first word. */
struct grab {
    phys_addr_t first;
    size_t      count;
};

static uint64_t free_pages(void)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return stats.free_pages;
}

/* Take pages until only `leave` are free. */
static void grab_until(struct grab *g, uint64_t leave)
{
    while (free_pages() > leave) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = g->first;
        g->first = page;
        g->count++;
    }
}

static void grab_release(struct grab *g)
{
    while (g->first != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(g->first);
        pmm_free_page(g->first);
        g->first = next;
    }
    g->count = 0;
}

/* ------------------------------------------------------------ the tests -- */

/* Every single-program check of maptest, twice; the second round gives
 * back exactly what the first did (pages, heap objects, caches). */
KTEST(maptest_passes_and_gives_every_page_back)
{
    const char *argv[] = { "maptest" };
    struct mem_snapshot idle, before, after;
    mem_snapshot_now(&idle);
    size_t caches = page_cache_count();
    KCHECK_EQ(run(argv, 1), 0);                 /* warm-up: caches grow once */
    KCHECK(mem_settle(idle.threads, 10000, &before));
    struct user_memory_stats s0, s1;
    user_memory_get_stats(&s0);
    KCHECK_EQ(run(argv, 1), 0);
    KCHECK(mem_settle_like(&before, 10000, &after));
    user_memory_get_stats(&s1);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(page_cache_count(), caches);      /* every cache gone again */
    KCHECK(s1.faults > s0.faults);              /* pages came at first touch */
    KCHECK(s1.copy_on_write > s0.copy_on_write);/* the private file mapping */
    KCHECK_EQ(s1.committed, s0.committed);      /* every promise taken back */
    KCHECK_EQ(s1.backed, s0.backed);
}

/* A write to a page made read-only, and a touch past a mapped file's end,
 * end the program with a page fault (exception 14) - and nothing more. */
KTEST(bad_accesses_to_mapped_memory_end_the_program)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    const char *readonly[] = { "maptest", "write-readonly" };
    const char *past[] = { "maptest", "past-end" };
    KCHECK_EQ(run(readonly, 2), EXIT_CRASHED(14));
    KCHECK_EQ(run(past, 2), EXIT_CRASHED(14));
    vfs_unlink("/tmp/maptest-file");
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
}

/* Promises are refused when the machine could not keep them all. */
KTEST(commit_accounting_refuses_more_than_the_machine_has)
{
    size_t mine = 0;
    uint64_t total = free_pages() + page_cache_clean_pages();
    KCHECK_EQ(user_memory_commit(NULL, &mine, SIZE_MAX, total), -ENOMEM);
    KCHECK_EQ(mine, 0);
    KCHECK_EQ(user_memory_commit(NULL, &mine, 10, 11), -ENOMEM);    /* the program's cap */
    KCHECK_EQ(user_memory_commit(NULL, &mine, SIZE_MAX, 16), 0);
    KCHECK_EQ(mine, 16);
    user_memory_uncommit(NULL, &mine, 16);
    KCHECK_EQ(mine, 0);
}

/*
 * Promises made at the same moment on several processors: the check and
 * the promise are one step (G1, user_memory_commit), so with room for one
 * promise of this size at a time, two never hold one together. Four
 * threads try 2000 times each; on one processor this still checks the
 * accounting comes back to where it started.
 */
struct commit_race {
    size_t pages;
    int holders;                /* threads holding a promise right now */
    int most_holders;           /* the most ever seen at once          */
    int granted;
};

static int commit_race_thread(void *argument)
{
    struct commit_race *race = argument;
    for (int i = 0; i < 2000; i++) {
        size_t mine = 0;
        if (user_memory_commit(NULL, &mine, SIZE_MAX, race->pages) != 0)
            continue;
        int now = __atomic_add_fetch(&race->holders, 1, __ATOMIC_SEQ_CST);
        int most = __atomic_load_n(&race->most_holders, __ATOMIC_RELAXED);
        while (now > most &&
               !__atomic_compare_exchange_n(&race->most_holders, &most, now, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            ;
        __atomic_add_fetch(&race->granted, 1, __ATOMIC_RELAXED);
        for (volatile int spin = 0; spin < 200; spin++)
            ;
        __atomic_sub_fetch(&race->holders, 1, __ATOMIC_SEQ_CST);
        user_memory_uncommit(NULL, &mine, race->pages);
    }
    return 0;
}

KTEST(commit_accounting_holds_when_promises_race)
{
    uint64_t promised_before = user_memory_promised_pages();
    /* What can be promised, counted as user_memory_commit counts it: the
     * compressed pool's credit too (K851). */
    uint64_t takeable = free_pages() + page_cache_clean_pages() + compressed_counted_pages();
    KCHECK(takeable > USER_MEMORY_RESERVE_PAGES + promised_before + 64);
    /* Three quarters of what can still be promised: one fits, two would
     * need half as much again. Not "half plus a little": the free RAM and
     * the clean cache move while the threads run (the boot's own reads,
     * K1040), and a small rise let two fit, so the check below failed
     * without any accounting fault. */
    struct commit_race race = {
        .pages = (takeable - USER_MEMORY_RESERVE_PAGES - promised_before) / 4 * 3,
    };
    struct thread *threads[4];
    for (int i = 0; i < 4; i++)
        threads[i] = thread_create("commit race", commit_race_thread, &race);
    for (int i = 0; i < 4; i++) {
        KCHECK(threads[i] != NULL);
        if (threads[i] != NULL)
            thread_join(threads[i]);
    }
    KCHECK(race.granted > 0);
    KCHECK_EQ(race.most_holders, 1);
    KCHECK_EQ(user_memory_promised_pages(), promised_before);
}

/*
 * A program that was promised memory, when the RAM is gone by the time it
 * touches it, and it is the biggest program its account could end: only it
 * is ended (EXIT_OUT_OF_MEMORY). Another account's program is never chosen
 * (the bystander), and the kernel goes on.
 */
KTEST(running_out_of_ram_at_first_touch_ends_only_that_program)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    const char *go = "/tmp/maptest-go";
    vfs_unlink(go);
    const char *bystander_argv[] = { "spin", "sleep" };
    struct process *bystander = start_other(bystander_argv, 2);
    const char *argv[] = { "maptest", "oom", "16", go };
    struct process *p = start(argv, 4);
    KCHECK(p != NULL && bystander != NULL);
    /* Wait until it has its 16 MiB promised (mapped, nothing touched). */
    uint64_t deadline = timer_deadline_ms(20000);
    while (__atomic_load_n(&p->committed_pages, __ATOMIC_RELAXED) < 4096 &&
           timer_ticks() < deadline)
        thread_sleep_ms(5);
    bool mapped = p->committed_pages >= 4096;
    struct user_memory_stats s0, s1;
    user_memory_get_stats(&s0);

    /* Now take the RAM away: only a few pages above the reserve left, and
     * no page cache to drop. */
    mem_drop_caches();
    struct grab held = { PHYS_NULL, 0 };
    /* Down to the reserves: still far too little for the program's
     * promised pages, but /tmp (a ramfs, which keeps its own larger
     * reserve) can still make the file that tells it to go. */
    grab_until(&held, (USER_MEMORY_RESERVE_PAGES > RAMFS_RESERVE_PAGES ? USER_MEMORY_RESERVE_PAGES
                                                                       : RAMFS_RESERVE_PAGES) + 8);
    struct vfs_file *f = NULL;
    int opened = vfs_open(go, FILE_WRITE | FILE_CREATE, &f);
    if (opened == 0)
        vfs_close(f);
    int code = finish(p, 30000);
    grab_release(&held);
    user_memory_get_stats(&s1);
    vfs_unlink(go);

    KCHECK(mapped);
    KCHECK_EQ(opened, 0);
    KCHECK_EQ(code, EXIT_OUT_OF_MEMORY);
    KCHECK_EQ(s1.out_of_memory, s0.out_of_memory + 1);
    /* The bystander was not touched: it ends only when we say so. */
    KCHECK_EQ(process_kill(bystander), 0);
    KCHECK_EQ(finish(bystander, 10000), EXIT_KILLED);
    /* And programs still start and get memory. */
    const char *again[] = { "maptest", "touch-futex" };
    KCHECK_EQ(run(again, 2), 0);
    /* Apart from the block cache: RAM was taken away, so it gave its
     * clean blocks back and fills again meanwhile (mem_drop_caches). */
    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
}

/*
 * Audit MM-4: process 1 out of RAM in its own code (ring 3) is never
 * ended - ending it stops the kernel. It waits for memory and goes on
 * once RAM comes back. The stand-in process 1 runs under a user account,
 * so the only program its out-of-memory rounds may end is itself (never
 * picked): nothing else in the test machine is touched.
 */
static volatile int oom_init_code;
static volatile bool oom_init_ended;

static void oom_init_hook(int exit_code)
{
    oom_init_code = exit_code;
    __atomic_store_n(&oom_init_ended, true, __ATOMIC_RELEASE);
}

KTEST(process_one_out_of_ram_waits_for_memory_and_is_never_ended)
{
    const char *go = "/tmp/maptest-go";
    vfs_unlink(go);
    oom_init_ended = false;
    oom_init_code = 12345;
    process_init_test_hook(oom_init_hook);
    const char *argv[] = { "maptest", "oom", "16", go };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    int spawned = process_spawn_grouped("maptest", argv, 4, NULL, "/", SPAWN_INIT, &user,
                                        NULL, NULL, NULL, &p);
    uint64_t deadline = timer_deadline_ms(20000);
    while (spawned == 0 && __atomic_load_n(&p->committed_pages, __ATOMIC_RELAXED) < 4096 &&
           timer_ticks() < deadline)
        thread_sleep_ms(5);
    bool mapped = spawned == 0 && p->committed_pages >= 4096;

    mem_drop_caches();
    struct grab held = { PHYS_NULL, 0 };
    grab_until(&held, (USER_MEMORY_RESERVE_PAGES > RAMFS_RESERVE_PAGES ? USER_MEMORY_RESERVE_PAGES
                                                                       : RAMFS_RESERVE_PAGES) + 8);
    struct vfs_file *f = NULL;
    int opened = mapped ? vfs_open(go, FILE_WRITE | FILE_CREATE, &f) : -1;
    if (opened == 0)
        vfs_close(f);
    /* Longer than the 1 s an ordinary toucher waits before it is ended. */
    thread_sleep_ms(2500);
    bool waited = !__atomic_load_n(&oom_init_ended, __ATOMIC_ACQUIRE);
    grab_release(&held);
    /* RAM is back: it finishes its touches and ends normally. */
    deadline = timer_deadline_ms(30000);
    while (!__atomic_load_n(&oom_init_ended, __ATOMIC_ACQUIRE) && timer_ticks() < deadline)
        thread_sleep_ms(10);
    bool ended = __atomic_load_n(&oom_init_ended, __ATOMIC_ACQUIRE);
    if (spawned == 0) {
        int code;
        process_wait(p, &code, false, timer_deadline_ms(10000));
        process_release(p);
    }
    process_init_test_hook(NULL);
    vfs_unlink(go);
    KCHECK_EQ(spawned, 0);
    KCHECK(mapped);
    KCHECK_EQ(opened, 0);
    KCHECK(waited);                     /* not ended while RAM was short */
    KCHECK(ended);
    KCHECK_EQ(oom_init_code, 0);        /* and then it finished normally */
}

/*
 * Review of MM-4: process 1 held back by its OWN group's limit (its page
 * tables can't be promised) waits without ending anyone - ending other
 * programs frees nothing it may use. Here a bystander of the same account,
 * bigger and outside the group, must survive the wait; once the limit is
 * lifted process 1 finishes normally.
 */
KTEST(process_one_at_its_own_limit_waits_and_ends_nobody)
{
    const char *go = "/tmp/maptest-go";
    vfs_unlink(go);
    oom_init_ended = false;
    oom_init_code = 12345;
    struct rgroup *g = rgroup_create("init limit test");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    const char *hold_argv[] = { "maptest", "hold", "24" };
    struct process *bystander = start(hold_argv, 3);
    process_init_test_hook(oom_init_hook);
    const char *argv[] = { "maptest", "oom", "16", go };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    int spawned = process_spawn_grouped("maptest", argv, 4, NULL, "/", SPAWN_INIT, &user,
                                        NULL, NULL, g, &p);
    uint64_t deadline = timer_deadline_ms(20000);
    while (spawned == 0 && bystander != NULL &&
           (__atomic_load_n(&p->committed_pages, __ATOMIC_RELAXED) < 4096 ||
            __atomic_load_n(&bystander->private_pages, __ATOMIC_RELAXED) < 6144) &&
           timer_ticks() < deadline)
        thread_sleep_ms(5);
    bool ready = spawned == 0 && bystander != NULL && p->committed_pages >= 4096 &&
                 bystander->private_pages >= 6144;
    /* Exactly what the group holds now: the 16 MiB's new tables can't be. */
    struct rgroup_stats gs;
    rgroup_get_stats(g, &gs);
    int limited = rgroup_set_memory_limit(g, gs.committed_pages);
    struct vfs_file *f = NULL;
    int opened = ready ? vfs_open(go, FILE_WRITE | FILE_CREATE, &f) : -1;
    if (opened == 0)
        vfs_close(f);
    thread_sleep_ms(1500);
    bool waited = !__atomic_load_n(&oom_init_ended, __ATOMIC_ACQUIRE);
    int code = 0;
    bool bystander_alive = bystander != NULL &&
                           process_wait(bystander, &code, false, timer_deadline_ms(1)) < 0;
    rgroup_set_memory_limit(g, 0);
    deadline = timer_deadline_ms(30000);
    while (!__atomic_load_n(&oom_init_ended, __ATOMIC_ACQUIRE) && timer_ticks() < deadline)
        thread_sleep_ms(10);
    bool ended = __atomic_load_n(&oom_init_ended, __ATOMIC_ACQUIRE);
    if (spawned == 0) {
        process_wait(p, &code, false, timer_deadline_ms(10000));
        process_release(p);
    }
    process_init_test_hook(NULL);
    if (bystander != NULL) {
        process_kill(bystander);
        finish(bystander, 10000);
    }
    rgroup_put(g);
    vfs_unlink(go);
    KCHECK(ready);
    KCHECK_EQ(limited, 0);
    KCHECK_EQ(opened, 0);
    KCHECK(waited);                     /* held at its limit, not ended */
    KCHECK(bystander_alive);            /* and nobody was ended for it */
    KCHECK(ended);
    KCHECK_EQ(oom_init_code, 0);        /* then it finished normally */
}

/*
 * K94: when RAM runs out at a first touch, the BIGGEST program of the
 * toucher's account is ended - here one holding 24 MiB - and the toucher
 * gets the RAM it gave back and finishes normally.
 */
KTEST(running_out_of_ram_ends_the_biggest_program_instead)
{
    struct mem_snapshot before, after;
    /* The test empties the page cache below, and programs' files live in
     * it (K90): empty it for both counts, or the "after" one has the
     * pages of whatever ran before this test free. */
    mem_drop_caches();
    mem_snapshot_now(&before);
    const char *go = "/tmp/maptest-go";
    vfs_unlink(go);
    const char *hold_argv[] = { "maptest", "hold", "24" };
    struct process *big = start(hold_argv, 3);
    const char *argv[] = { "maptest", "oom", "16", go };
    struct process *p = start(argv, 4);
    KCHECK(p != NULL && big != NULL);
    uint64_t deadline = timer_deadline_ms(20000);
    while ((__atomic_load_n(&big->private_pages, __ATOMIC_RELAXED) < 6144 ||
            __atomic_load_n(&p->committed_pages, __ATOMIC_RELAXED) < 4096) &&
           timer_ticks() < deadline)
        thread_sleep_ms(5);
    bool ready = big->private_pages >= 6144 && p->committed_pages >= 4096;
    struct user_memory_stats s0, s1;
    user_memory_get_stats(&s0);

    mem_drop_caches();
    struct grab held = { PHYS_NULL, 0 };
    /* Down to the reserves: still far too little for the program's
     * promised pages, but /tmp (a ramfs, which keeps its own larger
     * reserve) can still make the file that tells it to go. */
    grab_until(&held, (USER_MEMORY_RESERVE_PAGES > RAMFS_RESERVE_PAGES ? USER_MEMORY_RESERVE_PAGES
                                                                       : RAMFS_RESERVE_PAGES) + 8);
    struct vfs_file *f = NULL;
    int opened = vfs_open(go, FILE_WRITE | FILE_CREATE, &f);
    if (opened == 0)
        vfs_close(f);
    int code = finish(p, 30000);
    int big_code = finish(big, 10000);
    grab_release(&held);
    user_memory_get_stats(&s1);
    vfs_unlink(go);

    KCHECK(ready);
    KCHECK_EQ(opened, 0);
    KCHECK_EQ(code, 0);                 /* the toucher went on */
    KCHECK_EQ(big_code, EXIT_OUT_OF_MEMORY);    /* the biggest was ended, and says why */
    KCHECK_EQ(s1.out_of_memory, s0.out_of_memory + 1);
    KCHECK(mem_settle(before.threads, 10000, &after));
    mem_drop_caches();       /* maptest's own pages, now unused */
    /* Apart from the block cache: RAM was taken away, so it gave its
     * clean blocks back and fills again meanwhile (mem_drop_caches). */
    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
}

/*
 * A fault the kernel takes while holding a spinlock is refused: the copy
 * fails with -EFAULT instead of sleeping. The futex code reads the word
 * under its bucket lock, so FUTEX_WAIT on a never-touched page meets
 * exactly that - and must then fault it in without the lock and retry.
 */
KTEST(a_fault_under_a_spinlock_is_refused_and_retried)
{
    struct user_memory_stats s0, s1;
    user_memory_get_stats(&s0);
    const char *argv[] = { "maptest", "touch-futex" };
    KCHECK_EQ(run(argv, 2), 0);
    user_memory_get_stats(&s1);
    KCHECK(s1.refused_atomic > s0.refused_atomic);
    KCHECK_EQ(futex_waiters(), 0);
}

/* K42: a futex in a shared mapping of a file - or in shared memory - is
 * the same futex in every program that maps it, at any address: one
 * program's FUTEX_WAKE wakes another's FUTEX_WAIT, and a wait with a
 * timeout still times out. */
KTEST(a_futex_in_shared_memory_works_between_programs)
{
    /* Measured from a settled start, as the tests above: taken straight
     * away, `before` could still count what the previous test was giving
     * back, and `after` then showed a few free pages MORE (a rare +4). A
     * warm-up run lets the futex and shared-memory caches grow first. */
    struct mem_snapshot idle, before, after;
    mem_snapshot_now(&idle);
    const char *warm_argv[] = { "maptest", "futex-shm" };
    KCHECK_EQ(run(warm_argv, 2), 0);
    KCHECK(mem_settle(idle.threads, 10000, &before));
    const char *path = "/tmp/maptest-futex";
    vfs_unlink(path);
    const char *wait_argv[] = { "maptest", "futex-wait", path };
    const char *wake_argv[] = { "maptest", "futex-wake", path };
    struct process *waiter = start(wait_argv, 3);
    struct process *waker = start(wake_argv, 3);
    KCHECK(waiter != NULL && waker != NULL);
    KCHECK_EQ(finish(waker, 30000), 0);
    KCHECK_EQ(finish(waiter, 30000), 0);
    const char *timeout_argv[] = { "maptest", "futex-timeout", path };
    KCHECK_EQ(run(timeout_argv, 3), 0);
    const char *shm_argv[] = { "maptest", "futex-shm" };
    KCHECK_EQ(run(shm_argv, 2), 0);
    KCHECK_EQ(futex_waiters(), 0);
    KCHECK_EQ(vfs_unlink(path), 0);
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
}

/*
 * G2c: a shared memory object unmapped and destroyed - every mapping and
 * every handle gone - while threads in two programs sleep on futexes in
 * it (maptest futex-gone-a/-b). The sleepers' futex keys alone keep the
 * object (futex.c, THE KEY): it must still be there while they sleep, and
 * go when the last one leaves - by its time-out (a) or killed (b). They
 * end cleanly; no waiter, page or heap object is left.
 */
static bool file_exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

KTEST(a_shared_object_destroyed_under_its_futex_sleepers_frees_cleanly)
{
    struct mem_snapshot idle, before, after;
    mem_snapshot_now(&idle);
    const char *warm_argv[] = { "maptest", "futex-shm" };
    KCHECK_EQ(run(warm_argv, 2), 0);
    KCHECK(mem_settle(idle.threads, 10000, &before));
    size_t shm_before = shm_total_pages();
    uint32_t waiters_before = futex_waiters();

    const char *go = "/tmp/maptest-gone";
    const char *go_a = "/tmp/maptest-gone-a", *go_b = "/tmp/maptest-gone-b";
    vfs_unlink(go);
    vfs_unlink(go_a);
    vfs_unlink(go_b);
    const char *a_argv[] = { "maptest", "futex-gone-a", "maptest-gone", go };
    const char *b_argv[] = { "maptest", "futex-gone-b", "maptest-gone", go };
    struct process *a = start(a_argv, 4);
    struct process *b = start(b_argv, 4);
    KCHECK(a != NULL && b != NULL);

    /* Every sleeper asleep (2 in each), then the object goes. */
    uint64_t deadline = timer_deadline_ms(20000);
    while (futex_waiters() < waiters_before + 4 && timer_ticks() < deadline)
        thread_sleep_ms(2);
    uint32_t asleep = futex_waiters() - waiters_before;
    size_t shm_with = shm_total_pages();
    struct vfs_file *f = NULL;
    if (vfs_open(go, FILE_WRITE | FILE_CREATE, &f) == 0)
        vfs_close(f);
    while ((!file_exists(go_a) || !file_exists(go_b)) && timer_ticks() < deadline)
        thread_sleep_ms(2);
    bool unmapped = file_exists(go_a) && file_exists(go_b);
    /* No mapping and no handle left - only the sleepers' keys hold it. */
    uint32_t still_asleep = futex_waiters() - waiters_before;
    size_t shm_held = shm_total_pages();

    int b_code = -1, a_code = -1;
    if (b != NULL) {
        KCHECK_EQ(process_kill(b), 0);
        b_code = finish(b, 10000);
    }
    if (a != NULL)
        a_code = finish(a, 30000);          /* its sleepers time out */
    vfs_unlink(go);
    vfs_unlink(go_a);
    vfs_unlink(go_b);

    KCHECK_EQ(asleep, 4);
    KCHECK_EQ(shm_with, shm_before + 1);
    KCHECK(unmapped);
    KCHECK_EQ(still_asleep, 4);
    KCHECK_EQ(shm_held, shm_before + 1);    /* kept by the futex keys alone */
    KCHECK_EQ(b_code, EXIT_KILLED);
    KCHECK_EQ(a_code, 0);                   /* each sleeper: -ETIMEDOUT */
    KCHECK_EQ(futex_waiters(), waiters_before);
    KCHECK_EQ(shm_total_pages(), shm_before);
    /* The block cache is left out (leakcheck.h, 9.; K741): this test does
     * no disk work, but the log keeper writes earlier tests' reports to
     * the system disk meanwhile - 3 blocks came into the cache during it
     * when it ran after the other memory tests. */
    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
}

/* ------------------------------------------ the page cache, kernel side -- */

#define CACHE_FILE  "/tmp/page-cache-test"
#define CACHE_PAGES 64

static uint8_t cache_pattern(size_t i)
{
    return (uint8_t)(i * 13 + i / PAGE_SIZE);
}

static struct vfs_file *make_cache_file(void)
{
    struct vfs_file *f;
    if (vfs_open(CACHE_FILE, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return NULL;
    static uint8_t page[PAGE_SIZE];
    for (size_t n = 0; n < CACHE_PAGES; n++) {
        for (size_t i = 0; i < PAGE_SIZE; i++)
            page[i] = cache_pattern(n * PAGE_SIZE + i);
        if (vfs_write(f, page, PAGE_SIZE) != PAGE_SIZE) {
            vfs_close(f);
            return NULL;
        }
    }
    return f;
}

/* Read the whole file through `f`; true if every byte is right. */
static bool file_reads_right(struct vfs_file *f)
{
    static uint8_t page[PAGE_SIZE];
    for (size_t n = 0; n < CACHE_PAGES; n++) {
        if (vfs_pread(f, n * PAGE_SIZE, page, PAGE_SIZE) != PAGE_SIZE)
            return false;
        for (size_t i = 0; i < PAGE_SIZE; i++)
            if (page[i] != cache_pattern(n * PAGE_SIZE + i))
                return false;
    }
    return true;
}

/* One cache per file, whichever open finds it; reads fill it, writes
 * update it; and it goes away, with its pages, when the last user does. */
KTEST(the_page_cache_is_shared_by_every_open_of_a_file)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    size_t caches = page_cache_count();
    struct vfs_file *a = make_cache_file();
    KCHECK(a != NULL);
    struct vfs_file *b;
    KCHECK_EQ(vfs_open(CACHE_FILE, FILE_READ, &b), 0);
    struct page_cache *pc = NULL;
    KCHECK_EQ(page_cache_get(a, &pc), 0);
    struct page_cache *found = page_cache_find(b);
    bool same = found == pc;
    bool reads = file_reads_right(b);
    size_t resident = page_cache_resident(pc);
    /* A write through one open shows in a read through the other. */
    uint8_t byte = 0x5C, back = 0;
    vfs_seek(a, 3 * PAGE_SIZE + 7, SEEK_SET);
    long wrote = vfs_write(a, &byte, 1);
    vfs_pread(b, 3 * PAGE_SIZE + 7, &back, 1);
    if (found)
        page_cache_put(found);
    page_cache_put(pc);
    vfs_close(b);
    vfs_close(a);
    vfs_unlink(CACHE_FILE);
    KCHECK(same);
    KCHECK(reads);
    KCHECK_EQ(resident, CACHE_PAGES);
    KCHECK_EQ(wrote, 1);
    KCHECK_EQ(back, 0x5C);
    KCHECK_EQ(page_cache_count(), caches);
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
}

/*
 * page_cache_read at the edges (G1, from an outside review): offsets at
 * and past the end, near 2^64, sizes up to SIZE_MAX - never a wrap, never
 * a byte past the file, every byte right.
 */
KTEST(page_cache_reads_are_bounded_at_every_edge)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    const uint64_t size = (uint64_t)CACHE_PAGES * PAGE_SIZE;
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    struct page_cache *pc = NULL;
    KCHECK_EQ(page_cache_get(f, &pc), 0);
    uint8_t *buffer = kmalloc(size + 64);
    KCHECK(buffer != NULL);
    long at_end = page_cache_read(pc, size, buffer, 10);
    long past_end = page_cache_read(pc, size + 1, buffer, 10);
    long near_top = page_cache_read(pc, UINT64_MAX - 5, buffer, 100);
    long at_top = page_cache_read(pc, UINT64_MAX, buffer, SIZE_MAX);
    long nothing = page_cache_read(pc, 0, buffer, 0);
    memset(buffer, 0xEE, size + 64);
    long last = page_cache_read(pc, size - 1, buffer, SIZE_MAX);
    bool last_right = buffer[0] == cache_pattern(size - 1) && buffer[1] == 0xEE;
    memset(buffer, 0xEE, size + 64);
    long whole = page_cache_read(pc, 0, buffer, SIZE_MAX);
    bool whole_right = buffer[size] == 0xEE;
    for (uint64_t i = 0; i < size && whole_right; i++)
        whole_right = buffer[i] == cache_pattern(i);
    long middle = page_cache_read(pc, PAGE_SIZE - 3, buffer, 2 * PAGE_SIZE);
    bool middle_right = buffer[0] == cache_pattern(PAGE_SIZE - 3) &&
                        buffer[2 * PAGE_SIZE - 1] == cache_pattern(3 * PAGE_SIZE - 4);
    kfree(buffer);
    page_cache_put(pc);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK_EQ(at_end, 0);
    KCHECK_EQ(past_end, 0);
    KCHECK_EQ(near_top, 0);
    KCHECK_EQ(at_top, 0);
    KCHECK_EQ(nothing, 0);
    KCHECK_EQ(last, 1);
    KCHECK(last_right);
    KCHECK_EQ(whole, (long)size);
    KCHECK(whole_right);
    KCHECK_EQ(middle, (long)(2 * PAGE_SIZE));
    KCHECK(middle_right);
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
}

/*
 * Four threads open one file, find or make its cache, read a page at a
 * place of their own, check every byte, and let go - 300 times each, so
 * caches are made, found, kept idle and taken back while the others do
 * the same (the registry's lock and counters, G1). Everything comes back.
 */
struct cache_race {
    int bad;                    /* reads that were wrong (atomic)  */
    int errors;                 /* calls that failed (atomic)      */
};

static int cache_race_thread(void *argument)
{
    struct cache_race *race = argument;
    uint8_t *page = kmalloc(PAGE_SIZE);
    if (page == NULL) {
        __atomic_add_fetch(&race->errors, 1, __ATOMIC_RELAXED);
        return 0;
    }
    /* Each thread its own sequence of places in the file. */
    uint64_t seed = (uint64_t)(uintptr_t)thread_current() * 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 300; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        uint64_t offset = (seed >> 20) % ((uint64_t)CACHE_PAGES * PAGE_SIZE);
        struct vfs_file *f;
        if (vfs_open(CACHE_FILE, FILE_READ, &f) < 0) {
            __atomic_add_fetch(&race->errors, 1, __ATOMIC_RELAXED);
            continue;
        }
        struct page_cache *pc = (i & 1) ? page_cache_find(f) : NULL;
        if (pc == NULL && page_cache_get(f, &pc) < 0)
            pc = NULL;
        if (pc == NULL) {
            __atomic_add_fetch(&race->errors, 1, __ATOMIC_RELAXED);
        } else {
            long n = page_cache_read(pc, offset, page, PAGE_SIZE);
            long want = (long)((uint64_t)CACHE_PAGES * PAGE_SIZE - offset);
            if (want > (long)PAGE_SIZE)
                want = (long)PAGE_SIZE;
            bool right = n == want;
            for (long k = 0; k < n && right; k++)
                right = page[k] == cache_pattern(offset + (uint64_t)k);
            if (!right)
                __atomic_add_fetch(&race->bad, 1, __ATOMIC_RELAXED);
            page_cache_put(pc);
        }
        vfs_close(f);
    }
    kfree(page);
    return 0;
}

KTEST(page_caches_made_found_and_dropped_from_four_threads_stay_right)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    size_t caches = page_cache_count();
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    vfs_close(f);
    struct cache_race race = { 0, 0 };
    struct thread *threads[4];
    for (int i = 0; i < 4; i++)
        threads[i] = thread_create("cache race", cache_race_thread, &race);
    for (int i = 0; i < 4; i++) {
        KCHECK(threads[i] != NULL);
        if (threads[i] != NULL)
            thread_join(threads[i]);
    }
    page_cache_drop_idle(NULL, NULL, NULL);
    vfs_unlink(CACHE_FILE);
    KCHECK_EQ(race.bad, 0);
    KCHECK_EQ(race.errors, 0);
    KCHECK_EQ(page_cache_count(), caches);
    /* The block cache is left out (leakcheck.h, 9.; K741): the file is in
     * /tmp (RAM), but the log keeper writes earlier tests' reports to the
     * system disk meanwhile - 3 blocks came into the cache during it with
     * 4 CPUs, after the other memory tests. */
    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
}

/* When RAM runs short, clean cache pages are given back for programs'
 * pages - and the file reads right again afterwards. A file never keeps
 * more than its limit. */
KTEST(clean_cache_pages_are_evicted_under_pressure)
{
    struct mem_snapshot before, after;
    /* Programs' files are cached too (K90): start and end with the caches
     * empty, so the counts compare and only this file's pages are free
     * to be taken first. */
    mem_drop_caches();
    mem_snapshot_now(&before);
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    struct page_cache *pc = NULL;
    if (page_cache_get(f, &pc) < 0) {
        vfs_close(f);
        KCHECK(false);
    }
    bool filled = file_reads_right(f) && page_cache_resident(pc) == CACHE_PAGES;
    bool clean = page_cache_clean_pages() >= CACHE_PAGES;

    /* No RAM above the reserve: every page for a program must come from
     * the cache. */
    struct grab held = { PHYS_NULL, 0 };
    grab_until(&held, USER_MEMORY_RESERVE_PAGES);
    phys_addr_t taken[CACHE_PAGES / 2];
    size_t got = 0;
    for (; got < CACHE_PAGES / 2; got++) {
        taken[got] = user_page_alloc();
        if (taken[got] == PHYS_NULL)
            break;
    }
    size_t left = page_cache_resident(pc);
    for (size_t i = 0; i < got; i++)
        pmm_free_page(taken[i]);
    grab_release(&held);
    bool rereads = file_reads_right(f);

    /* The per-file limit. */
    mem_drop_caches();
    page_cache_set_file_limit_for_tests(8);
    bool limited_reads = file_reads_right(f);
    size_t limited = page_cache_resident(pc);
    page_cache_set_file_limit_for_tests(0);

    page_cache_put(pc);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK(filled);
    KCHECK(clean);
    KCHECK_EQ(got, CACHE_PAGES / 2);
    KCHECK(left <= CACHE_PAGES - CACHE_PAGES / 2);
    KCHECK(rereads);
    KCHECK(limited_reads);
    KCHECK(limited <= 8);
    mem_drop_caches();
    /* Apart from the block cache: RAM was taken away, so it gave its
     * clean blocks back and fills again meanwhile (mem_drop_caches). */
    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
}

/*
 * Audit MM-1: a copy-on-write fault holds the cache page it copies from
 * while it looks for a frame; when RAM is short it makes room in the same
 * cache. That must never evict the held page - it would free the record
 * and frame the fault then copies from (a use after free a program could
 * reach under memory pressure). Here the held page is the oldest one, the
 * first a plain eviction would take, and then the only one.
 */
KTEST(making_room_never_evicts_the_page_being_copied)
{
    mem_drop_caches();
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    struct page_cache *pc = NULL;
    if (page_cache_get(f, &pc) < 0) {
        vfs_close(f);
        vfs_unlink(CACHE_FILE);
        KCHECK(false);
    }
    /* The whole file cached, page 0 first in (the oldest). */
    bool filled = file_reads_right(f) && page_cache_resident(pc) == CACHE_PAGES;
    int with_others = page_cache_make_room_keeping_for_tests(f, 0);
    size_t after_one = page_cache_resident(pc);
    /* Only page 0 cached: nothing else may go, and it stays. */
    mem_drop_caches();
    static uint8_t page[PAGE_SIZE];
    bool one = vfs_pread(f, 0, page, PAGE_SIZE) == PAGE_SIZE && page_cache_resident(pc) == 1;
    int alone = page_cache_make_room_keeping_for_tests(f, 0);
    size_t after_alone = page_cache_resident(pc);
    bool still_right = file_reads_right(f);
    page_cache_put(pc);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    mem_drop_caches();
    KCHECK(filled);
    KCHECK_EQ(with_others, 0);          /* another page went ... */
    KCHECK_EQ(after_one, CACHE_PAGES - 1);
    KCHECK(one);
    KCHECK_EQ(alone, -ENOMEM);          /* ... but never the held one */
    KCHECK_EQ(after_alone, 1);
    KCHECK(still_right);
}

/*
 * Review of MM-1: pages clean in the cache but written through a shared
 * mapping (the page tables alone know) are still candidates for the
 * write-back: making room must write one and evict it, not give up with
 * -ENOMEM while the cache is full of them.
 */
KTEST(making_room_writes_back_pages_dirty_only_in_a_mapping)
{
    mem_drop_caches();
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    const char *go = "/tmp/maptest-shared-go";
    vfs_unlink(go);
    /* Made by the kernel (root); the program runs as an ordinary account. */
    KCHECK_EQ(vfs_chmod(CACHE_FILE, 0666), 0);
    const char *argv[] = { "maptest", "write-shared", CACHE_FILE, "64", go };
    struct process *p = start(argv, 5);
    uint64_t deadline = timer_deadline_ms(20000);
    int early = 0;
    while (p != NULL && !file_exists(go) && timer_ticks() < deadline &&
           process_wait(p, &early, false, timer_deadline_ms(5)) < 0)
        ;
    bool written = p != NULL && file_exists(go);
    if (!written && p != NULL)
        kprintf("maptest write-shared: no signal (exit code %d if it ended)\n", early);
    struct page_cache *pc = NULL;
    int got = page_cache_get(f, &pc);
    size_t before = got == 0 ? page_cache_resident(pc) : 0;
    int made = written ? page_cache_make_room_keeping_for_tests(f, 0) : -1;
    size_t after = got == 0 ? page_cache_resident(pc) : 0;
    if (got == 0)
        page_cache_put(pc);
    if (p != NULL) {
        process_kill(p);
        finish(p, 10000);
    }
    /* Every page holds the program's byte, the written-back one too. */
    bool kept = true;
    for (size_t n = 0; n < CACHE_PAGES && kept; n++) {
        uint8_t byte = 0;
        kept = vfs_pread(f, n * PAGE_SIZE, &byte, 1) == 1 && byte == 0x5A;
    }
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    vfs_unlink(go);
    mem_drop_caches();
    KCHECK(written);
    KCHECK_EQ(got, 0);
    KCHECK_EQ(before, CACHE_PAGES);
    KCHECK_EQ(made, 0);                 /* -ENOMEM before the fix */
    KCHECK_EQ(after, CACHE_PAGES - 1);
    KCHECK(kept);
}

/*
 * K825: a new cache is registered before its file's size is read (so no
 * write slips between). If that read fails, whoever found the cache in
 * that moment must get an error, not an empty file, and nobody may find
 * it afterwards. The hook stands for a second opener in that moment.
 */
static struct vfs_file *size_hook_file;
static struct page_cache *size_hook_found;

static int size_read_fails(void)
{
    size_hook_found = page_cache_find(size_hook_file);
    return -EIO;
}

KTEST(a_cache_whose_size_cannot_be_read_is_never_an_empty_file)
{
    mem_drop_caches();
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    mem_drop_caches();                  /* no cache of it yet */
    size_hook_file = f;
    size_hook_found = NULL;
    page_cache_set_size_hook_for_tests(size_read_fails);
    struct page_cache *pc = NULL;
    int got = page_cache_get(f, &pc);
    page_cache_set_size_hook_for_tests(NULL);
    bool found_in_window = size_hook_found != NULL;
    static uint8_t page[PAGE_SIZE];
    long read_broken = found_in_window ? page_cache_read(size_hook_found, 0, page, 16) : 1;
    struct page_cache *after = page_cache_find(f);
    if (after != NULL)
        page_cache_put(after);
    if (size_hook_found != NULL)
        page_cache_put(size_hook_found);
    /* Without the failure: a cache with the right size and bytes. */
    bool right = file_reads_right(f);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    mem_drop_caches();
    KCHECK_EQ(got, -EIO);
    KCHECK(found_in_window);
    KCHECK_EQ(read_broken, -EIO);       /* not 0 bytes: an empty file */
    KCHECK(after == NULL);              /* off the registry */
    KCHECK(right);
}

/*
 * K826: a private copy of a file page (copy-on-write) is wiped when it is
 * given back, as the cache's own pages are: a file on an encrypted volume
 * leaves no plain text in free memory.
 */
KTEST(a_private_copy_of_a_file_page_is_wiped_when_given_back)
{
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL) {
        vfs_close(f);
        vfs_unlink(CACHE_FILE);
        return;
    }
    struct memory_map_request rq = {
        .address = 0, .length = PAGE_SIZE, .protection = MEMORY_READ | MEMORY_WRITE,
        .flags = MEMORY_PRIVATE, .handle = -1, .offset = 0,
    };
    uintptr_t at = 0;
    int mapped = process_map(p, &rq, f, RIGHT_READ, &at);
    /* A write fault: the private copy, holding the file's bytes. */
    int copied = mapped == 0 ? process_handle_fault(p, at, true, false) : -1;
    phys_addr_t frame = PHYS_NULL;
    unsigned flags = 0;
    bool present = copied == 0 && vmm_query(p->space, at, &frame, &flags);
    bool is_copy = present && !(flags & VMM_SHARED);
    int unmapped = mapped == 0 ? process_unmap_range(p, at, PAGE_SIZE) : -1;
    /* The freed frame, read at once (another use would zero it too). */
    size_t file_bytes = 0;
    if (is_copy) {
        const uint8_t *bytes = phys_to_virt(frame);
        for (size_t i = 1; i < PAGE_SIZE; i++)          /* (byte 0 of the pattern is 0) */
            file_bytes += bytes[i] == cache_pattern(i);
    }
    process_kill(p);
    finish(p, 10000);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK_EQ(mapped, 0);
    KCHECK_EQ(copied, 0);
    KCHECK(is_copy);
    KCHECK_EQ(unmapped, 0);
    KCHECK(file_bytes < 64);            /* zero gives ~1 in 256 matches; unwiped 4095 */
}

/*
 * Audit MM-2: cutting a shared file mapping in two (a protection change
 * on part of it) must reach the page cache as one step. Its walkers -
 * truncation, eviction, reclaim - read a region's extent under the
 * cache's lock alone; if the region were shortened before the cut-off
 * piece joined the cache's list, a truncation in between would find a
 * mapped page no region covers and stop the kernel (its mapping count
 * never reaching zero). The hook truncates the file at exactly that point.
 */
static struct vfs_file *split_truncate_file;
static int split_truncated = 1;

static void truncate_during_split(struct page_cache *pc)
{
    (void)pc;
    split_truncated = vfs_truncate(split_truncate_file, 4 * PAGE_SIZE);
}

KTEST(cutting_a_shared_file_mapping_is_one_step_for_the_page_cache)
{
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    if (p == NULL) {
        vfs_close(f);
        vfs_unlink(CACHE_FILE);
        KCHECK(false);
    }
    /* All 64 pages shared and readable at one place, all touched. */
    struct memory_map_request rq = {
        .address = 0, .length = CACHE_PAGES * PAGE_SIZE, .protection = MEMORY_READ,
        .flags = MEMORY_SHARED, .handle = -1, .offset = 0,
    };
    uintptr_t at = 0;
    int mapped = process_map(p, &rq, f, RIGHT_READ, &at);
    int touched = 0;
    for (size_t i = 0; mapped == 0 && i < CACHE_PAGES && touched == 0; i++)
        touched = process_handle_fault(p, at + i * PAGE_SIZE, false, false);
    /* Cut it at page 16 (no access above), truncating the file to 4
     * pages in the middle of the cut. */
    split_truncate_file = f;
    split_truncated = 1;
    process_memory_set_split_hook_for_tests(truncate_during_split);
    int cut = mapped == 0 ? process_protect(p, at + 16 * PAGE_SIZE,
                                            (CACHE_PAGES - 16) * PAGE_SIZE, MEMORY_NONE)
                          : -1;
    process_memory_set_split_hook_for_tests(NULL);
    /* Every page past the new end left every mapping. */
    uint64_t frame = 0;
    bool gone = !page_cache_frame_for_tests(f, 40, &frame);
    int unmapped = mapped == 0 ? process_unmap_range(p, at, CACHE_PAGES * PAGE_SIZE) : -1;
    process_kill(p);
    int code = finish(p, 10000);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK_EQ(mapped, 0);
    KCHECK_EQ(touched, 0);
    KCHECK_EQ(cut, 0);
    KCHECK_EQ(split_truncated, 0);
    KCHECK(gone);
    KCHECK_EQ(unmapped, 0);
    KCHECK_EQ(code, EXIT_KILLED);
}

/*
 * Audit MM-6: bytes a shared mapping stored past the end of a file, in
 * its last page, are not file content. When the file grows - a write
 * past the end, or a truncate upwards - they must read as zeros, as on
 * the disk, not become part of the file. The stray bytes are put in the
 * cache page directly here, as a program's store through a mapping would.
 */
static bool tail_reads_zero(struct vfs_file *f, uint64_t from, uint64_t to)
{
    static uint8_t buffer[PAGE_SIZE];
    if (vfs_pread(f, from, buffer, to - from) != (long)(to - from))
        return false;
    for (uint64_t i = 0; i < to - from; i++)
        if (buffer[i] != 0)
            return false;
    return true;
}

static bool scribble_past_end(struct vfs_file *f, uint64_t from)
{
    uint64_t frame = 0;
    if (!page_cache_frame_for_tests(f, 0, &frame))
        return false;
    memset((uint8_t *)phys_to_virt(frame) + from, 0x5A, PAGE_SIZE - from);
    return true;
}

KTEST(a_growing_file_never_takes_bytes_stored_past_its_end)
{
    struct vfs_file *f = NULL;
    KCHECK_EQ(vfs_open(CACHE_FILE, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f), 0);
    if (f == NULL)
        return;
    struct page_cache *pc = NULL;
    bool cached = page_cache_get(f, &pc) == 0;
    static const char head[100] = "the first hundred bytes";
    static uint8_t page[PAGE_SIZE];
    bool written = vfs_pwrite(f, 0, head, sizeof head) == (long)sizeof head &&
                   vfs_pread(f, 0, page, sizeof head) == (long)sizeof head;
    /* Grown by a write further on. */
    bool scribbled = scribble_past_end(f, 100);
    bool wrote_on = vfs_pwrite(f, 3000, "x", 1) == 1;
    bool by_write = tail_reads_zero(f, 100, 3000);
    /* Shrunk back, scribbled again, grown by a truncate. */
    bool shrunk = vfs_truncate(f, 100) == 0;
    bool scribbled2 = scribble_past_end(f, 100);
    bool grown = vfs_truncate(f, 2 * PAGE_SIZE) == 0;
    bool by_truncate = tail_reads_zero(f, 100, PAGE_SIZE);
    bool head_kept = vfs_pread(f, 0, page, sizeof head) == (long)sizeof head &&
                     memcmp(page, head, sizeof head) == 0;
    if (cached)
        page_cache_put(pc);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK(cached);
    KCHECK(written);
    KCHECK(scribbled);
    KCHECK(wrote_on);
    KCHECK(by_write);
    KCHECK(shrunk);
    KCHECK(scribbled2);
    KCHECK(grown);
    KCHECK(by_truncate);
    KCHECK(head_kept);
}

/* A cache in use that grows between two measurements - a live program
 * bringing in a page of its file, as accountk did in the fuzz test with
 * 4 processors - is memory in use, not lost (mm/leakcheck.h, 6.); a heap
 * block really kept between them still shows. */
KTEST(cache_pages_in_use_are_not_counted_as_lost)
{
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    struct page_cache *pc = NULL;
    if (page_cache_get(f, &pc) < 0) {
        vfs_close(f);
        vfs_unlink(CACHE_FILE);
        KCHECK(false);
    }
    /* One page of the file in its (new) cache, the rest not yet. */
    static uint8_t page[PAGE_SIZE];
    bool first = vfs_pread(f, 0, page, PAGE_SIZE) == PAGE_SIZE;
    struct mem_snapshot before, grown, kept;
    mem_snapshot_now(&before);
    size_t resident_before = page_cache_resident(pc);
    bool reads = file_reads_right(f);          /* brings in the rest */
    bool settled = mem_settle_like(&before, 10000, &grown);
    size_t resident_after = page_cache_resident(pc);
    void *block = kmalloc(32);                 /* a block "lost" for a moment */
    mem_settle_like(&grown, 200, &kept);       /* never equal: 200 ms */
    kfree(block);
    page_cache_put(pc);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK(settled);
    KCHECK(first);
    KCHECK(reads);
    KCHECK(block != NULL);
    KCHECK_EQ(resident_before, 1);
    KCHECK_EQ(resident_after, CACHE_PAGES);
    KCHECK_EQ(grown.heap_allocations, before.heap_allocations);
    KCHECK_EQ(grown.comparable_pages, before.comparable_pages);
    KCHECK_EQ(kept.heap_allocations, grown.heap_allocations + 1);
}

/*
 * K837: a shared memory object takes no RAM when made, only the machine's
 * promise of its pages; a page arrives, zeroed, when first touched, the
 * same frame for every caller; going gives back pages and promise.
 */
KTEST(shared_memory_takes_its_pages_on_first_touch)
{
    const size_t pages = 1024;                  /* 4 MiB */
    uint64_t free_before = pmm_free_pages_now();
    uint64_t promised_before = user_memory_promised_pages();
    size_t resident_before = shm_resident_pages();
    int err = 0;
    struct shm *shm = shm_create(pages * PAGE_SIZE, &err);
    KCHECK(shm != NULL);
    if (shm == NULL)
        return;
    uint64_t free_made = pmm_free_pages_now();
    uint64_t promised_made = user_memory_promised_pages();
    size_t resident_made = shm_resident_pages();
    bool none_yet = shm_page_if_present(shm, 700) == PHYS_NULL;
    /* The first touch of page 700 takes it; dirty it, and the second
     * caller sees the same frame. */
    phys_addr_t first = shm_page(shm, 700);
    bool zeroed = true;
    if (first != PHYS_NULL) {
        const uint8_t *bytes = phys_to_virt(first);
        for (size_t i = 0; i < PAGE_SIZE && zeroed; i++)
            zeroed = bytes[i] == 0;
        ((uint8_t *)phys_to_virt(first))[9] = 0x5A;
    }
    phys_addr_t again = shm_page(shm, 700);
    size_t resident_touched = shm_resident_pages();
    uint64_t promised_touched = user_memory_promised_pages();
    kobject_put(&shm->object);
    /* (Other kernel work may move the free count by a little.) */
    KCHECK(free_before - free_made < 64);       /* not 1024 pages */
    KCHECK_EQ(promised_made, promised_before + pages);
    KCHECK_EQ(resident_made, resident_before);
    KCHECK(none_yet);
    KCHECK(first != PHYS_NULL);
    KCHECK(zeroed);
    KCHECK_EQ(again, first);
    KCHECK_EQ(resident_touched, resident_before + 1);
    KCHECK_EQ(promised_touched, promised_before + pages - 1);
    KCHECK_EQ(shm_resident_pages(), resident_before);
    KCHECK_EQ(user_memory_promised_pages(), promised_before);
}

/*
 * K830: reclaim takes a program's mapped file pages back with one TLB
 * flush per batch, not one per page - and the program then reads them
 * again, right.
 */
KTEST(reclaim_flushes_mapped_pages_in_batches)
{
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL) {
        vfs_close(f);
        vfs_unlink(CACHE_FILE);
        return;
    }
    struct memory_map_request rq = {
        .address = 0, .length = CACHE_PAGES * PAGE_SIZE, .protection = MEMORY_READ,
        .flags = MEMORY_SHARED, .handle = -1, .offset = 0,
    };
    uintptr_t at = 0;
    int mapped = process_map(p, &rq, f, RIGHT_READ, &at);
    int touched = 0;
    for (size_t i = 0; mapped == 0 && i < CACHE_PAGES && touched == 0; i++)
        touched = process_handle_fault(p, at + i * PAGE_SIZE, false, false);
    struct tlb_cause_counts before[TLB_CAUSES], after[TLB_CAUSES];
    uint64_t lazy;
    tlb_stats_total(before, &lazy);
    page_cache_reclaim(SIZE_MAX);
    tlb_stats_total(after, &lazy);
    uint64_t flushes = after[TLB_CAUSE_USER_UNMAP].changes - before[TLB_CAUSE_USER_UNMAP].changes;
    uint64_t frame = 0;
    size_t left = 0;
    for (uint64_t i = 0; i < CACHE_PAGES; i++)
        left += page_cache_frame_for_tests(f, i, &frame);
    /* Read again: page 5 comes back from the file. */
    int again = mapped == 0 ? process_handle_fault(p, at + 5 * PAGE_SIZE, false, false) : -1;
    phys_addr_t pa = PHYS_NULL;
    bool right = again == 0 && vmm_query(p->space, at + 5 * PAGE_SIZE, &pa, NULL);
    if (right) {
        const uint8_t *bytes = phys_to_virt(pa);
        for (size_t i = 0; i < PAGE_SIZE && right; i++)
            right = bytes[i] == cache_pattern(5 * PAGE_SIZE + i);
    }
    process_kill(p);
    finish(p, 10000);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK_EQ(mapped, 0);
    KCHECK_EQ(touched, 0);
    KCHECK_EQ(left, 0);
    /* Our 64 pages are one batch; other programs' mapped pages a few more.
     * One flush per page would be 64 or more. */
    KCHECK(flushes < 16);
    KCHECK(right);
}

/*
 * K831: the faults of one program run side by side - a fault waits for
 * no other fault. Here this thread holds the memory lock as a fault does
 * (to read), and another thread's fault must still finish meanwhile.
 */
static struct process *side_process;
static uintptr_t side_address;
static volatile int side_result = 1;

static int fault_beside(void *argument)
{
    (void)argument;
    int err = process_handle_fault(side_process, side_address, true, false);
    /* The paths that only look (review of K831) read the lock too. */
    if (err == 0)
        err = process_check_range(side_process, side_address, PAGE_SIZE);
    void *key_object = NULL;
    uint64_t key_offset = 0;
    if (err == 0 && process_futex_key(side_process, side_address, &key_object,
                                      &key_offset) != FUTEX_KEY_PRIVATE)
        err = -EINVAL;
    struct process_file_mapping none[1];
    if (err == 0 && process_file_mappings(side_process, 0, none, 1) != 0)
        err = -EINVAL;
    __atomic_store_n(&side_result, err, __ATOMIC_SEQ_CST);
    return 0;
}

KTEST(faults_of_one_program_run_side_by_side)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    struct memory_map_request rq = {
        .address = 0, .length = 4 * PAGE_SIZE, .protection = MEMORY_READ | MEMORY_WRITE,
        .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS, .handle = -1,
    };
    uintptr_t at = 0;
    int mapped = process_map(p, &rq, NULL, 0, &at);
    side_process = p;
    side_address = at + PAGE_SIZE;
    side_result = 1;
    bool done_meanwhile = false;
    struct thread *t = NULL;
    if (mapped == 0) {
        rwsem_read_lock(&p->memory_lock);           /* "a fault in progress" */
        t = thread_create("fault beside", fault_beside, NULL);
        uint64_t give_up = timer_uptime_ms() + 2000;
        while (t != NULL && __atomic_load_n(&side_result, __ATOMIC_SEQ_CST) == 1 &&
               timer_uptime_ms() < give_up)
            thread_sleep_ms(1);
        done_meanwhile = __atomic_load_n(&side_result, __ATOMIC_SEQ_CST) != 1;
        rwsem_read_unlock(&p->memory_lock);
        if (t != NULL)
            thread_join(t);
    }
    bool present = mapped == 0 && vmm_query(p->space, at + PAGE_SIZE, NULL, NULL);
    process_kill(p);
    finish(p, 10000);
    KCHECK_EQ(mapped, 0);
    KCHECK(t != NULL);
    KCHECK(done_meanwhile);
    KCHECK_EQ(side_result, 0);
    KCHECK(present);
}

/*
 * K831: a fault that must read a file page from the disk lets go of the
 * memory lock for the read, so another thread can change the program's
 * memory meanwhile - here it unmaps the very mapping - and the fault then
 * looks again and gives the honest answer (no mapping: -EFAULT), without
 * touching the region that went.
 */
static uintptr_t read_hook_address;
static struct process *read_hook_process;
static volatile int read_hook_calls, read_hook_unmapped = 1;
static volatile bool read_hook_unmaps;

static void unmap_during_read(struct process *p)
{
    /* Only the test's program: the hook is the kernel's, and on several
     * CPUs other programs read their own pages back meanwhile (the cache
     * was just emptied) - counted, they made 2 of 1 (K937). */
    if (p != read_hook_process)
        return;
    if (__atomic_add_fetch(&read_hook_calls, 1, __ATOMIC_SEQ_CST) == 1 && read_hook_unmaps)
        read_hook_unmapped = process_unmap(p, read_hook_address);
}

KTEST(a_fault_lets_go_of_the_memory_lock_while_it_reads_the_file)
{
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL) {
        vfs_close(f);
        vfs_unlink(CACHE_FILE);
        return;
    }
    /* The program held still: the reclaim below takes its own code pages
     * too, and on several CPUs its thread read them back during the
     * checks - unlocked reads of its own, 2 of 1 (K937). Suspended, it
     * stops before its next instruction (given a moment to get there). */
    bool held = process_set_suspended(p, true) == 0;
    thread_sleep_ms(50);
    struct memory_map_request rq = {
        .address = 0, .length = CACHE_PAGES * PAGE_SIZE, .protection = MEMORY_READ,
        .flags = MEMORY_SHARED, .handle = -1, .offset = 0,
    };
    uintptr_t at = 0;
    int mapped = process_map(p, &rq, f, RIGHT_READ, &at);
    page_cache_reclaim(SIZE_MAX);               /* the pages must come from disk */
    uint64_t frame = 0;
    bool cached_before = page_cache_frame_for_tests(f, 3, &frame);
    read_hook_address = at;
    read_hook_process = p;
    process_memory_set_unlocked_read_hook_for_tests(unmap_during_read);
    /* First an ordinary read: one unlocked read, one look again, the
     * file's bytes mapped. */
    read_hook_calls = 0;
    read_hook_unmaps = false;
    int plain = mapped == 0 ? process_handle_fault(p, at + 5 * PAGE_SIZE, false, false) : -1;
    int plain_calls = read_hook_calls;
    phys_addr_t pa = PHYS_NULL;
    bool right = plain == 0 && vmm_query(p->space, at + 5 * PAGE_SIZE, &pa, NULL);
    for (size_t i = 0; right && i < PAGE_SIZE; i++)
        right = ((const uint8_t *)phys_to_virt(pa))[i] == cache_pattern(5 * PAGE_SIZE + i);
    /* Then the mapping goes during the read. */
    read_hook_calls = 0;
    read_hook_unmapped = 1;
    read_hook_unmaps = true;
    int fault = mapped == 0 ? process_handle_fault(p, at + 3 * PAGE_SIZE, false, false) : 0;
    process_memory_set_unlocked_read_hook_for_tests(NULL);
    bool present = mapped == 0 && vmm_query(p->space, at + 3 * PAGE_SIZE, NULL, NULL);
    if (held)
        (void)process_set_suspended(p, false);
    process_kill(p);
    finish(p, 10000);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK_EQ(mapped, 0);
    KCHECK(held);
    KCHECK(!cached_before);
    KCHECK_EQ(plain, 0);
    KCHECK_EQ(plain_calls, 1);
    KCHECK(right);
    KCHECK_EQ(read_hook_calls, 1);
    KCHECK_EQ(read_hook_unmapped, 0);
    KCHECK_EQ(fault, -EFAULT);
    KCHECK(!present);
}

/*
 * Review of K826/K831: a page read that fails half way wipes what it read
 * before the frame goes back (file bytes, perhaps plain text), and the
 * fault gives the error after ONE read - not again under the lock.
 */
static volatile int failed_reads;
static volatile uint64_t failed_frame;
static struct thread *failing_thread;

/* Fails the reads of THIS test's thread only: another program reading
 * meanwhile must not see an error. */
static long fail_after_reading(void *frame_bytes, long read)
{
    if (thread_current() != failing_thread)
        return read;
    __atomic_add_fetch(&failed_reads, 1, __ATOMIC_SEQ_CST);
    failed_frame = virt_to_phys(frame_bytes);
    return read > 0 ? -EIO : read;              /* the bytes stay in the frame */
}

KTEST(a_failed_page_read_is_wiped_and_not_read_again)
{
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL) {
        vfs_close(f);
        vfs_unlink(CACHE_FILE);
        return;
    }
    struct memory_map_request rq = {
        .address = 0, .length = CACHE_PAGES * PAGE_SIZE, .protection = MEMORY_READ,
        .flags = MEMORY_SHARED, .handle = -1, .offset = 0,
    };
    uintptr_t at = 0;
    int mapped = process_map(p, &rq, f, RIGHT_READ, &at);
    page_cache_reclaim(SIZE_MAX);
    failed_reads = 0;
    failed_frame = 0;
    failing_thread = thread_current();
    page_cache_set_read_hook_for_tests(fail_after_reading);
    /* The file's last page: read on its own, straight into its frame (a
     * window would be read through a buffer, K832). */
    int fault = mapped == 0 ? process_handle_fault(p, at + (CACHE_PAGES - 1) * PAGE_SIZE,
                                                   false, false) : 0;
    page_cache_set_read_hook_for_tests(NULL);
    /* The frame is free now; nothing of the file may be left in it. */
    bool wiped = failed_frame != 0;
    for (size_t i = 0; wiped && i < PAGE_SIZE; i++)
        wiped = ((const uint8_t *)phys_to_virt(failed_frame))[i] == 0;
    process_kill(p);
    finish(p, 10000);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK_EQ(mapped, 0);
    KCHECK_EQ(fault, -EIO);
    KCHECK_EQ(failed_reads, 1);
    KCHECK(wiped);
}

/*
 * K832: walking through a mapped file that is not cached reads it in
 * growing windows - a handful of file system reads, not one per page -
 * and every byte comes out right.
 */
static volatile int counted_reads;
static struct thread *counting_thread;

/* Counts the reads THIS test's thread makes (its faults fill the cache in
 * this thread; other programs may read other files meanwhile). */
static long count_reads(void *bytes, long read)
{
    (void)bytes;
    if (thread_current() == counting_thread)
        __atomic_add_fetch(&counted_reads, 1, __ATOMIC_SEQ_CST);
    return read;
}

/* Map the cache file read-only, shared, anywhere; its address or 0. */
static uintptr_t map_cache_file(struct process *p, struct vfs_file *f)
{
    struct memory_map_request rq = {
        .address = 0, .length = CACHE_PAGES * PAGE_SIZE, .protection = MEMORY_READ,
        .flags = MEMORY_SHARED, .handle = -1, .offset = 0,
    };
    uintptr_t at = 0;
    return process_map(p, &rq, f, RIGHT_READ, &at) == 0 ? at : 0;
}

/* Every page of the mapping at `at` mapped, holding the file's bytes? */
static bool mapping_reads_right(struct process *p, uintptr_t at)
{
    for (size_t n = 0; n < CACHE_PAGES; n++) {
        phys_addr_t pa = PHYS_NULL;
        if (!vmm_query(p->space, at + n * PAGE_SIZE, &pa, NULL))
            return false;
        const uint8_t *bytes = phys_to_virt(pa);
        for (size_t i = 0; i < PAGE_SIZE; i++)
            if (bytes[i] != cache_pattern(n * PAGE_SIZE + i))
                return false;
    }
    return true;
}

#define AHEAD_FILE "/disk/ktahead.tmp"

/* The cache file's bytes in a file on the test disk, written, synced and
 * opened again read-only (its cache then reads from the disk); NULL if
 * there is no writable test disk. */
static struct vfs_file *make_disk_file(void)
{
    struct fs_info info;
    if (vfs_mounted_at("/disk") == NULL || vfs_statfs("/disk", &info) < 0 || info.read_only)
        return NULL;
    struct vfs_file *f;
    if (vfs_open(AHEAD_FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return NULL;
    static uint8_t page[PAGE_SIZE];
    bool written = true;
    for (size_t n = 0; n < CACHE_PAGES && written; n++) {
        for (size_t i = 0; i < PAGE_SIZE; i++)
            page[i] = cache_pattern(n * PAGE_SIZE + i);
        written = vfs_write(f, page, PAGE_SIZE) == PAGE_SIZE;
    }
    written = written && vfs_file_sync(f) == 0;
    vfs_close(f);
    if (!written || vfs_open(AHEAD_FILE, FILE_READ, &f) < 0) {
        vfs_unlink(AHEAD_FILE);
        return NULL;
    }
    return f;
}

KTEST(faults_read_a_mapped_file_ahead_in_growing_windows)
{
    if (vfs_mounted_at("/disk") == NULL)
        return;                         /* no test disk on this machine */
    struct vfs_file *f = make_disk_file();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL) {
        vfs_close(f);
        vfs_unlink(AHEAD_FILE);
        return;
    }
    uintptr_t at = map_cache_file(p, f);
    page_cache_reclaim(SIZE_MAX);               /* nothing of it cached */
    counted_reads = 0;
    counting_thread = thread_current();
    page_cache_set_read_hook_for_tests(count_reads);
    int failed = 0;
    for (size_t n = 0; at != 0 && n < CACHE_PAGES && failed == 0; n++)
        failed = process_handle_fault(p, at + n * PAGE_SIZE, false, false);
    page_cache_set_read_hook_for_tests(NULL);
    bool right = at != 0 && mapping_reads_right(p, at);
    process_kill(p);
    finish(p, 10000);
    vfs_close(f);
    vfs_unlink(AHEAD_FILE);
    KCHECK(at != 0);
    KCHECK_EQ(failed, 0);
    KCHECK(right);
    /* Windows of 4, 8, 16, 32 and the last 4 pages: 5 reads (one per
     * page would be 64). */
    KCHECK(counted_reads <= 6);
}

/*
 * K832: one fault maps the cached pages around it - its block of 16,
 * aligned in the address space - and nothing outside that block.
 */
KTEST(a_fault_maps_the_cached_pages_around_it)
{
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL) {
        vfs_close(f);
        vfs_unlink(CACHE_FILE);
        return;
    }
    /* A first mapping, wholly touched, keeps every page cached. */
    uintptr_t first = map_cache_file(p, f);
    int failed = 0;
    for (size_t n = 0; first != 0 && n < CACHE_PAGES && failed == 0; n++)
        failed = process_handle_fault(p, first + n * PAGE_SIZE, false, false);
    uintptr_t second = map_cache_file(p, f);
    int fault = second != 0 ? process_handle_fault(p, second + 20 * PAGE_SIZE, false, false)
                            : -1;
    /* The block is aligned in the ADDRESS space: where page 20 falls. */
    uintptr_t block = ALIGN_DOWN(second + 20 * PAGE_SIZE, 16 * PAGE_SIZE);
    size_t block_first = (block - second) / PAGE_SIZE;
    size_t mapped_in_block = 0;
    bool outside = false;
    for (size_t n = 0; second != 0 && n < CACHE_PAGES; n++) {
        bool present = vmm_query(p->space, second + n * PAGE_SIZE, NULL, NULL);
        if (n >= block_first && n < block_first + 16)
            mapped_in_block += present;
        else
            outside = outside || present;
    }
    process_kill(p);
    finish(p, 10000);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK(first != 0 && second != 0);
    KCHECK_EQ(failed, 0);
    KCHECK_EQ(fault, 0);
    KCHECK_EQ(mapped_in_block, 16);
    KCHECK(!outside);
}

/*
 * K832: a file on a RAM file system is read page by page - its "read" is
 * a copy from memory, and a window would only add a second one.
 */
KTEST(a_ram_file_is_not_read_ahead)
{
    struct vfs_file *f = make_cache_file();
    KCHECK(f != NULL);
    if (f == NULL)
        return;
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL) {
        vfs_close(f);
        vfs_unlink(CACHE_FILE);
        return;
    }
    uintptr_t at = map_cache_file(p, f);
    page_cache_reclaim(SIZE_MAX);
    counted_reads = 0;
    counting_thread = thread_current();
    page_cache_set_read_hook_for_tests(count_reads);
    int failed = 0;
    for (size_t n = 0; at != 0 && n < CACHE_PAGES && failed == 0; n++)
        failed = process_handle_fault(p, at + n * PAGE_SIZE, false, false);
    page_cache_set_read_hook_for_tests(NULL);
    bool right = at != 0 && mapping_reads_right(p, at);
    process_kill(p);
    finish(p, 10000);
    vfs_close(f);
    vfs_unlink(CACHE_FILE);
    KCHECK(at != 0);
    KCHECK_EQ(failed, 0);
    KCHECK(right);
    KCHECK_EQ(counted_reads, CACHE_PAGES);
}

/*
 * K865: a futex key in a program that never mapped shared memory needs no
 * look at its regions and no memory lock - an mmap or munmap in progress
 * (the lock written) doesn't stall the program's futex calls. Once a
 * shared mapping is added the key looks again (and finds it shared).
 */
static struct process *key_process;
static uintptr_t key_address;
static volatile int key_kind = -1;

static int key_beside(void *argument)
{
    (void)argument;
    void *object = NULL;
    uint64_t offset = 0;
    enum futex_key_kind kind = process_futex_key(key_process, key_address, &object, &offset);
    process_futex_key_put(kind, object);
    __atomic_store_n(&key_kind, (int)kind, __ATOMIC_SEQ_CST);
    return 0;
}

/* The key of `address` found by another thread while this one holds the
 * memory lock written for up to 1 s: its kind, or -1 if it had to wait. */
static int key_while_written(struct process *p, uintptr_t address, int *after)
{
    key_process = p;
    key_address = address;
    key_kind = -1;
    rwsem_write_lock(&p->memory_lock);          /* "an mmap in progress" */
    struct thread *t = thread_create("futex key beside", key_beside, NULL);
    uint64_t give_up = timer_uptime_ms() + 1000;
    while (t != NULL && __atomic_load_n(&key_kind, __ATOMIC_SEQ_CST) == -1 &&
           timer_uptime_ms() < give_up)
        thread_sleep_ms(1);
    int during = __atomic_load_n(&key_kind, __ATOMIC_SEQ_CST);
    rwsem_write_unlock(&p->memory_lock);
    if (t != NULL)
        thread_join(t);
    *after = key_kind;
    return during;
}

KTEST(a_futex_key_in_private_only_memory_takes_no_memory_lock)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    struct memory_map_request rq = {
        .address = 0, .length = PAGE_SIZE, .protection = MEMORY_READ | MEMORY_WRITE,
        .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS, .handle = -1,
    };
    uintptr_t priv = 0, shared = 0;
    int mapped = process_map(p, &rq, NULL, 0, &priv);
    bool none_shared = !__atomic_load_n(&p->had_shared_memory, __ATOMIC_ACQUIRE);
    int after = -2, during = -2, shared_during = -2, shared_after = -2;
    if (mapped == 0)
        during = key_while_written(p, priv, &after);
    struct memory_map_request srq = {
        .address = 0, .length = PAGE_SIZE, .protection = MEMORY_READ | MEMORY_WRITE,
        .flags = MEMORY_SHARED, .handle = -1, .offset = 0,
    };
    int mapped_shared = process_map(p, &srq, NULL, 0, &shared);
    bool flagged = __atomic_load_n(&p->had_shared_memory, __ATOMIC_ACQUIRE);
    if (mapped_shared == 0)
        shared_during = key_while_written(p, shared, &shared_after);
    process_kill(p);
    finish(p, 10000);
    KCHECK_EQ(mapped, 0);
    KCHECK(none_shared);                        /* the program maps none itself */
    KCHECK_EQ(during, FUTEX_KEY_PRIVATE);       /* found while the lock was held */
    KCHECK_EQ(after, FUTEX_KEY_PRIVATE);
    KCHECK_EQ(mapped_shared, 0);
    KCHECK(flagged);
    KCHECK_EQ(shared_during, -1);               /* now it looks: waits for the lock */
    KCHECK_EQ(shared_after, FUTEX_KEY_SHM);
}
