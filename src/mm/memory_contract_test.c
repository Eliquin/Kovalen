/*
 * memory_contract_test.c - abi/memory.h's failure contracts under stress
 * (K1711, the owner's outside review of src/abi, "ABI-02").
 *
 * memory.h promises what happens when things go wrong: a page touched
 * that is no longer mapped ends the program, the memory a mapping
 * promised goes back exactly when any part of it is unmapped, a touch
 * past the end of a file ends the program, and changes made through a
 * shared mapping that the disk refuses are kept, retried, logged and
 * never lost - the failure reported once. memory_test.c, on_touch_test.c
 * and reserve_test.c check each of these on its own, mostly one thread at
 * a time; here they are checked where they meet and race:
 *
 * memory_contract_a_page_touched_on_another_cpu_while_unmapped_ends_the_toucher
 *     A program's second thread keeps reading 16 pages (anonymous, and a
 *     shared file mapping) while its main thread unmaps them: the reader
 *     is ended by its next touch - it never reads on through a stale
 *     translation - and everything is given back (maptest
 *     unmap-under-toucher; on 4 CPUs the threads run side by side).
 * memory_contract_faults_racing_partial_unmaps_leave_nothing_behind
 *     Three threads fault every page of an area while a fourth unmaps
 *     pieces of it and maps them again as another kind (promised
 *     anonymous, promised on touch, shared file, private writable file):
 *     every fault answers 0 or -EFAULT, and at the end the program's, the
 *     group's and the machine's books are back to the page, and the
 *     file's cache is mapped by nothing (a truncation to 0 would stop the
 *     kernel on a mapping count left over).
 * memory_contract_group_charges_follow_partial_unmaps
 *     Step by step, exact: promised anonymous memory, a K640 reservation
 *     made usable in two overlapping pieces, private writable file
 *     mappings, memory promised on touch and a shared file mapping, each
 *     cut by partial unmaps (and protection changes that split them): the
 *     resource group's count moves by exactly the promised pages unmapped;
 *     a group at its limit gets room back from a partial unmap; the
 *     program's end gives the group everything back.
 * memory_contract_a_file_truncated_under_its_mapping_answers_the_faulting_reader
 *     A file mapped shared and private is truncated through another open:
 *     pages wholly past the new end leave every mapping and a fault there
 *     is -EFAULT (the program's end); the last page's tail reads zero; a
 *     private copy the program made stays its own; grown again, the pages
 *     read zero, never the old bytes. Then faulting threads race a
 *     truncating one (0 or -EFAULT only, the books exact), and a real
 *     program reading its mapping is ended by the truncation (maptest
 *     read-while-truncated).
 * memory_contract_a_failed_sync_then_the_programs_exit_keeps_the_changes
 *     A program changes a file on a disk through a shared mapping; the
 *     disk refuses writes (the block layer's failure, as block_test.c's
 *     flaky disk); its MEMORY_SYNC says -EIO and it exits. The changes
 *     are kept (the volume can't be unmounted, a file sync says -EIO, a
 *     read shows them), the log said so, and once the disk works the
 *     next sync writes them: on the disk after an unmount and mount.
 * memory_contract_a_failed_unmap_write_is_reported_once_by_the_next_sync
 *     The unmap of changed pages whose write fails still happens; the
 *     disk then works again and the system's background flush writes the
 *     kept pages - and the program's next MEMORY_SYNC still reports the
 *     unmap's failure, -EIO, once; the one after says 0 (memory.h: "the
 *     failure is reported - once - by the next MEMORY_SYNC or file sync
 *     of that file"). Found by this test: a background sync (the block
 *     layer's flusher, `sync`, another handle's close) took the report.
 *
 * The exact counts assume the KTESTs run one after another, as
 * test/ktest.c runs them. Every name has "memory_contract" in it
 * (`make test-one KTEST=memory_contract`).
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
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "sched/thread.h"
#include "sched/rgroup.h"
#include "drivers/timer.h"
#include "abi/memory.h"
#include "abi/file.h"
#include "abi/syscall.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"

/*
 * Checks that report a failure and go on: a test here has threads, a
 * program or a disk under way, which must be stopped and taken apart
 * whatever a check found (KCHECK returns at once).
 */
#define EXPECT(condition)                                                    \
    do {                                                                     \
        if (!(condition))                                                    \
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s", #condition);     \
    } while (0)

#define EXPECT_EQ(actual, expected)                                          \
    do {                                                                     \
        uint64_t expect_a = (uint64_t)(actual);                              \
        uint64_t expect_e = (uint64_t)(expected);                            \
        if (expect_a != expect_e)                                            \
            ktest_fail(ktest_ctx, __FILE__, __LINE__,                        \
                       "%s == %s\n      got 0x%lx (%ld), expected 0x%lx (%ld)", \
                       #actual, #expected, expect_a, (int64_t)expect_a,      \
                       expect_e, (int64_t)expect_e);                         \
    } while (0)

/* Test areas far above anything `spin` maps (first fit from its base),
 * 1 GiB apart. */
#define AREA(n)     (USER_MAP_END - (1ull << 36) + (uint64_t)(n) * (1ull << 30))
#define PAGES       64

/* ------------------------------------------------------------ helpers -- */

/* `spin sleep` (in `group`, or the caller's), settled: its promise stays
 * put, so the test's own changes are all that moves the counts. */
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

/* Kill p, wait for it, release it: its exit code. */
static int end_process(struct process *p)
{
    int code = 0;
    process_kill(p);
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

/* Wait (at most `ms`) for p to end on its own: its exit code, or -99999
 * if it had to be killed. Releases p. */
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

static struct process *start_as(const struct cred *cred, const char *const *argv, size_t argc)
{
    struct process *p = NULL;
    if (process_spawn_as(argv[0], argv, argc, NULL, "/", 0, cred, &p) < 0)
        return NULL;
    return p;
}

static bool file_exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

static int make_signal(const char *path)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE, &f);
    if (err == 0)
        vfs_close(f);
    return err;
}

