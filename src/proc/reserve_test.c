/*
 * reserve_test.c - address space reserved with no access, committed when
 * made usable (K640, TK10; proc/process_memory.c "RESERVED, NOT YET
 * USABLE", abi/memory.h).
 *
 * .NET's garbage collector reserves its heap's whole address range at the
 * start (a private anonymous mapping with no access) and makes pieces of
 * it readable and writable as the heap grows. Kovalen promised (committed)
 * a private anonymous mapping whole when it was made, whatever its access,
 * so a C# program's 1 GiB reservation failed on the 256 MiB test machine
 * before Main ran. These tests check the change from the kernel's side,
 * where the counts can be seen: a MEMORY_NONE mapping promises nothing;
 * making pages usable promises exactly those pages, once, before the
 * protection changes, and a promise refused (the resource group's limit)
 * changes nothing at all; pages made MEMORY_NONE again keep their promise
 * and their contents; mapping over and unmapping give promises back; the
 * address-space limit (8x the memory limit) still holds for reservations;
 * and nothing - not even the kernel writing into the program - gives a
 * reserved page RAM without a promise. Also: many reservations adding up
 * to the limit, the region cap reached during a commit, MEMORY_ON_TOUCH
 * with no access, and two threads protecting overlapping ranges.
 *
 * The exact machine-wide counts assume the KTESTs run alone, one after
 * another, as test/ktest.c runs them.
 *
 * Every name has "memory_reserved" in it (`make test-one KTEST=memory`).
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "mm/user_memory.h"
#include "sched/rgroup.h"
#include "sched/thread.h"
#include "abi/memory.h"
#include "drivers/timer.h"
#include "lib/errno.h"

/* A test area far above anything `spin` maps (first fit from its base). */
#define AREA        (USER_MAP_END - (1ull << 37))
#define GIB_PAGES   (262144ull)           /* 1 GiB: the GC's reservation */

/* `spin sleep`, settled, as on_touch_test.c uses it. */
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

