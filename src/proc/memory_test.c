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
#include "mm/leakcheck.h"
#include "mm/kheap.h"
#include "fs/vfs.h"
#include "sync/futex.h"
#include "proc/shm.h"
#include "abi/memory.h"
#include "abi/file.h"
#include "drivers/timer.h"
#include "sched/thread.h"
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
    uint64_t takeable = free_pages() + page_cache_clean_pages();
    KCHECK(takeable > USER_MEMORY_RESERVE_PAGES + promised_before + 64);
    /* More than half of what can still be promised: one fits, two don't. */
    struct commit_race race = {
        .pages = (takeable - USER_MEMORY_RESERVE_PAGES - promised_before) / 2 + 16,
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
    KCHECK_EQ(big_code, EXIT_KILLED);   /* the biggest was ended */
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