/* Wait (at most 30 s) for `path` to appear while p runs. */
static bool wait_for_signal(struct process *p, const char *path)
{
    uint64_t deadline = timer_deadline_ms(30000);
    int early = 0;
    while (!file_exists(path) && timer_ticks() < deadline) {
        if (process_wait(p, &early, false, timer_deadline_ms(5)) == 0) {
            kprintf("memory_contract: the program ended (%d) before %s\n", early, path);
            return false;
        }
    }
    return file_exists(path);
}

static size_t committed(struct process *p)
{
    return __atomic_load_n(&p->committed_pages, __ATOMIC_RELAXED);
}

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

static uint64_t group_committed(struct rgroup *g)
{
    struct rgroup_stats st;
    rgroup_get_stats(g, &st);
    return st.committed_pages;
}

static int map_anon(struct process *p, uintptr_t address, size_t pages, uint32_t prot,
                    uint32_t extra)
{
    struct memory_map_request rq = {
        .address = address, .length = pages * PAGE_SIZE, .protection = prot,
        .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_FIXED | extra, .handle = -1,
    };
    uintptr_t at = 0;
    int err = process_map(p, &rq, NULL, 0, &at);
    return err == 0 && at != address ? -EINVAL : err;
}

static int map_file(struct process *p, uintptr_t address, size_t pages, uint32_t prot,
                    uint32_t kind, struct vfs_file *f, uint32_t rights, uint64_t first_page)
{
    struct memory_map_request rq = {
        .address = address, .length = pages * PAGE_SIZE, .protection = prot,
        .flags = kind | MEMORY_FIXED, .handle = -1, .offset = first_page * PAGE_SIZE,
    };
    uintptr_t at = 0;
    int err = process_map(p, &rq, f, rights, &at);
    return err == 0 && at != address ? -EINVAL : err;
}

/* /tmp/memory-contract: PAGES pages; page n holds byte n + 1 at its
 * start and (n * 13 + i) elsewhere. Open read+write, readable by all (the
 * programs run as an ordinary account). */
#define TEST_FILE "/tmp/memory-contract"

static uint8_t file_byte(size_t page, size_t i)
{
    return i == 0 ? (uint8_t)(page + 1) : (uint8_t)(page * 13 + i);
}

