/*
 * on_touch_test.c - memory promised on touch (MEMORY_ON_TOUCH, K586;
 * proc/process_memory.c "PROMISED ON TOUCH", abi/memory.h).
 *
 * A thread stack of Rust's std is 2 MiB, of which a thread touches a few
 * pages; promising all of it at the mmap held a Rust program to about 80
 * threads on the 256 MiB test machine. These tests check the kind of
 * mapping that fixes it from the kernel's side, where the counts can be
 * seen: only touched pages are promised, each exactly once (four threads
 * touching the same pages at once), giving pages back returns exactly
 * their promises, a promise refused at a touch fails that fault alone
 * (the program's resource group, the machine), and a program whose touch
 * is refused is ended with EXIT_OUT_OF_MEMORY whether it touched the page
 * itself or the kernel did for a system call, leaving nothing behind.
 * Many Rust threads and a stack's guard page: src/proc/rust_test.c.
 *
 * Every name has "memory_on_touch" in it (`make test-one KTEST=memory`).
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "mm/user_memory.h"
#include "mm/page_cache.h"
#include "mm/pmm.h"
#include "mm/leakcheck.h"
#include "sched/rgroup.h"
#include "sched/thread.h"
#include "abi/memory.h"
#include "drivers/timer.h"
#include "fs/vfs.h"
#include "lib/errno.h"

/* A test area far above anything `spin` maps (first fit from its base). */
#define AREA        (USER_MAP_END - (1ull << 36))
#define AREA_PAGES  512                 /* 2 MiB: one Rust thread stack */

/* `spin sleep`, settled (its region count stays put), as the region tests
 * use it: a real process whose memory the test changes from the kernel. */
static struct process *sleeper(struct rgroup *group)
{
    const char *argv[] = { "spin", "sleep" };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    if (process_spawn_grouped("spin", argv, 2, NULL, "/", 0, &user, NULL, NULL, group, &p) < 0)
        return NULL;
    size_t last = SIZE_MAX;
    for (int same = 0, tries = 0; same < 3 && tries < 100; tries++) {
        thread_sleep_ms(20);
        size_t now = __atomic_load_n(&p->committed_pages, __ATOMIC_RELAXED);
        same = now == last ? same + 1 : 0;
        last = now;
    }
    return p;
}

static void end_sleeper(struct process *p)
{
    int code;
    process_kill(p);
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
}

static int map_on_touch(struct process *p, uintptr_t address, size_t pages, uint32_t prot)
{
    struct memory_map_request rq = {
        .address = address, .length = pages * PAGE_SIZE, .protection = prot,
        .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_FIXED_NOREPLACE | MEMORY_ON_TOUCH,
        .handle = -1,
    };
    uintptr_t at = 0;
    int err = process_map(p, &rq, NULL, 0, &at);
    return err == 0 && at != address ? -EINVAL : err;
}

static size_t committed(struct process *p)
{
    return __atomic_load_n(&p->committed_pages, __ATOMIC_RELAXED);
}

static size_t private_pages(struct process *p)
{
    return __atomic_load_n(&p->private_pages, __ATOMIC_RELAXED);
}

static uint64_t machine_committed(void)
{
    struct user_memory_stats s;
    user_memory_get_stats(&s);
    return s.committed;
}

/*
 * Only what is touched is promised; a page touched again, read or
 * written, is not promised twice; MEMORY_NONE pages (the guard) refuse the
 * touch and promise nothing; DONT_NEED and the unmap give back exactly
 * the touched pages' promises - and a mapping without the flag still
 * promises everything at once.
 */
