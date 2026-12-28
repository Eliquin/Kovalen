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
 * Also: ordinary memory mapped over part of such a mapping and the other
 * way round, touches racing DONT_NEED and unmaps, a program ending while
 * its threads' touches are in flight, a program beside the one ended
 * that must not be hurt, and the first reason of a kill being kept.
 * Many Rust threads and a stack's guard page: src/proc/rust_test.c.
 *
 * The exact counts (the machine's promised pages back to what they were,
 * to the page) assume the KTESTs run alone, one after another, as
 * test/ktest.c runs them: nothing else is mapping memory meanwhile.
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
#include "mm/reclaim.h"
#include "proc/syscall_file.h"
#include "lib/kprintf.h"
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

/* Any kind, at a fixed address (MEMORY_FIXED: over what is there). */
static int map_fixed(struct process *p, uintptr_t address, size_t pages, bool on_touch)
{
    struct memory_map_request rq = {
        .address = address, .length = pages * PAGE_SIZE,
        .protection = MEMORY_READ | MEMORY_WRITE,
        .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_FIXED |
                 (on_touch ? MEMORY_ON_TOUCH : 0),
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

/* The program's page tables: promised like its memory (audit MM-3), so
 * the machine's and the group's totals include them. */
static size_t tables(struct process *p)
{
    return __atomic_load_n(&p->table_pages, __ATOMIC_RELAXED);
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
    size_t c0 = committed(p), r0 = private_pages(p), t0 = tables(p);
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
    KCHECK_EQ(machine_committed(), m0 + 3 + (tables(p) - t0));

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
    KCHECK_EQ(machine_committed(), m0 + 40 + (tables(p) - t0));
    end_sleeper(p);
    uint64_t deadline = timer_deadline_ms(5000);
    while (machine_committed() > m0 - c0 - t0 && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK_EQ(machine_committed(), m0 - c0 - t0);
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

    /* The group: room for exactly 5 more pages. The first is touched
     * before the limit is set, so the area's page tables (charged too,
     * audit MM-3) exist and the limit is about pages only. */
    KCHECK_EQ(process_handle_fault(p, AREA, true, false), 0);
    struct rgroup_stats gs;
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, c0 + 1 + tables(p));
    KCHECK_EQ(rgroup_set_memory_limit(g, gs.committed_pages + 4), 0);
    for (size_t i = 1; i < 5; i++)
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
    KCHECK_EQ(gs.committed_pages, c0 + 5 + tables(p));
    KCHECK_EQ(rgroup_set_memory_limit(g, 0), 0);

    /* The machine: nothing above the kernel's reserve left to promise. */
    mem_drop_caches();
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
    KCHECK_EQ(gs.committed_pages, c0 + tables(p));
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
    size_t c0 = committed(p), r0 = private_pages(p), t0 = tables(p);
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
        KCHECK_EQ(machine_committed(), m0 + AREA_PAGES + (tables(p) - t0));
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
    mem_drop_caches();
    mem_snapshot_now(&before);
    uint64_t m0 = machine_committed();
    struct rgroup *g = rgroup_create("on-touch end");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_memory_limit(g, 2048), 0);     /* 8 MiB */
    struct user_memory_stats s0, s1;
    user_memory_get_stats(&s0);

    /* A bystander outside the group, promised on touch too, running all
     * the while: it must finish normally (exit 0). */
    struct cred user = CRED_USER;
    struct process *bystander = NULL;
    const char *by[] = { "maptest", "on-touch-bystander", "4", "3000" };
    KCHECK(process_spawn_grouped("maptest", by, 4, NULL, "/", 0, &user, NULL, NULL, NULL,
                                 &bystander) >= 0);

    const char *fits[] = { "maptest", "on-touch", "4" };
    KCHECK_EQ(run_grouped(fits, 3, g), 0);
    const char *too_big[] = { "maptest", "on-touch", "64" };
    KCHECK_EQ(run_grouped(too_big, 3, g), EXIT_OUT_OF_MEMORY);
    const char *by_read[] = { "maptest", "on-touch-read", "64" };
    KCHECK_EQ(run_grouped(by_read, 3, g), EXIT_OUT_OF_MEMORY);
    user_memory_get_stats(&s1);
    KCHECK_EQ(s1.out_of_memory, s0.out_of_memory + 2);
    if (bystander != NULL) {
        KCHECK_EQ(bystander->state, PROCESS_ALIVE);     /* outlives the victims */
        int code = -99999;
        KCHECK(process_wait(bystander, &code, false, timer_deadline_ms(60000)) >= 0);
        KCHECK_EQ(code, 0);
        process_release(bystander);
    }

    struct rgroup_stats gs;
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, 0);
    rgroup_put(g);
    vfs_unlink("/tmp/maptest-on-touch");
    KCHECK_EQ(machine_committed(), m0);
    /* maptest's file writes went through a pooled 16 KiB bounce buffer,
     * kept for the next write: it is no leak of this test's, and the
     * counts give the pool back (K741: alone, this test used to end 5
     * pages and one heap object up). The empty FNV-1a hash matches any
     * buffer. */
    const uint64_t any_buffer = 0xcbf29ce484222325ull;
    KCHECK(syscall_file_pool_holds(any_buffer, 0));
    reclaim_pools();
    KCHECK(!syscall_file_pool_holds(any_buffer, 0));
    mem_drop_caches();
    /* The block cache is left out (leakcheck.h, 9.: K375), as in
     * proc_test.c: the two out-of-memory reports above go to the kernel
     * log, which the log keeper writes to the system disk, so a block may
     * come into or leave the cache meanwhile - one heap object more or
     * fewer that is no leak of this test's (seen: 1-2 fewer, after the
     * app package tests had read the host disk). */
    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    if (after.heap_allocations != before.heap_allocations)
        kprintf("    heap objects %lu -> %lu, disk cache blocks %lu -> %lu\n",
                (unsigned long)before.heap_allocations, (unsigned long)after.heap_allocations,
                (unsigned long)before.disk_cache_blocks, (unsigned long)after.disk_cache_blocks);
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
}