static struct vfs_file *make_test_file(void)
{
    struct vfs_file *f;
    if (vfs_open(TEST_FILE, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return NULL;
    static uint8_t page[PAGE_SIZE];
    for (size_t n = 0; n < PAGES; n++) {
        for (size_t i = 0; i < PAGE_SIZE; i++)
            page[i] = file_byte(n, i);
        if (vfs_write(f, page, PAGE_SIZE) != PAGE_SIZE) {
            vfs_close(f);
            vfs_unlink(TEST_FILE);
            return NULL;
        }
    }
    if (vfs_chmod(TEST_FILE, 0666) < 0) {
        vfs_close(f);
        vfs_unlink(TEST_FILE);
        return NULL;
    }
    return f;
}

static void drop_test_file(struct vfs_file *f)
{
    if (f != NULL)
        vfs_close(f);
    vfs_unlink(TEST_FILE);
}

/* The bytes the program sees at `va` right now, through its page tables
 * (the frame read through the kernel's direct map): false if unmapped. */
static bool page_bytes(struct process *p, uintptr_t va, const uint8_t **bytes)
{
    phys_addr_t frame;
    if (!vmm_query(p->space, va, &frame, NULL))
        return false;
    *bytes = phys_to_virt(frame);
    return true;
}

/* ----------------------------- 1. touched on one CPU, unmapped on another -- */

KTEST(memory_contract_a_page_touched_on_another_cpu_while_unmapped_ends_the_toucher)
{
    /* (Measured before the file is made: it is deleted at the end.) */
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    struct vfs_file *f = make_test_file();
    EXPECT(f != NULL);
    if (f == NULL)
        return;
    struct cred user = CRED_USER;
    const char *anon[] = { "maptest", "unmap-under-toucher" };
    const char *file[] = { "maptest", "unmap-under-toucher", TEST_FILE };
    for (int round = 0; round < 3; round++) {
        struct process *a = start_as(&user, anon, 2);
        EXPECT(a != NULL);
        if (a != NULL)
            EXPECT_EQ(finish(a, 30000), EXIT_CRASHED(14));
        struct process *b = start_as(&user, file, 3);
        EXPECT(b != NULL);
        if (b != NULL)
            EXPECT_EQ(finish(b, 30000), EXIT_CRASHED(14));
    }
    drop_test_file(f);
    EXPECT(mem_settle_like(&before, 10000, &after));
    EXPECT_EQ(after.comparable_pages, before.comparable_pages);
    EXPECT_EQ(after.heap_allocations, before.heap_allocations);
}

/* --------------------------------------- 2. faults racing partial unmaps -- */

struct racer {
    struct process *p;
    int             seed;
    bool            stop;           /* __atomic */
    uint64_t        faults;         /* answered 0 */
    uint64_t        refused;        /* answered -EFAULT: nothing mapped there */
    uint64_t        bad;            /* any other answer */
    int             last_bad;
};

static int fault_racer(void *argument)
{
    struct racer *r = argument;
    uint32_t x = (uint32_t)r->seed * 2654435761u + 1;
    while (!__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE)) {
        x = x * 1103515245u + 12345u;
        size_t page = (x >> 8) % PAGES;
        bool write = (x >> 20) & 1;
        int err = process_handle_fault(r->p, AREA(0) + page * PAGE_SIZE, write, false);
        if (err == 0)
            r->faults++;
        else if (err == -EFAULT)
            r->refused++;
        else {
            r->bad++;
            r->last_bad = err;
        }
    }
    return 0;
}

/* Map [first, first + pages) of AREA(0) again as kind `kind` (0-3). */
static int map_again(struct process *p, struct vfs_file *f, size_t first, size_t pages, int kind)
{
    uintptr_t at = AREA(0) + first * PAGE_SIZE;
    uint32_t rw = MEMORY_READ | MEMORY_WRITE;
    switch (kind) {
    case 0:
        return map_anon(p, at, pages, rw, 0);
    case 1:
        return map_anon(p, at, pages, rw, MEMORY_ON_TOUCH);
    case 2:
        return map_file(p, at, pages, rw, MEMORY_SHARED, f, RIGHT_READ | RIGHT_WRITE, first);
    default:
        return map_file(p, at, pages, rw, MEMORY_PRIVATE, f, RIGHT_READ, first);
    }
}

KTEST(memory_contract_faults_racing_partial_unmaps_leave_nothing_behind)
{
    struct vfs_file *f = make_test_file();
    EXPECT(f != NULL);
    struct rgroup *g = rgroup_create("ktmemcontract");
    EXPECT(g != NULL);
    struct process *p = f != NULL && g != NULL ? sleeper(g) : NULL;
    EXPECT(p != NULL);
    if (p == NULL) {
        drop_test_file(f);
        if (g != NULL)
            rgroup_put(g);
        return;
    }
    size_t c0 = committed(p), t0 = tables(p);
    size_t private0 = __atomic_load_n(&p->private_pages, __ATOMIC_RELAXED);
    size_t mapped0 = __atomic_load_n(&p->mapped_pages, __ATOMIC_RELAXED);
    size_t reserved0 = p->reserved_pages;
    uint64_t m0 = machine_committed(), g0 = group_committed(g);

    int bad_changes = 0;
    if (map_again(p, f, 0, PAGES, 0) != 0)
        bad_changes++;
    struct racer racers[3];
    struct thread *t[3];
    for (int i = 0; i < 3; i++) {
        racers[i] = (struct racer){ .p = p, .seed = i + 1 };
        t[i] = thread_create("memory contract racer", fault_racer, &racers[i]);
    }
    uint32_t x = 7;
    for (int round = 0; round < 400; round++) {
        x = x * 1103515245u + 12345u;
        size_t first = (x >> 8) % (PAGES - 1);
        size_t pages = 1 + (x >> 16) % (PAGES - first);
        if (process_unmap_range(p, AREA(0) + first * PAGE_SIZE, pages * PAGE_SIZE) != 0)
            bad_changes++;
        if (map_again(p, f, first, pages, round % 4) != 0)
            bad_changes++;
        if (round % 50 == 49)
            thread_yield();
    }
    for (int i = 0; i < 3; i++)
        __atomic_store_n(&racers[i].stop, true, __ATOMIC_RELEASE);
    uint64_t faults = 0, refused = 0, bad = 0;
    for (int i = 0; i < 3; i++) {
        EXPECT(t[i] != NULL);
        if (t[i] != NULL)
            thread_join(t[i]);
        faults += racers[i].faults;
        refused += racers[i].refused;
        bad += racers[i].bad;
        if (racers[i].bad > 0)
            kprintf("memory_contract: racer %d: %lu faults answered %d\n", i,
                    (unsigned long)racers[i].bad, racers[i].last_bad);
    }
    kprintf("memory_contract: %lu faults, %lu refused, racing 400 unmaps and maps\n",
            (unsigned long)faults, (unsigned long)refused);
    EXPECT_EQ(bad_changes, 0);
    EXPECT_EQ(bad, 0);
    EXPECT(faults > 0);
    /* Everything unmapped: the books are where they started. */
    EXPECT_EQ(process_unmap_range(p, AREA(0), PAGES * PAGE_SIZE), 0);
    EXPECT_EQ(committed(p), c0);
    EXPECT_EQ(p->touch_committed_pages, 0);
    EXPECT_EQ(__atomic_load_n(&p->private_pages, __ATOMIC_RELAXED), private0);
    EXPECT_EQ(__atomic_load_n(&p->mapped_pages, __ATOMIC_RELAXED), mapped0);
    EXPECT_EQ(p->reserved_pages, reserved0);
    EXPECT_EQ(machine_committed(), m0 + (tables(p) - t0));
    EXPECT_EQ(group_committed(g), g0 + (tables(p) - t0));
    /* No cache page is still counted as mapped: truncation walks every
     * page's mappings and stops the kernel on a count left over. */
    EXPECT_EQ(vfs_truncate(f, 0), 0);
    end_process(p);
    drop_test_file(f);
    uint64_t deadline = timer_deadline_ms(2000);
    while (group_committed(g) != 0 && timer_ticks() < deadline)
        thread_sleep_ms(5);
    EXPECT_EQ(group_committed(g), 0);
    rgroup_put(g);
}

/* ----------------------------------- 3. group charges and partial unmaps -- */

/* The program's promise moved by `expect` pages since the start, and the
 * group's and the machine's by the same plus the page tables made since. */
struct books {
    struct process *p;
    struct rgroup  *g;
    size_t          c0, t0;
    uint64_t        g0, m0;
};

static bool books_moved(const struct books *b, int64_t expect, int line)
{
    int64_t own = (int64_t)committed(b->p) - (int64_t)b->c0;
    int64_t new_tables = (int64_t)tables(b->p) - (int64_t)b->t0;
    int64_t group = (int64_t)group_committed(b->g) - (int64_t)b->g0 - new_tables;
    int64_t machine = (int64_t)machine_committed() - (int64_t)b->m0 - new_tables;
    if (own == expect && group == expect && machine == expect)
        return true;
    kprintf("memory_contract: line %d: promised %ld, the group %ld, the machine %ld; "
            "expected %ld\n", line, (long)own, (long)group, (long)machine, (long)expect);
    return false;
}

#define MOVED(b, n) EXPECT(books_moved((b), (n), __LINE__))

KTEST(memory_contract_group_charges_follow_partial_unmaps)
{
    struct vfs_file *f = make_test_file();
    EXPECT(f != NULL);
    struct rgroup *g = rgroup_create("ktmemcharges");
    EXPECT(g != NULL);
    struct process *p = f != NULL && g != NULL ? sleeper(g) : NULL;
    EXPECT(p != NULL);
    if (p == NULL) {
        drop_test_file(f);
        if (g != NULL)
            rgroup_put(g);
        return;
    }
    struct books b = { p, g, committed(p), tables(p), group_committed(g), machine_committed() };
    uint32_t rw = MEMORY_READ | MEMORY_WRITE;
    const uintptr_t A = AREA(0), R = AREA(1), F = AREA(2), O = AREA(3), S = AREA(4);
#define PG(n) ((uintptr_t)(n) * PAGE_SIZE)

    /* Promised anonymous memory, cut from the middle and both ends, split
     * by a protection change (pages made MEMORY_NONE stay promised), then
     * cut across the split. Touched pages change nothing. */
    EXPECT_EQ(map_anon(p, A, 64, rw, 0), 0);
    MOVED(&b, 64);
    for (size_t i = 0; i < 64; i += 3)
        EXPECT_EQ(process_handle_fault(p, A + PG(i), true, false), 0);
    MOVED(&b, 64);
    EXPECT_EQ(process_unmap_range(p, A + PG(16), PG(16)), 0);
    MOVED(&b, 48);
    EXPECT_EQ(process_unmap_range(p, A, PG(8)), 0);
    EXPECT_EQ(process_unmap_range(p, A + PG(56), PG(8)), 0);
    MOVED(&b, 32);
    EXPECT_EQ(process_protect(p, A + PG(40), PG(8), MEMORY_NONE), 0);
    MOVED(&b, 32);
    EXPECT_EQ(process_unmap_range(p, A + PG(36), PG(8)), 0);       /* across the split */
    MOVED(&b, 24);
    /* Unmapping where nothing is mapped (inside the holes) is fine. */
    EXPECT_EQ(process_unmap_range(p, A + PG(16), PG(16)), 0);
    MOVED(&b, 24);

    /* A reservation (K640: MEMORY_NONE, promised when made usable), made
     * usable in two overlapping pieces, cut across charged and uncharged
     * parts. */
    EXPECT_EQ(map_anon(p, R, 64, MEMORY_NONE, 0), 0);
    MOVED(&b, 24);
    EXPECT_EQ(process_protect(p, R + PG(8), PG(16), rw), 0);        /* [8, 24) */
    MOVED(&b, 24 + 16);
    EXPECT_EQ(process_protect(p, R + PG(20), PG(20), rw), 0);       /* [20, 40): 16 new */
    MOVED(&b, 24 + 32);
    EXPECT_EQ(process_unmap_range(p, R, PG(16)), 0);                /* [8, 16) charged */
    MOVED(&b, 24 + 24);
    EXPECT_EQ(process_unmap_range(p, R + PG(30), PG(34)), 0);       /* [30, 40) charged */
    MOVED(&b, 24 + 14);

    /* Private file mappings: writable ones are promised (their copies
     * will need RAM), read-only ones when made writable. */
    EXPECT_EQ(map_file(p, F, 16, rw, MEMORY_PRIVATE, f, RIGHT_READ, 0), 0);
    MOVED(&b, 38 + 16);
    EXPECT_EQ(process_handle_fault(p, F + PG(5), true, false), 0);  /* a copy */
    EXPECT_EQ(process_unmap_range(p, F + PG(4), PG(4)), 0);
    MOVED(&b, 38 + 12);
    EXPECT_EQ(process_protect(p, F + PG(10), PG(2), MEMORY_READ), 0);  /* stays promised */
    MOVED(&b, 38 + 12);
    EXPECT_EQ(map_file(p, F + PG(32), 16, MEMORY_READ, MEMORY_PRIVATE, f, RIGHT_READ, 0), 0);
    MOVED(&b, 50);
    EXPECT_EQ(process_protect(p, F + PG(32), PG(4), rw), 0);
    MOVED(&b, 54);
    EXPECT_EQ(process_unmap_range(p, F + PG(34), PG(4)), 0);        /* 2 promised, 2 not */
    MOVED(&b, 52);

    /* Promised on touch: only touched pages, and an unmap gives back
     * exactly the touched ones it covers. */
    EXPECT_EQ(map_anon(p, O, 32, rw, MEMORY_ON_TOUCH), 0);
    MOVED(&b, 52);
    for (size_t i = 0; i < 10; i++)
        EXPECT_EQ(process_handle_fault(p, O + PG(i), i & 1, false), 0);
    MOVED(&b, 62);
    EXPECT_EQ(process_unmap_range(p, O + PG(5), PG(15)), 0);        /* 5 touched */
    MOVED(&b, 57);

    /* A shared file mapping promises nothing; cutting it changes nothing. */
    EXPECT_EQ(map_file(p, S, 16, rw, MEMORY_SHARED, f, RIGHT_READ | RIGHT_WRITE, 0), 0);
    EXPECT_EQ(process_handle_fault(p, S + PG(3), true, false), 0);
    EXPECT_EQ(process_unmap_range(p, S + PG(2), PG(4)), 0);
    MOVED(&b, 57);

    /* One unmap over everything of every kind gives back all of it. */
    EXPECT_EQ(process_unmap_range(p, A, AREA(5) - A), 0);
    MOVED(&b, 0);

    /* A group at its limit: a partial unmap's pages are room again. */
    uint64_t now = group_committed(g);
    EXPECT_EQ(rgroup_set_memory_limit(g, now + 24), 0);
    EXPECT_EQ(map_anon(p, A, 16, rw, 0), 0);
    EXPECT_EQ(map_anon(p, A + PG(32), 16, rw, 0), -ENOMEM);        /* 32 > 24 */
    EXPECT_EQ(process_unmap_range(p, A + PG(4), PG(8)), 0);
    EXPECT_EQ(map_anon(p, A + PG(32), 16, rw, 0), 0);              /* exactly 24 */
    EXPECT_EQ(map_anon(p, A + PG(48), 1, rw, 0), -ENOMEM);
    MOVED(&b, 24);
    EXPECT_EQ(rgroup_set_memory_limit(g, 0), 0);
#undef PG

    /* Its end gives the group all of it back. */
    end_process(p);
    uint64_t deadline = timer_deadline_ms(2000);
    while (group_committed(g) != 0 && timer_ticks() < deadline)
        thread_sleep_ms(5);
    EXPECT_EQ(group_committed(g), 0);
    drop_test_file(f);
    rgroup_put(g);
}

/* ------------------------------------ 4. truncated under its mapping -- */

struct truncate_race {
    struct process  *p;
    struct vfs_file *f;
    bool             stop;          /* __atomic */
    uint64_t         faults, refused, bad;
    int              last_bad;
    int              truncate_errors;
};

static int truncate_faulter(void *argument)
{
    struct truncate_race *r = argument;
    uint32_t x = 99;
    while (!__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE)) {
        x = x * 1103515245u + 12345u;
        size_t page = (x >> 8) % PAGES;
        /* The shared mapping at AREA(0), the private one at AREA(1). */
        uintptr_t base = (x >> 20) & 1 ? AREA(1) : AREA(0);
        int err = process_handle_fault(r->p, base + page * PAGE_SIZE, (x >> 21) & 1, false);
        if (err == 0)
            r->faults++;
        else if (err == -EFAULT)
            r->refused++;
        else {
            r->bad++;
            r->last_bad = err;
        }
    }
    return 0;
}