KTEST(memory_on_touch_promises_only_the_pages_touched)
{
    struct process *p = sleeper(NULL);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    size_t c0 = committed(p), r0 = private_pages(p);
    uint64_t m0 = machine_committed();

    KCHECK_EQ(map_on_touch(p, AREA, AREA_PAGES, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(committed(p), c0);                     /* nothing promised yet */
    KCHECK_EQ(p->touch_committed_pages, 0);
    /* The guard page below the stack, as musl makes it. */
    KCHECK_EQ(process_protect(p, AREA, PAGE_SIZE, MEMORY_NONE), 0);
    KCHECK_EQ(process_handle_fault(p, AREA + 12, true, false), -EACCES);
    KCHECK_EQ(committed(p), c0);

    /* The top of the stack and a page deep in it. */
    uintptr_t top = AREA + (AREA_PAGES - 1) * PAGE_SIZE;
    uintptr_t deep = AREA + 3 * PAGE_SIZE;
    KCHECK_EQ(process_handle_fault(p, top + 100, true, false), 0);
    KCHECK_EQ(process_handle_fault(p, top + 4000, false, false), 0);  /* present: nothing */
    KCHECK_EQ(process_handle_fault(p, top - PAGE_SIZE, false, false), 0);  /* a read */
    KCHECK_EQ(process_handle_fault(p, deep, true, false), 0);
    KCHECK_EQ(committed(p), c0 + 3);
    KCHECK_EQ(private_pages(p), r0 + 3);
    KCHECK_EQ(p->touch_committed_pages, 3);
    KCHECK_EQ(machine_committed(), m0 + 3);

    /* Given back (the page stays mapped, its next touch starts afresh). */
    KCHECK_EQ(process_advise_dont_need(p, top - PAGE_SIZE, 2 * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0 + 1);
    KCHECK_EQ(private_pages(p), r0 + 1);
    KCHECK_EQ(process_handle_fault(p, top, true, false), 0);
    KCHECK_EQ(committed(p), c0 + 2);

    /* Cut in pieces (unmapping a middle range, a protect splitting it):
     * the pieces keep the kind and the promises follow the pages. */
    KCHECK_EQ(process_unmap_range(p, deep, PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0 + 1);
    KCHECK_EQ(process_protect(p, AREA + 100 * PAGE_SIZE, PAGE_SIZE, MEMORY_READ), 0);
    KCHECK_EQ(process_handle_fault(p, AREA + 100 * PAGE_SIZE, false, false), 0);
    KCHECK_EQ(committed(p), c0 + 2);

    /* All of it unmapped: back to where it started, exactly. */
    KCHECK_EQ(process_unmap_range(p, AREA, AREA_PAGES * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(private_pages(p), r0);
    KCHECK_EQ(p->touch_committed_pages, 0);
    KCHECK_EQ(machine_committed(), m0);

    /* Without the flag: all promised at the mapping, as before. */
    struct memory_map_request rq = {
        .address = AREA, .length = AREA_PAGES * PAGE_SIZE,
        .protection = MEMORY_READ | MEMORY_WRITE,
        .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_FIXED_NOREPLACE, .handle = -1,
    };
    uintptr_t at = 0;
    KCHECK_EQ(process_map(p, &rq, NULL, 0, &at), 0);
    KCHECK_EQ(committed(p), c0 + AREA_PAGES);
    KCHECK_EQ(process_unmap_range(p, AREA, AREA_PAGES * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0);

    /* Pages still touched when the process ends are given back with it. */
    KCHECK_EQ(map_on_touch(p, AREA, AREA_PAGES, MEMORY_READ | MEMORY_WRITE), 0);
    for (size_t i = 0; i < 40; i++)
        KCHECK_EQ(process_handle_fault(p, AREA + i * 9 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(machine_committed(), m0 + 40);
    end_sleeper(p);
    uint64_t deadline = timer_deadline_ms(5000);
    while (machine_committed() > m0 - c0 && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK_EQ(machine_committed(), m0 - c0);
}

/*
 * A promise refused at the touch: the fault fails with -EDQUOT, nothing
 * is mapped or counted, and the next touch after room is made works.
 * First the resource group's limit, then the machine's (its RAM taken
 * down to the kernel's reserve: a fault injection of the RAM running out
 * between the mapping and the touch).
 */
static phys_addr_t grabbed;

static void grab_down_to(uint64_t leave)
{
    for (;;) {
        struct pmm_stats st;
        pmm_get_stats(&st);
        if (st.free_pages <= leave)
            break;
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = grabbed;
        grabbed = page;
    }
}

static void grab_release(void)
{
    while (grabbed != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(grabbed);
        pmm_free_page(grabbed);
        grabbed = next;
    }
}

KTEST(memory_on_touch_a_refused_promise_fails_only_that_touch)
{
    struct rgroup *g = rgroup_create("on-touch test");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    struct process *p = sleeper(g);
    KCHECK(p != NULL);
    if (p == NULL) {
        rgroup_put(g);
        return;
    }
    size_t c0 = committed(p), r0 = private_pages(p);
    KCHECK_EQ(map_on_touch(p, AREA, AREA_PAGES, MEMORY_READ | MEMORY_WRITE), 0);

    /* The group: room for exactly 5 more pages. */
    struct rgroup_stats gs;
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, c0);
    KCHECK_EQ(rgroup_set_memory_limit(g, gs.committed_pages + 5), 0);
    for (size_t i = 0; i < 5; i++)
        KCHECK_EQ(process_handle_fault(p, AREA + i * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(process_handle_fault(p, AREA + 5 * PAGE_SIZE, true, false), -EDQUOT);
    KCHECK_EQ(process_handle_fault(p, AREA + 5 * PAGE_SIZE, false, false), -EDQUOT);
    KCHECK_EQ(committed(p), c0 + 5);
    KCHECK_EQ(private_pages(p), r0 + 5);
    KCHECK_EQ(p->touch_committed_pages, 5);
    /* An already touched page still works; one given back makes room. */
    KCHECK_EQ(process_handle_fault(p, AREA + 2 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(process_advise_dont_need(p, AREA, PAGE_SIZE), 0);
    KCHECK_EQ(process_handle_fault(p, AREA + 5 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(process_handle_fault(p, AREA + 6 * PAGE_SIZE, true, false), -EDQUOT);
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, c0 + 5);
    KCHECK_EQ(rgroup_set_memory_limit(g, 0), 0);

    /* The machine: nothing above the kernel's reserve left to promise. */
    page_cache_reclaim(SIZE_MAX);
    grab_down_to(USER_MEMORY_RESERVE_PAGES);
    int refused = process_handle_fault(p, AREA + 7 * PAGE_SIZE, true, false);
    size_t during = committed(p);
    grab_release();
    KCHECK_EQ(refused, -EDQUOT);
    KCHECK_EQ(during, c0 + 5);
    KCHECK_EQ(process_handle_fault(p, AREA + 7 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(committed(p), c0 + 6);

    KCHECK_EQ(process_unmap_range(p, AREA, AREA_PAGES * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0);
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, c0);
    end_sleeper(p);
    rgroup_put(g);
}

/*
 * Four threads touch the same 512 pages at once, each in its own order:
 * every page is promised and given RAM exactly once (the memory lock;
 * the second toucher finds the page present).
 */
struct touch_race {
    struct process *p;
    int seed;
    int failures;
};

static int touch_race_thread(void *argument)
{
    struct touch_race *t = argument;
    for (size_t n = 0; n < AREA_PAGES; n++) {
        /* A different walk per thread: odd strides are coprime to 512. */
        size_t i = (n * (size_t)(2 * t->seed + 1) + (size_t)t->seed * 37) % AREA_PAGES;
        if (process_handle_fault(t->p, AREA + i * PAGE_SIZE + 8, (n & 1) != 0, false) != 0)
            t->failures++;
    }
    return 0;
}

KTEST(memory_on_touch_pages_touched_at_once_are_promised_once)
{
    struct process *p = sleeper(NULL);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    size_t c0 = committed(p), r0 = private_pages(p);
    uint64_t m0 = machine_committed();
    KCHECK_EQ(map_on_touch(p, AREA, AREA_PAGES, MEMORY_READ | MEMORY_WRITE), 0);
    for (int round = 0; round < 3; round++) {
        struct touch_race t[4];
        struct thread *threads[4];
        for (int i = 0; i < 4; i++) {
            t[i] = (struct touch_race){ .p = p, .seed = i + round * 4 };
            threads[i] = thread_create("on-touch race", touch_race_thread, &t[i]);
        }
        for (int i = 0; i < 4; i++) {
            KCHECK(threads[i] != NULL);
            if (threads[i] != NULL)
                thread_join(threads[i]);
            KCHECK_EQ(t[i].failures, 0);
        }
        KCHECK_EQ(committed(p), c0 + AREA_PAGES);
        KCHECK_EQ(private_pages(p), r0 + AREA_PAGES);
        KCHECK_EQ(p->touch_committed_pages, AREA_PAGES);
        KCHECK_EQ(machine_committed(), m0 + AREA_PAGES);
        /* All given back for the next round. */
        KCHECK_EQ(process_advise_dont_need(p, AREA, AREA_PAGES * PAGE_SIZE), 0);
        KCHECK_EQ(committed(p), c0);
        KCHECK_EQ(machine_committed(), m0);
    }
    KCHECK_EQ(process_unmap_range(p, AREA, AREA_PAGES * PAGE_SIZE), 0);
    end_sleeper(p);
}

/*
 * A program whose touch is refused is ended with EXIT_OUT_OF_MEMORY, and
 * only it: touching the page itself (from ring 3) or through a system
 * call's copy (the read fails, the program ends on its way back, before
 * it could run on). Its group and the machine get every promise back;
 * the same program inside the limit finishes normally.
 */
static int run_grouped(const char *const *argv, size_t argc, struct rgroup *g)
{
    struct cred user = CRED_USER;
    struct process *p = NULL;
    if (process_spawn_grouped(argv[0], argv, argc, NULL, "/", 0, &user, NULL, NULL, g, &p) < 0)
        return -99998;
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(60000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    return code;
}

KTEST(memory_on_touch_a_refused_touch_ends_only_that_program)
{
    struct mem_snapshot before, after;
    page_cache_reclaim(SIZE_MAX);
    mem_snapshot_now(&before);
    uint64_t m0 = machine_committed();
    struct rgroup *g = rgroup_create("on-touch end");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_memory_limit(g, 2048), 0);     /* 8 MiB */
    struct user_memory_stats s0, s1;
    user_memory_get_stats(&s0);

    const char *fits[] = { "maptest", "on-touch", "4" };
    KCHECK_EQ(run_grouped(fits, 3, g), 0);
    const char *too_big[] = { "maptest", "on-touch", "64" };
    KCHECK_EQ(run_grouped(too_big, 3, g), EXIT_OUT_OF_MEMORY);
    const char *by_read[] = { "maptest", "on-touch-read", "64" };
    KCHECK_EQ(run_grouped(by_read, 3, g), EXIT_OUT_OF_MEMORY);
    user_memory_get_stats(&s1);
    KCHECK_EQ(s1.out_of_memory, s0.out_of_memory + 2);

    struct rgroup_stats gs;
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, 0);
    rgroup_put(g);
    vfs_unlink("/tmp/maptest-on-touch");
    KCHECK_EQ(machine_committed(), m0);
    page_cache_reclaim(SIZE_MAX);
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
}