/*
 * Ordinary memory mapped (MEMORY_FIXED) over half of a partly touched
 * on-touch mapping: the replaced pages' touch promises go, the new
 * mapping is promised whole. Then the other way round: an on-touch
 * mapping over half of ordinary memory gives back that half's promise and
 * promises only what is touched after. Everything unmapped: back to the
 * start, exactly.
 */
KTEST(memory_on_touch_mapped_over_and_mapping_over_keep_the_books)
{
    struct process *p = sleeper(NULL);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    size_t c0 = committed(p), t0 = tables(p);
    uint64_t m0 = machine_committed();
    const size_t half = AREA_PAGES / 2;

    KCHECK_EQ(map_on_touch(p, AREA, AREA_PAGES, MEMORY_READ | MEMORY_WRITE), 0);
    for (size_t i = 0; i < AREA_PAGES; i += 16)           /* 16 below half, 16 above */
        KCHECK_EQ(process_handle_fault(p, AREA + i * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(p->touch_committed_pages, 32);
    KCHECK_EQ(committed(p), c0 + 32);
    KCHECK_EQ(map_fixed(p, AREA, half, false), 0);        /* ordinary over the low half */
    KCHECK_EQ(p->touch_committed_pages, 16);
    KCHECK_EQ(committed(p), c0 + 16 + half);
    KCHECK_EQ(machine_committed(), m0 + 16 + half + (tables(p) - t0));
    /* The low half is ordinary now: touching it promises nothing more. */
    KCHECK_EQ(process_handle_fault(p, AREA + 5 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(committed(p), c0 + 16 + half);
    KCHECK_EQ(process_unmap_range(p, AREA, AREA_PAGES * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(p->touch_committed_pages, 0);
    KCHECK_EQ(machine_committed(), m0);

    KCHECK_EQ(map_fixed(p, AREA, AREA_PAGES, false), 0);  /* ordinary, all promised */
    KCHECK_EQ(committed(p), c0 + AREA_PAGES);
    KCHECK_EQ(process_handle_fault(p, AREA + 7 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(map_fixed(p, AREA, half, true), 0);         /* on touch over the low half */
    KCHECK_EQ(committed(p), c0 + half);
    KCHECK_EQ(p->touch_committed_pages, 0);
    for (size_t i = 0; i < 10; i++)
        KCHECK_EQ(process_handle_fault(p, AREA + i * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(committed(p), c0 + half + 10);
    KCHECK_EQ(p->touch_committed_pages, 10);
    KCHECK_EQ(machine_committed(), m0 + half + 10 + (tables(p) - t0));
    KCHECK_EQ(process_unmap_range(p, AREA, AREA_PAGES * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(p->touch_committed_pages, 0);
    KCHECK_EQ(machine_committed(), m0);
    end_sleeper(p);
}

/*
 * Touches racing DONT_NEED and unmaps: two threads keep touching every
 * page while a third gives them all back, unmaps the top half and maps it
 * again, 200 times. A touch may land on an unmapped page (it fails, as
 * it should); what counts is that the books are exact at the end.
 */
struct churn {
    struct process *p;
    volatile bool stop;
    int seed;
};

static int churn_toucher(void *argument)
{
    struct churn *c = argument;
    while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE))
        for (size_t n = 0; n < AREA_PAGES; n++) {
            size_t i = (n * (size_t)(2 * c->seed + 1)) % AREA_PAGES;
            (void)process_handle_fault(c->p, AREA + i * PAGE_SIZE, true, false);
        }
    return 0;
}

KTEST(memory_on_touch_touches_racing_dont_need_and_unmap_keep_the_books)
{
    struct process *p = sleeper(NULL);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    size_t c0 = committed(p);
    uint64_t m0 = machine_committed();
    const size_t half = AREA_PAGES / 2;
    KCHECK_EQ(map_on_touch(p, AREA, AREA_PAGES, MEMORY_READ | MEMORY_WRITE), 0);
    struct churn c[2] = { { .p = p, .seed = 1 }, { .p = p, .seed = 2 } };
    struct thread *t[2];
    for (int i = 0; i < 2; i++)
        t[i] = thread_create("on-touch churn", churn_toucher, &c[i]);
    int bad = 0;
    for (int round = 0; round < 200; round++) {
        if (process_advise_dont_need(p, AREA, AREA_PAGES * PAGE_SIZE) != 0)
            bad++;
        if (process_unmap_range(p, AREA + half * PAGE_SIZE, half * PAGE_SIZE) != 0)
            bad++;
        if (map_on_touch(p, AREA + half * PAGE_SIZE, half, MEMORY_READ | MEMORY_WRITE) != 0)
            bad++;
    }
    for (int i = 0; i < 2; i++) {
        __atomic_store_n(&c[i].stop, true, __ATOMIC_RELEASE);
    }
    for (int i = 0; i < 2; i++) {
        KCHECK(t[i] != NULL);
        if (t[i] != NULL)
            thread_join(t[i]);
    }
    KCHECK_EQ(bad, 0);
    KCHECK(p->touch_committed_pages <= AREA_PAGES);
    KCHECK_EQ(committed(p), c0 + p->touch_committed_pages);
    KCHECK_EQ(process_unmap_range(p, AREA, AREA_PAGES * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(p->touch_committed_pages, 0);
    KCHECK_EQ(machine_committed(), m0);
    end_sleeper(p);
}

/*
 * A program ending while four of its threads keep touching (and giving
 * back) memory promised on touch: every promise comes back with it, five
 * times over, on however many CPUs the test machine has.
 */
KTEST(memory_on_touch_an_end_racing_its_touches_gives_everything_back)
{
    uint64_t m0 = machine_committed();
    const char *argv[] = { "maptest", "on-touch-exit-race", "8" };
    for (int i = 0; i < 5; i++)
        KCHECK_EQ(run_grouped(argv, 3, NULL), 0);
    uint64_t deadline = timer_deadline_ms(5000);
    while (machine_committed() != m0 && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK_EQ(machine_committed(), m0);
}

/*
 * The first reason of a kill is the exit code: a kill pending (SYS_KILL's
 * process_kill) and then a refused touch's process_kill_because, as
 * mm/fault.c calls it, ends with EXIT_KILLED; the other order with
 * EXIT_OUT_OF_MEMORY.
 */
KTEST(memory_on_touch_a_kill_keeps_its_first_reason)
{
    for (int order = 0; order < 2; order++) {
        struct process *p = sleeper(NULL);
        KCHECK(p != NULL);
        if (p == NULL)
            return;
        /* The second call may find it ended already (-ESRCH): the
         * reason was set by the first, which is the point. */
        KCHECK_EQ(order == 0 ? process_kill(p) : process_kill_because(p, EXIT_OUT_OF_MEMORY),
                  0);
        int again = order == 0 ? process_kill_because(p, EXIT_OUT_OF_MEMORY) : process_kill(p);
        KCHECK(again == 0 || again == -ESRCH);
        int code = 0;
        process_wait(p, &code, false, WAIT_FOREVER);
        process_release(p);
        KCHECK_EQ(code, order == 0 ? EXIT_KILLED : EXIT_OUT_OF_MEMORY);
    }
}