static int truncater(void *argument)
{
    struct truncate_race *r = argument;
    struct vfs_file *other;         /* "another program": its own open */
    if (vfs_open(TEST_FILE, FILE_READ | FILE_WRITE, &other) < 0) {
        r->truncate_errors++;
        return 0;
    }
    uint32_t x = 3;
    for (int round = 0; round < 300; round++) {
        x = x * 1103515245u + 12345u;
        uint64_t size = (uint64_t)((x >> 8) % (PAGES * PAGE_SIZE));
        if (vfs_truncate(other, size) != 0 || vfs_truncate(other, PAGES * PAGE_SIZE) != 0)
            r->truncate_errors++;
    }
    vfs_close(other);
    return 0;
}

KTEST(memory_contract_a_file_truncated_under_its_mapping_answers_the_faulting_reader)
{
    struct vfs_file *f = make_test_file();
    EXPECT(f != NULL);
    struct process *p = f != NULL ? sleeper(NULL) : NULL;
    EXPECT(p != NULL);
    if (p == NULL) {
        drop_test_file(f);
        return;
    }
    size_t c0 = committed(p);
    size_t private0 = __atomic_load_n(&p->private_pages, __ATOMIC_RELAXED);
    size_t mapped0 = __atomic_load_n(&p->mapped_pages, __ATOMIC_RELAXED);
    uint32_t rw = MEMORY_READ | MEMORY_WRITE;
    const uintptr_t S = AREA(0), P = AREA(1);
    EXPECT_EQ(map_file(p, S, PAGES, rw, MEMORY_SHARED, f, RIGHT_READ | RIGHT_WRITE, 0), 0);
    EXPECT_EQ(map_file(p, P, PAGES, rw, MEMORY_PRIVATE, f, RIGHT_READ, 0), 0);
    for (size_t i = 0; i < PAGES; i++) {
        EXPECT_EQ(process_handle_fault(p, S + i * PAGE_SIZE, false, false), 0);
        EXPECT_EQ(process_handle_fault(p, P + i * PAGE_SIZE, false, false), 0);
    }
    /* The program's own copies of two pages, one of them past the end to
     * come. */
    EXPECT_EQ(process_handle_fault(p, P + 2 * PAGE_SIZE, true, false), 0);
    EXPECT_EQ(process_handle_fault(p, P + 40 * PAGE_SIZE, true, false), 0);

    /* Another open truncates it to 4 pages and 100 bytes. */
    struct vfs_file *other = NULL;
    EXPECT_EQ(vfs_open(TEST_FILE, FILE_READ | FILE_WRITE, &other), 0);
    const uint64_t cut = 4 * PAGE_SIZE + 100;
    EXPECT_EQ(other != NULL ? vfs_truncate(other, cut) : -1, 0);

    const uint8_t *bytes = NULL;
    size_t still_mapped = 0, faults_refused = 0;
    for (size_t i = 5; i < PAGES; i++) {
        /* Past the end: gone from both mappings (but the private copy),
         * and a touch is refused - the program's end. */
        still_mapped += page_bytes(p, S + i * PAGE_SIZE, &bytes);
        if (i != 40)
            still_mapped += page_bytes(p, P + i * PAGE_SIZE, &bytes);
        faults_refused += process_handle_fault(p, S + i * PAGE_SIZE, false, false) == -EFAULT;
        faults_refused += process_handle_fault(p, S + i * PAGE_SIZE, true, false) == -EFAULT;
        if (i != 40) {
            faults_refused += process_handle_fault(p, P + i * PAGE_SIZE, false, false) == -EFAULT;
            faults_refused += process_handle_fault(p, P + i * PAGE_SIZE, true, false) == -EFAULT;
        }
    }
    EXPECT_EQ(still_mapped, 0);
    EXPECT_EQ(faults_refused, 2 * (PAGES - 5) + 2 * (PAGES - 6));
    /* The last page stays, its tail zero (through the shared mapping). */
    EXPECT_EQ(process_handle_fault(p, S + 4 * PAGE_SIZE, false, false), 0);
    bool tail_zero = page_bytes(p, S + 4 * PAGE_SIZE, &bytes);
    for (size_t i = 0; tail_zero && i < PAGE_SIZE; i++)
        tail_zero = bytes[i] == (i < 100 ? file_byte(4, i) : 0);
    EXPECT(tail_zero);
    /* Pages inside the file are untouched. */
    bool head_right = page_bytes(p, S + 1 * PAGE_SIZE, &bytes) && bytes[0] == file_byte(1, 0) &&
                      bytes[77] == file_byte(1, 77);
    EXPECT(head_right);
    /* The private copy past the end is the program's own, as it was. */
    bool copy_kept = page_bytes(p, P + 40 * PAGE_SIZE, &bytes) && bytes[0] == file_byte(40, 0);
    EXPECT(copy_kept);

    /* Grown again: the pages read zero, not the bytes that were there. */
    EXPECT_EQ(other != NULL ? vfs_truncate(other, PAGES * PAGE_SIZE) : -1, 0);
    EXPECT_EQ(process_handle_fault(p, S + 30 * PAGE_SIZE, false, false), 0);
    bool zero = page_bytes(p, S + 30 * PAGE_SIZE, &bytes);
    for (size_t i = 0; zero && i < PAGE_SIZE; i++)
        zero = bytes[i] == 0;
    EXPECT(zero);
    EXPECT_EQ(process_handle_fault(p, P + 31 * PAGE_SIZE, false, false), 0);
    zero = page_bytes(p, P + 31 * PAGE_SIZE, &bytes);
    for (size_t i = 0; zero && i < PAGE_SIZE; i++)
        zero = bytes[i] == 0;
    EXPECT(zero);
    if (other != NULL)
        vfs_close(other);

    /* Faulting threads race a truncating one. */
    struct truncate_race race = { .p = p, .f = f };
    struct thread *faulters[2], *cutter;
    for (int i = 0; i < 2; i++)
        faulters[i] = thread_create("memory contract faulter", truncate_faulter, &race);
    cutter = thread_create("memory contract truncater", truncater, &race);
    EXPECT(cutter != NULL);
    if (cutter != NULL)
        thread_join(cutter);
    __atomic_store_n(&race.stop, true, __ATOMIC_RELEASE);
    for (int i = 0; i < 2; i++) {
        EXPECT(faulters[i] != NULL);
        if (faulters[i] != NULL)
            thread_join(faulters[i]);
    }
    kprintf("memory_contract: %lu faults, %lu refused, racing 300 truncations\n",
            (unsigned long)race.faults, (unsigned long)race.refused);
    if (race.bad > 0)
        kprintf("memory_contract: %lu faults answered %d\n", (unsigned long)race.bad,
                race.last_bad);
    EXPECT_EQ(race.bad, 0);
    EXPECT_EQ(race.truncate_errors, 0);
    EXPECT(race.faults > 0);
    EXPECT_EQ(process_unmap_range(p, S, AREA(2) - S), 0);
    EXPECT_EQ(committed(p), c0);
    EXPECT_EQ(__atomic_load_n(&p->private_pages, __ATOMIC_RELAXED), private0);
    EXPECT_EQ(__atomic_load_n(&p->mapped_pages, __ATOMIC_RELAXED), mapped0);
    EXPECT_EQ(vfs_truncate(f, 0), 0);       /* (no mapping count left over) */
    end_process(p);
    drop_test_file(f);

    /* A real program reading its mapping: the truncation ends it. */
    f = make_test_file();
    EXPECT(f != NULL);
    if (f == NULL)
        return;
    const char *ready = "/tmp/memory-contract-ready";
    vfs_unlink(ready);
    struct cred user = CRED_USER;
    const char *argv[] = { "maptest", "read-while-truncated", TEST_FILE, "64", ready };
    struct process *reader = start_as(&user, argv, 5);
    EXPECT(reader != NULL);
    if (reader != NULL) {
        bool reading = wait_for_signal(reader, ready);
        EXPECT(reading);
        EXPECT_EQ(vfs_truncate(f, 4 * PAGE_SIZE), 0);
        EXPECT_EQ(finish(reader, 10000), EXIT_CRASHED(14));
    }
    vfs_unlink(ready);
    drop_test_file(f);
}