static int map_at(struct process *p, uintptr_t address, size_t pages, uint32_t prot, uint32_t how)
{
    struct memory_map_request rq = {
        .address = address, .length = pages * PAGE_SIZE, .protection = prot,
        .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS | how, .handle = -1,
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

/* The program's page tables: promised and charged like its memory (audit
 * MM-3), so the machine's and the group's totals include them. */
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
 * The GC's own sequence: reserve 1 GiB with no access (more than the test
 * machine's per-program limit: refused before K640), commit pieces by
 * making them read/write, decommit by mapping MEMORY_NONE over them, and
 * give everything back at the end - the promises following exactly.
 */
KTEST(memory_reserved_none_promises_only_what_is_made_usable)
{
    struct process *p = sleeper(NULL);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    size_t c0 = committed(p), r0 = private_pages(p), v0 = p->reserved_pages;
    size_t regions0 = p->region_count, t0 = tables(p);
    uint64_t m0 = machine_committed();
    KCHECK(GIB_PAGES > process_memory_limit_pages());   /* the case that failed */

    KCHECK_EQ(map_at(p, AREA, GIB_PAGES, MEMORY_NONE, MEMORY_FIXED_NOREPLACE), 0);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(machine_committed(), m0);
    KCHECK_EQ(p->reserved_pages, v0 + GIB_PAGES);       /* the address space is counted */
    KCHECK_EQ(process_handle_fault(p, AREA + 5 * PAGE_SIZE, false, false), -EACCES);
    KCHECK_EQ(process_handle_fault(p, AREA + 5 * PAGE_SIZE, true, false), -EACCES);
    KCHECK_EQ(committed(p), c0);

    /* Commit 16 pages: promised now, usable. */
    uintptr_t a = AREA + 64 * PAGE_SIZE;
    KCHECK_EQ(process_protect(p, a, 16 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(committed(p), c0 + 16);
    KCHECK_EQ(machine_committed(), m0 + 16);
    KCHECK_EQ(process_handle_fault(p, a, true, false), 0);
    KCHECK_EQ(process_handle_fault(p, a + 15 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(process_handle_fault(p, a + 16 * PAGE_SIZE, true, false), -EACCES);
    KCHECK_EQ(private_pages(p), r0 + 2);
    KCHECK_EQ(committed(p), c0 + 16);                   /* touching promises nothing more */

    /* Read-only counts as usable too (a read gets a page). */
    KCHECK_EQ(process_protect(p, a + 16 * PAGE_SIZE, 4 * PAGE_SIZE, MEMORY_READ), 0);
    KCHECK_EQ(committed(p), c0 + 20);
    /* ... and made writable later, promised already: nothing more. */
    KCHECK_EQ(process_protect(p, a + 16 * PAGE_SIZE, 4 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(committed(p), c0 + 20);

    /* No access again: the promise and the page stay (the contents too). */
    KCHECK_EQ(process_protect(p, a, 20 * PAGE_SIZE, MEMORY_NONE), 0);
    KCHECK_EQ(committed(p), c0 + 20);
    KCHECK_EQ(private_pages(p), r0 + 2);
    KCHECK_EQ(process_handle_fault(p, a + PAGE_SIZE, false, false), -EACCES);
    /* Usable again: promised already, not twice. */
    KCHECK_EQ(process_protect(p, a, 20 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(committed(p), c0 + 20);

    /* A range over committed and reserved pages: only the new ones. */
    KCHECK_EQ(process_protect(p, a - 8 * PAGE_SIZE, 36 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(committed(p), c0 + 36);

    /* The GC's decommit: MEMORY_NONE mapped over (MEMORY_FIXED). */
    KCHECK_EQ(map_at(p, a, 16, MEMORY_NONE, MEMORY_FIXED), 0);
    KCHECK_EQ(committed(p), c0 + 20);
    KCHECK_EQ(private_pages(p), r0);                    /* both touched pages were there */

    /* All of it unmapped: back to where it started, exactly. */
    KCHECK_EQ(process_unmap_range(p, AREA, GIB_PAGES * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(private_pages(p), r0);
    KCHECK_EQ(p->reserved_pages, v0);
    KCHECK_EQ(p->region_count, regions0);
    KCHECK_EQ(machine_committed(), m0);

    /* Committed pages still mapped at the end go back with the process. */
    KCHECK_EQ(map_at(p, AREA, GIB_PAGES, MEMORY_NONE, MEMORY_FIXED_NOREPLACE), 0);
    KCHECK_EQ(process_protect(p, AREA, 40 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(process_handle_fault(p, AREA + 3 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(machine_committed(), m0 + 40 + (tables(p) - t0));   /* + the new tables */
    end_sleeper(p);
    uint64_t deadline = timer_deadline_ms(5000);
    while (machine_committed() > m0 - c0 - t0 && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK_EQ(machine_committed(), m0 - c0 - t0);
}

/*
 * A commit that can't be promised (the resource group's limit) fails with
 * -ENOMEM and changes nothing: the pages stay without access and without
 * a promise, also when the range spans pages already committed. The
 * address-space limit still holds: a reservation past 8x the memory limit
 * is refused. And the kernel can't give a reserved page RAM either
 * (process_write_memory, the loader's path).
 */
KTEST(memory_reserved_a_refused_commit_changes_nothing)
{
    struct rgroup *g = rgroup_create("reserve test");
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
    KCHECK_EQ(map_at(p, AREA, 4096, MEMORY_NONE, MEMORY_FIXED_NOREPLACE), 0);
    KCHECK_EQ(committed(p), c0);
    /* One page of the same 2 MiB made usable and touched first: the page
     * tables for this area exist before the limit is set, so the limit
     * below is about pages only (tables are charged too: audit MM-3). */
    const uintptr_t warm = AREA + 511 * PAGE_SIZE;
    KCHECK_EQ(process_protect(p, warm, PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(process_handle_fault(p, warm, true, false), 0);
    size_t c_warm = c0 + 1;
    KCHECK_EQ(committed(p), c_warm);

    struct rgroup_stats gs;
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, c_warm + tables(p));
    KCHECK_EQ(rgroup_set_memory_limit(g, gs.committed_pages + 10), 0);
    KCHECK_EQ(process_protect(p, AREA, 11 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), -ENOMEM);
    KCHECK_EQ(committed(p), c_warm);
    KCHECK_EQ(process_handle_fault(p, AREA, true, false), -EACCES);   /* still no access */
    KCHECK_EQ(process_protect(p, AREA, 10 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(committed(p), c_warm + 10);
    KCHECK_EQ(process_handle_fault(p, AREA + 9 * PAGE_SIZE, true, false), 0);
    /* Over the 10 committed and one more: refused whole; the 10 stay usable. */
    KCHECK_EQ(process_protect(p, AREA, 11 * PAGE_SIZE, MEMORY_READ), -ENOMEM);
    KCHECK_EQ(committed(p), c_warm + 10);
    KCHECK_EQ(process_handle_fault(p, AREA + 9 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(process_handle_fault(p, AREA + 10 * PAGE_SIZE, false, false), -EACCES);
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, c_warm + 10 + tables(p));
    KCHECK_EQ(rgroup_set_memory_limit(g, 0), 0);

    /* The kernel writing into a reserved page: refused, no RAM given. */
    size_t rp = private_pages(p);
    uint32_t word = 0x4b4f5641;
    KCHECK_EQ(process_write_memory(p, AREA + 100 * PAGE_SIZE, &word, sizeof word), -EFAULT);
    KCHECK_EQ(private_pages(p), rp);
    KCHECK_EQ(committed(p), c_warm + 10);
    /* ... into a committed one: works, as for any usable page. */
    KCHECK_EQ(process_write_memory(p, AREA + 2 * PAGE_SIZE, &word, sizeof word), 0);
    KCHECK_EQ(private_pages(p), rp + 1);

    KCHECK_EQ(process_unmap_range(p, AREA, 4096 * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(private_pages(p), r0);

    /* The address-space limit holds for reservations as for any mapping. */
    size_t too_many = PROCESS_MAPPED_LIMIT_PAGES + 1;
    KCHECK_EQ(map_at(p, AREA - too_many * PAGE_SIZE, too_many, MEMORY_NONE, MEMORY_FIXED_NOREPLACE),
              -ENOMEM);
    KCHECK_EQ(committed(p), c0);
    end_sleeper(p);
    rgroup_put(g);
}

/* Unmap and check that the process is back where it started. */
static void unmap_and_check(struct ktest_context *ktest_ctx, struct process *p, uintptr_t at,
                            size_t pages, size_t c0, size_t regions0, size_t v0)
{
    KCHECK_EQ(process_unmap_range(p, at, pages * PAGE_SIZE), 0);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(p->region_count, regions0);
    KCHECK_EQ(p->reserved_pages, v0);
}

/*
 * Many reservations, each well under the 4 GiB a single mapping may be,
 * add up to the address-space limit (8x the memory limit) and no further:
 * the one that would pass it is refused, what is left fits exactly, and
 * one page more is refused. Nothing is promised on the way, and unmapping
 * gives back every region and every reserved page.
 */
KTEST(memory_reserved_many_reservations_stop_at_the_mapped_limit)
{
    struct process *p = sleeper(NULL);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    size_t c0 = committed(p), regions0 = p->region_count, v0 = p->reserved_pages;
    const size_t piece = GIB_PAGES / 4;                 /* 256 MiB */
    const size_t limit = PROCESS_MAPPED_LIMIT_PAGES;
    KCHECK(v0 < limit);
    uintptr_t at = AREA;
    size_t made = 0;
    int err = 0;
    /* Bounded: the limit is at most 64 GiB (8 x 8 GiB), 256 pieces. */
    for (size_t i = 0; i < 300; i++) {
        err = map_at(p, at, piece, MEMORY_NONE, MEMORY_FIXED_NOREPLACE);
        if (err != 0)
            break;
        made++;
        at += piece * PAGE_SIZE;
        KCHECK(p->reserved_pages <= limit);
    }
    KCHECK_EQ(err, -ENOMEM);
    KCHECK(made >= 2);                                  /* several, not one big one */
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(p->reserved_pages, v0 + made * piece);
    /* What is left fits exactly; then not one page more. */
    size_t left = limit - p->reserved_pages;
    if (left > 0) {
        KCHECK_EQ(map_at(p, at, left, MEMORY_NONE, MEMORY_FIXED_NOREPLACE), 0);
        at += left * PAGE_SIZE;
    }
    KCHECK_EQ(p->reserved_pages, limit);
    KCHECK_EQ(map_at(p, at + PAGE_SIZE, 1, MEMORY_NONE, MEMORY_FIXED_NOREPLACE), -ENOMEM);
    KCHECK_EQ(committed(p), c0);
    unmap_and_check(ktest_ctx, p, AREA, (at - AREA) / PAGE_SIZE, c0, regions0, v0);
    end_sleeper(p);
}

/*
 * The region cap (PROCESS_MAX_REGIONS) reached while committing: pages
 * made usable one by one in a reservation cut it into pieces; when the
 * next commit would need two more regions than the cap allows, it is
 * refused with -ENOMEM before anything is promised (spares_take comes
 * first), and the page stays without access. A change that cuts nothing
 * still works at the cap. Unmapping gives every region back.
 */
KTEST(memory_reserved_the_region_cap_during_a_commit_changes_nothing)
{
    struct process *p = sleeper(NULL);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    size_t c0 = committed(p), regions0 = p->region_count, v0 = p->reserved_pages;
    const size_t pages = 4 * PROCESS_MAX_REGIONS;
    KCHECK_EQ(map_at(p, AREA, pages, MEMORY_NONE, MEMORY_FIXED_NOREPLACE), 0);
    size_t usable = 0, next = 1;
    /* Every other page usable: each cuts the reservation's tail in three. */
    while (p->region_count + 2 <= PROCESS_MAX_REGIONS && next < pages / 2) {
        KCHECK_EQ(process_protect(p, AREA + next * PAGE_SIZE, PAGE_SIZE,
                                  MEMORY_READ | MEMORY_WRITE), 0);
        usable++;
        next += 2;
    }
    KCHECK(p->region_count + 2 > PROCESS_MAX_REGIONS);
    KCHECK_EQ(committed(p), c0 + usable);
    size_t regions = p->region_count;
    /* A page inside the tail would need two more regions: refused whole. */
    uintptr_t inside = AREA + (next + 10) * PAGE_SIZE;
    KCHECK_EQ(process_protect(p, inside, PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), -ENOMEM);
    KCHECK_EQ(committed(p), c0 + usable);
    KCHECK_EQ(p->region_count, regions);
    KCHECK_EQ(process_handle_fault(p, inside, false, false), -EACCES);
    /* A usable page made read-only cuts nothing: allowed at the cap. */
    KCHECK_EQ(process_protect(p, AREA + PAGE_SIZE, PAGE_SIZE, MEMORY_READ), 0);
    KCHECK_EQ(p->region_count, regions);
    KCHECK_EQ(committed(p), c0 + usable);
    unmap_and_check(ktest_ctx, p, AREA, pages, c0, regions0, v0);
    end_sleeper(p);
}

/*
 * MEMORY_ON_TOUCH with no access: promised page by page as touched, as
 * any on-touch mapping - making it usable promises nothing (K586's rule,
 * not K640's), a touch promises its page, and unmapping gives it back.
 */
KTEST(memory_reserved_on_touch_with_no_access_is_promised_by_touch)
{
    struct process *p = sleeper(NULL);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    size_t c0 = committed(p), regions0 = p->region_count, v0 = p->reserved_pages;
    size_t t0 = p->touch_committed_pages;
    KCHECK_EQ(map_at(p, AREA, 64, MEMORY_NONE, MEMORY_FIXED_NOREPLACE | MEMORY_ON_TOUCH), 0);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(process_handle_fault(p, AREA, true, false), -EACCES);
    KCHECK_EQ(process_protect(p, AREA, 64 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(committed(p), c0);                        /* nothing yet */
    KCHECK_EQ(process_handle_fault(p, AREA + 3 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(committed(p), c0 + 1);
    KCHECK_EQ(p->touch_committed_pages, t0 + 1);
    /* No access again and back: the touched page keeps its one promise. */
    KCHECK_EQ(process_protect(p, AREA, 64 * PAGE_SIZE, MEMORY_NONE), 0);
    KCHECK_EQ(process_protect(p, AREA, 64 * PAGE_SIZE, MEMORY_READ), 0);
    KCHECK_EQ(committed(p), c0 + 1);
    unmap_and_check(ktest_ctx, p, AREA, 64, c0, regions0, v0);
    KCHECK_EQ(p->touch_committed_pages, t0);
    end_sleeper(p);
}

/*
 * Two threads make overlapping ranges of one reservation usable and
 * unusable again, over and over: every page is promised exactly once
 * (the memory lock; a page keeps its promise when made unusable), the
 * books end exact, and unmapping gives everything back.
 */
#define RACE_PAGES 1024u

struct protect_race {
    struct process *p;
    size_t from, to;                    /* the thread's own window, pages */
    unsigned seed;
    int failures;
};

static int protect_race_thread(void *argument)
{
    struct protect_race *t = argument;
    unsigned x = t->seed;
    for (int round = 0; round < 300; round++) {
        x = x * 1103515245u + 12345u;
        size_t span = t->to - t->from;
        size_t a = t->from + (x >> 8) % span;
        size_t b = a + 1 + (x >> 20) % (t->to - a);
        uint32_t prot = (round & 1) ? MEMORY_NONE : MEMORY_READ | MEMORY_WRITE;
        if (round == 0) {                               /* the whole window once */
            a = t->from;
            b = t->to;
        }
        if (process_protect(t->p, AREA + a * PAGE_SIZE, (b - a) * PAGE_SIZE, prot) != 0)
            t->failures++;
        /* A touch: the other thread may have just taken access away. */
        if (prot != MEMORY_NONE) {
            int e = process_handle_fault(t->p, AREA + a * PAGE_SIZE, true, false);
            if (e != 0 && e != -EACCES)
                t->failures++;
        }
    }
    return 0;
}

KTEST(memory_reserved_two_threads_protecting_overlapping_ranges_keep_the_books)
{
    struct process *p = sleeper(NULL);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    size_t c0 = committed(p), r0 = private_pages(p), regions0 = p->region_count;
    size_t v0 = p->reserved_pages, t0 = tables(p);
    uint64_t m0 = machine_committed();
    KCHECK_EQ(map_at(p, AREA, RACE_PAGES, MEMORY_NONE, MEMORY_FIXED_NOREPLACE), 0);
    struct protect_race t[2] = {
        { .p = p, .from = 0, .to = 600, .seed = 7 },
        { .p = p, .from = 400, .to = RACE_PAGES, .seed = 1234567 },
    };
    struct thread *threads[2];
    for (int i = 0; i < 2; i++)
        threads[i] = thread_create("reserve race", protect_race_thread, &t[i]);
    for (int i = 0; i < 2; i++) {
        KCHECK(threads[i] != NULL);
        if (threads[i] != NULL)
            thread_join(threads[i]);
        KCHECK_EQ(t[i].failures, 0);
    }
    /* Each window was made usable whole once: every page promised, once. */
    KCHECK_EQ(committed(p), c0 + RACE_PAGES);
    KCHECK_EQ(machine_committed(), m0 + RACE_PAGES + (tables(p) - t0));
    KCHECK(p->region_count <= regions0 + 2 * 300 * 2 + 1);
    unmap_and_check(ktest_ctx, p, AREA, RACE_PAGES, c0, regions0, v0);
    KCHECK_EQ(private_pages(p), r0);
    KCHECK_EQ(machine_committed(), m0);
    end_sleeper(p);
}

/*
 * Audit MM-3: a program's page tables are promised and charged like its
 * memory. One-page mappings a GiB apart each need a page directory and a
 * page table of their own: before, those came from nowhere (no promise,
 * no group limit, no out-of-memory score), so a program of many small
 * mappings far apart could take tens of MiB outside every limit. Here
 * they count against the program and its resource group, the group's
 * limit refuses one more, and unmapping gives them all back.
 */
KTEST(page_tables_are_charged_to_the_program_and_its_group)
{
    struct rgroup *g = rgroup_create("table test");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    struct process *p = sleeper(g);
    KCHECK(p != NULL);
    if (p == NULL) {
        rgroup_put(g);
        return;
    }
    const uintptr_t gib = GIB_PAGES * PAGE_SIZE;
    size_t t0 = __atomic_load_n(&p->table_pages, __ATOMIC_RELAXED);
    struct rgroup_stats gs0, gs1, gs2;
    rgroup_get_stats(g, &gs0);
    uint64_t u0 = user_memory_promised_pages();
    int mapped = 0, touched = 0;
    for (int i = 0; i < 32; i++) {
        if (map_at(p, AREA + (uintptr_t)i * gib, 1, MEMORY_READ | MEMORY_WRITE,
                   MEMORY_FIXED_NOREPLACE) == 0)
            mapped++;
        if (process_handle_fault(p, AREA + (uintptr_t)i * gib, true, false) == 0)
            touched++;
    }
    size_t t1 = __atomic_load_n(&p->table_pages, __ATOMIC_RELAXED);
    /* Touched pages and their tables are held, not promised-but-unbacked:
     * counted as both they would take promise room twice. */
    uint64_t u1 = user_memory_promised_pages();
    rgroup_get_stats(g, &gs1);

    /* One page left under the group's limit: the next mapping's page is
     * promised, but its two new tables can't be. */
    KCHECK_EQ(rgroup_set_memory_limit(g, gs1.committed_pages + 2), 0);
    int last_mapped = map_at(p, AREA + 32 * gib, 1, MEMORY_READ | MEMORY_WRITE,
                             MEMORY_FIXED_NOREPLACE);
    int last_touched = process_handle_fault(p, AREA + 32 * gib, true, false);
    size_t t_refused = __atomic_load_n(&p->table_pages, __ATOMIC_RELAXED);
    KCHECK_EQ(rgroup_set_memory_limit(g, 0), 0);

    for (int i = 0; i <= 32; i++)
        process_unmap_range(p, AREA + (uintptr_t)i * gib, PAGE_SIZE);
    size_t t2 = __atomic_load_n(&p->table_pages, __ATOMIC_RELAXED);
    rgroup_get_stats(g, &gs2);
    end_sleeper(p);
    struct rgroup_stats gs3;
    rgroup_get_stats(g, &gs3);
    rgroup_put(g);

    KCHECK_EQ(mapped, 32);
    KCHECK_EQ(touched, 32);
    KCHECK(t1 >= t0 + 64);                       /* a directory and a table each */
    /* The group holds the 32 pages and every table. */
    KCHECK_EQ(gs1.committed_pages, gs0.committed_pages + 32 + (t1 - t0));
    KCHECK_EQ(last_mapped, 0);
    KCHECK(u1 < u0 + 32);                       /* the tables are backed (64+ if not) */
    /* The group's limit, not the machine's RAM: -EDQUOT, so only this
     * program could be ended, never another to make room. */
    KCHECK_EQ(last_touched, -EDQUOT);
    KCHECK_EQ(t_refused, t1);                    /* the refused tables went back */
    KCHECK_EQ(t2, t0);                           /* unmapped: all given back */
    KCHECK_EQ(gs2.committed_pages, gs0.committed_pages);
    KCHECK_EQ(gs3.committed_pages, 0);           /* the program ended: nothing left */
}
