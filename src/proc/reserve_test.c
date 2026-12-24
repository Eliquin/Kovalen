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
 * reserved page RAM without a promise.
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
    KCHECK_EQ(machine_committed(), m0);

    /* Committed pages still mapped at the end go back with the process. */
    KCHECK_EQ(map_at(p, AREA, GIB_PAGES, MEMORY_NONE, MEMORY_FIXED_NOREPLACE), 0);
    KCHECK_EQ(process_protect(p, AREA, 40 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(process_handle_fault(p, AREA + 3 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(machine_committed(), m0 + 40);
    end_sleeper(p);
    uint64_t deadline = timer_deadline_ms(5000);
    while (machine_committed() > m0 - c0 && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK_EQ(machine_committed(), m0 - c0);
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

    struct rgroup_stats gs;
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, c0);
    KCHECK_EQ(rgroup_set_memory_limit(g, gs.committed_pages + 10), 0);
    KCHECK_EQ(process_protect(p, AREA, 11 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), -ENOMEM);
    KCHECK_EQ(committed(p), c0);
    KCHECK_EQ(process_handle_fault(p, AREA, true, false), -EACCES);   /* still no access */
    KCHECK_EQ(process_protect(p, AREA, 10 * PAGE_SIZE, MEMORY_READ | MEMORY_WRITE), 0);
    KCHECK_EQ(committed(p), c0 + 10);
    KCHECK_EQ(process_handle_fault(p, AREA + 9 * PAGE_SIZE, true, false), 0);
    /* Over the 10 committed and one more: refused whole; the 10 stay usable. */
    KCHECK_EQ(process_protect(p, AREA, 11 * PAGE_SIZE, MEMORY_READ), -ENOMEM);
    KCHECK_EQ(committed(p), c0 + 10);
    KCHECK_EQ(process_handle_fault(p, AREA + 9 * PAGE_SIZE, true, false), 0);
    KCHECK_EQ(process_handle_fault(p, AREA + 10 * PAGE_SIZE, false, false), -EACCES);
    rgroup_get_stats(g, &gs);
    KCHECK_EQ(gs.committed_pages, c0 + 10);
    KCHECK_EQ(rgroup_set_memory_limit(g, 0), 0);

    /* The kernel writing into a reserved page: refused, no RAM given. */
    size_t rp = private_pages(p);
    uint32_t word = 0x4b4f5641;
    KCHECK_EQ(process_write_memory(p, AREA + 100 * PAGE_SIZE, &word, sizeof word), -EFAULT);
    KCHECK_EQ(private_pages(p), rp);
    KCHECK_EQ(committed(p), c0 + 10);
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