/* --------------------------------- 5, 6. a disk that refuses the writes -- */

/*
 * A FAT32 RAM disk whose writes fail on demand: the RAM disk's ops with
 * `write` swapped, as block_test.c's flaky disk and fs/vfs_test.c do. The
 * block layer then quarantines the blocks and holds the disk read-only
 * (block/block.h, WHEN WRITES FAIL), so every write-back through the file
 * system fails - until block_retry_failed, once the disk works again.
 */
#define MC_SECTORS (40u * 2048)                 /* 40 MiB: FAT32's smallest is ~33 */
#define MC_MOUNT   "/tmp/ktmemc"
#define MC_FILE    MC_MOUNT "/MAPPED.BIN"
#define MC_PAGES   8

static struct block_device *mc_disk;
static const struct block_ops *mc_ram_ops;
static struct block_ops mc_ops;
static bool mc_fail;                            /* __atomic */

static int mc_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    if (__atomic_load_n(&mc_fail, __ATOMIC_ACQUIRE))
        return -EIO;
    return mc_ram_ops->write(dev, lba, count, buffer);
}

static void mc_teardown(void)
{
    if (mc_disk == NULL)
        return;
    __atomic_store_n(&mc_fail, false, __ATOMIC_RELEASE);
    block_retry_failed(mc_disk);
    vfs_discard_kept_changes(MC_MOUNT, "the test ended");
    storage_unmount(MC_MOUNT);
    vfs_rmdir(MC_MOUNT);
    int err = block_unregister(mc_disk);
    if (err < 0) {
        /* Still in use (a failed test's program holds its file): leave it
         * registered - a RAM disk freed under its users would be worse. */
        kprintf("memory_contract: the test disk could not be taken away (%d); it stays\n",
                err);
        mc_disk = NULL;
        return;
    }
    mc_disk->ops = mc_ram_ops;
    ramdisk_destroy(mc_disk);
    mc_disk = NULL;
}

/* The disk, formatted and mounted, with MC_FILE: MC_PAGES pages of 0x11. */
static int mc_setup(void)
{
    if (mc_disk != NULL)
        mc_teardown();
    __atomic_store_n(&mc_fail, false, __ATOMIC_RELEASE);
    mc_disk = ramdisk_create("ktmemc", MC_SECTORS);
    if (mc_disk == NULL)
        return -ENOMEM;
    mc_ram_ops = mc_disk->ops;
    mc_ops = *mc_ram_ops;
    mc_ops.write = mc_write;
    mc_disk->ops = &mc_ops;
    mc_disk->ejected = true;                    /* mounted only by hand, here */
    int err = block_register(mc_disk);
    if (err < 0) {
        mc_disk->ops = mc_ram_ops;
        ramdisk_destroy(mc_disk);
        mc_disk = NULL;
        return err;
    }
    err = fat_format(mc_disk, "KTMEMC");
    if (err == 0)
        err = storage_mount(mc_disk, MC_MOUNT, NULL);
    if (err == 0) {
        static uint8_t data[MC_PAGES * PAGE_SIZE];
        memset(data, 0x11, sizeof data);
        struct vfs_file *f;
        err = vfs_open(MC_FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
        if (err == 0) {
            if (vfs_write(f, data, sizeof data) != (long)sizeof data)
                err = -EIO;
            vfs_close(f);
        }
    }
    if (err == 0)
        err = vfs_sync_path(MC_MOUNT);
    return err;
}

/* The disk refuses writes from now on, and the block layer holds it
 * read-only: a write and a sync to make it notice. */
static int mc_break(void)
{
    __atomic_store_n(&mc_fail, true, __ATOMIC_RELEASE);
    struct vfs_file *f;
    int err = vfs_open(MC_MOUNT "/BREAK.TXT", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        vfs_write(f, "x", 1);
        vfs_close(f);
    }
    vfs_sync_path(MC_MOUNT);                    /* (fails: that is the point) */
    return mc_disk->read_only ? 0 : -EINVAL;
}

static void mc_heal(void)
{
    __atomic_store_n(&mc_fail, false, __ATOMIC_RELEASE);
    block_retry_failed(mc_disk);
}

/* What the file holds (through the cache, or the disk after a remount):
 * every page as the program wrote it (page n all 0xC0 + n)? */
static bool mc_holds_program_bytes(void)
{
    static uint8_t page[PAGE_SIZE];
    struct vfs_file *f;
    if (vfs_open(MC_FILE, FILE_READ, &f) < 0)
        return false;
    bool right = true;
    for (size_t n = 0; n < MC_PAGES && right; n++) {
        right = vfs_pread(f, n * PAGE_SIZE, page, PAGE_SIZE) == PAGE_SIZE;
        for (size_t i = 0; right && i < PAGE_SIZE; i++)
            right = page[i] == (uint8_t)(0xC0 + n);
    }
    vfs_close(f);
    return right;
}

static int mc_remount(void)
{
    int err = storage_unmount(MC_MOUNT);
    if (err == 0)
        err = storage_mount(mc_disk, MC_MOUNT, NULL);
    return err;
}

static bool log_says(uint64_t position, const char *text)
{
    static char buffer[8192];
    size_t n = klog_stream_read(&position, buffer, sizeof buffer - 1, NULL);
    buffer[n] = '\0';
    return strstr(buffer, text) != NULL;
}

#define MC_GO       "/tmp/memory-contract-go"
#define MC_BROKEN   "/tmp/memory-contract-broken"
#define MC_UNMAPPED "/tmp/memory-contract-unmapped"
#define MC_HEALED   "/tmp/memory-contract-healed"

static void mc_signals_clear(void)
{
    vfs_unlink(MC_GO);
    vfs_unlink(MC_BROKEN);
    vfs_unlink(MC_UNMAPPED);
    vfs_unlink(MC_HEALED);
}

KTEST(memory_contract_a_failed_sync_then_the_programs_exit_keeps_the_changes)
{
    int set_up = mc_setup();
    EXPECT_EQ(set_up, 0);
    if (set_up != 0) {
        mc_teardown();
        return;
    }
    mc_signals_clear();
    struct filesystem *fs = vfs_mounted_at(MC_MOUNT);      /* (compared only) */
    struct cred root = CRED_ROOT;                          /* (FAT: root's files) */
    const char *argv[] = { "maptest", "sync-fails-exit", MC_FILE, "8", MC_GO, MC_BROKEN };
    struct process *p = start_as(&root, argv, 6);
    EXPECT(p != NULL);
    bool changed = p != NULL && wait_for_signal(p, MC_GO);
    EXPECT(changed);
    uint64_t position = klog_stream_position();
    EXPECT_EQ(mc_break(), 0);
    EXPECT_EQ(make_signal(MC_BROKEN), 0);
    /* Its MEMORY_SYNC said -EIO (else it exits 5), and it exited. */
    EXPECT_EQ(p != NULL ? finish(p, 30000) : -1, 0);

    /* Kept: every changed page, and the log said so. (An ended program
     * is taken apart a moment after its wait returns.) */
    uint64_t deadline = timer_deadline_ms(5000);
    while (page_cache_kept_pages(fs) != MC_PAGES && timer_ticks() < deadline)
        thread_sleep_ms(5);
    EXPECT_EQ(page_cache_kept_pages(fs), MC_PAGES);
    EXPECT(log_says(position, MC_FILE ": changes made through a mapping could not be written"));
    EXPECT(mc_holds_program_bytes());                       /* a read shows them */
    struct vfs_file *f = NULL;
    EXPECT_EQ(vfs_open(MC_FILE, FILE_READ, &f), 0);
    EXPECT_EQ(f != NULL ? vfs_file_sync(f) : 0, -EIO);      /* retried, still refused */
    if (f != NULL)
        vfs_close(f);
    EXPECT_EQ(vfs_sync_all(), -EIO);
    EXPECT_EQ(page_cache_kept_pages(fs), MC_PAGES);
    EXPECT_EQ(vfs_unmount(MC_MOUNT), -EBUSY);               /* the volume stays */

    /* The disk works again: the next sync writes them, and they are on
     * the disk. */
    mc_heal();
    EXPECT_EQ(vfs_sync_all(), 0);
    EXPECT_EQ(page_cache_kept_pages(NULL), 0);
    EXPECT_EQ(mc_remount(), 0);
    EXPECT(mc_holds_program_bytes());
    mc_signals_clear();
    mc_teardown();
}

KTEST(memory_contract_a_failed_unmap_write_is_reported_once_by_the_next_sync)
{
    int set_up = mc_setup();
    EXPECT_EQ(set_up, 0);
    if (set_up != 0) {
        mc_teardown();
        return;
    }
    mc_signals_clear();
    struct cred root = CRED_ROOT;
    const char *argv[] = { "maptest", "sync-fails-unmap", MC_FILE, "8", MC_GO, MC_BROKEN,
                           MC_UNMAPPED, MC_HEALED };
    struct process *p = start_as(&root, argv, 8);
    EXPECT(p != NULL);
    bool changed = p != NULL && wait_for_signal(p, MC_GO);
    EXPECT(changed);
    EXPECT_EQ(mc_break(), 0);
    EXPECT_EQ(make_signal(MC_BROKEN), 0);
    /* It synced (-EIO) and unmapped the first half: the unmap happened,
     * its pages' write failed, they are kept in the cache. */
    bool unmapped = p != NULL && wait_for_signal(p, MC_UNMAPPED);
    EXPECT(unmapped);
    struct vfs_file *f = NULL;
    EXPECT_EQ(vfs_open(MC_FILE, FILE_READ, &f), 0);
    EXPECT(f == NULL || page_cache_dirty_pages_for_tests(f) >= MC_PAGES / 2);
    /* The disk works again, and the system's background flush (the block
     * layer's sync hook) writes what is kept - before the program asks. */
    mc_heal();
    EXPECT_EQ(vfs_sync_background(), 0);
    EXPECT(f == NULL || page_cache_dirty_pages_for_tests(f) == 0);
    if (f != NULL)
        vfs_close(f);
    EXPECT_EQ(make_signal(MC_HEALED), 0);
    /* Its next MEMORY_SYNC said -EIO and the one after 0 (else exit 7). */
    EXPECT_EQ(p != NULL ? finish(p, 30000) : -1, 0);
    EXPECT_EQ(mc_remount(), 0);
    EXPECT(mc_holds_program_bytes());
    mc_signals_clear();
    mc_teardown();
}
