/*
 * memory_bench.c - benchmarks of a program's memory as the kernel handles
 * it (src/test/kbench.h; `make bench KBENCH=mm` runs them with the other
 * mm suites).
 *
 *   mm.fault    the costs the audit of src/mm (docs/audit, MM-5, MM-7,
 *               MM-8) found on paths every program takes:
 *     anon_write_fault          one page fault on fresh private memory
 *                               (a frame taken, zeroed, mapped; MM-5 put
 *                               a lock of every CPU's page stash on it)
 *     unmap_1gib_one_page       unmapping a 1 GiB reservation with one
 *                               page in it (MM-7: the walk cost the
 *                               size, not what is present)
 *     anon_fault_N_threads      page faults per second of N threads of
 *                               ONE program, each in its own memory
 *                               (K831: before it, the program's one
 *                               memory lock let one fault in at a time)
 *     file_walk_cold            a 64-page file mapped and read through
 *                               in order, nothing of it cached (the
 *                               cache emptied first, which each sample
 *                               pays too): K832's read-ahead
 *     file_walk_cached          the same, every page cached (a second
 *                               mapping, read through once, keeps the
 *                               cache alive, as another program using a
 *                               library does): K832's fault-around (one
 *                               fault per 16 pages)
 *     file_map_unmap            the walk's map and unmap alone, nothing
 *                               touched: what the two walks cost besides
 *                               their faults
 *     largest_free_run          the "largest free run" any program can
 *                               ask for through STATS_MEMORY (MM-8: a
 *                               bit-by-bit scan with interrupts off)
 *
 * They run against a sleeping `spin` program, as the reserve tests do,
 * and leave memory as they found it.
 */
#include <stdint.h>
#include "test/kbench.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "abi/memory.h"
#include "proc/shm.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "fs/vfs.h"
#include "mm/page_cache.h"
#include "abi/file.h"

/* Far above anything `spin` maps (first fit from its base). */
#define AREA         (USER_MAP_END - (1ull << 37))
#define GIB_PAGES    262144ull
#define FAULT_BATCH  256u

static struct process *sleeper(void)
{
    const char *argv[] = { "spin", "sleep" };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    if (process_spawn_grouped("spin", argv, 2, NULL, "/", 0, &user, NULL, NULL, NULL, &p) < 0)
        return NULL;
    thread_sleep_ms(200);                   /* settled: its own start is done */
    return p;
}

static int map_at(struct process *p, uintptr_t address, size_t pages, uint32_t prot)
{
    struct memory_map_request rq = {
        .address = address, .length = pages * PAGE_SIZE, .protection = prot,
        .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_FIXED_NOREPLACE, .handle = -1,
    };
    uintptr_t at = 0;
    int err = process_map(p, &rq, NULL, 0, &at);
    return err == 0 && at != address ? -EINVAL : err;
}

struct fault_bench {
    struct process *p;
    int error;                              /* the first failure, kept */
};

static void keep_error(struct fault_bench *b, int err)
{
    if (err < 0 && b->error == 0)
        b->error = err;
}

/* n faults, in batches of FAULT_BATCH pages mapped, touched, unmapped
 * (the map and unmap are 1/256 of each operation). */
static void anon_write_fault(void *arg, uint64_t n)
{
    struct fault_bench *b = arg;
    while (n > 0) {
        uint64_t pages = n < FAULT_BATCH ? n : FAULT_BATCH;
        int err = map_at(b->p, AREA, pages, MEMORY_READ | MEMORY_WRITE);
        keep_error(b, err);
        if (err < 0)
            return;
        for (uint64_t i = 0; i < pages; i++)
            keep_error(b, process_handle_fault(b->p, AREA + i * PAGE_SIZE, true, false));
        keep_error(b, process_unmap_range(b->p, AREA, pages * PAGE_SIZE));
        n -= pages;
    }
}

/* A 1 GiB reservation (no access, nothing promised), one page in it made
 * usable and touched, then the whole range unmapped: the walk the audit
 * measured. */
static void unmap_1gib_one_page(void *arg, uint64_t n)
{
    struct fault_bench *b = arg;
    for (uint64_t i = 0; i < n; i++) {
        int err = map_at(b->p, AREA, GIB_PAGES, MEMORY_NONE);
        keep_error(b, err);
        if (err < 0)
            return;
        uintptr_t page = AREA + (GIB_PAGES / 2) * PAGE_SIZE;
        keep_error(b, process_protect(b->p, page, PAGE_SIZE, MEMORY_READ | MEMORY_WRITE));
        keep_error(b, process_handle_fault(b->p, page, true, false));
        keep_error(b, process_unmap_range(b->p, AREA, GIB_PAGES * PAGE_SIZE));
    }
}

/* One thread's share of anon_fault_N_threads: its own 1 GiB slot above
 * AREA, up to FAULT_BATCH pages mapped, each touched, unmapped (the
 * runner asks for 64 at a time: the map and the unmap, which write the
 * memory lock, are 1/64 of the work - as a program that maps a buffer
 * and fills it). */
static void parallel_fault(void *arg, unsigned thread, uint64_t n)
{
    struct fault_bench *b = arg;
    uintptr_t base = AREA + (uintptr_t)(thread + 1) * (GIB_PAGES * PAGE_SIZE);
    while (n > 0) {
        uint64_t pages = n < FAULT_BATCH ? n : FAULT_BATCH;
        int err = map_at(b->p, base, pages, MEMORY_READ | MEMORY_WRITE);
        keep_error(b, err);
        if (err < 0)
            return;
        for (uint64_t i = 0; i < pages; i++)
            keep_error(b, process_handle_fault(b->p, base + i * PAGE_SIZE, true, false));
        keep_error(b, process_unmap_range(b->p, base, pages * PAGE_SIZE));
        n -= pages;
    }
}

#define WALK_FILE  "/tmp/kbench-walk"
#define WALK_PAGES 64

struct walk_bench {
    struct fault_bench *b;
    struct vfs_file *f;
    bool cold;
    bool touch;                 /* false: only map and unmap (the baseline) */
};

static void file_walk(void *arg, uint64_t n)
{
    struct walk_bench *w = arg;
    for (uint64_t i = 0; i < n; i++) {
        if (w->cold)
            page_cache_reclaim(SIZE_MAX);
        struct memory_map_request rq = {
            .address = 0, .length = WALK_PAGES * PAGE_SIZE, .protection = MEMORY_READ,
            .flags = MEMORY_SHARED, .handle = -1, .offset = 0,
        };
        uintptr_t at = 0;
        int err = process_map(w->b->p, &rq, w->f, RIGHT_READ, &at);
        keep_error(w->b, err);
        if (err < 0)
            return;
        /* As the processor does: a fault only where nothing is mapped
         * (a page fault-around mapped is simply read). */
        for (uint64_t k = 0; w->touch && k < WALK_PAGES; k++)
            if (!vmm_query(w->b->p->space, at + k * PAGE_SIZE, NULL, NULL))
                keep_error(w->b, process_handle_fault(w->b->p, at + k * PAGE_SIZE, false,
                                                      false));
        keep_error(w->b, process_unmap_range(w->b->p, at, WALK_PAGES * PAGE_SIZE));
    }
}

/* The walk file: WALK_PAGES pages of bytes; NULL if it can't be made. */
static struct vfs_file *walk_file(void)
{
    struct vfs_file *f;
    if (vfs_open(WALK_FILE, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return NULL;
    static uint8_t page[PAGE_SIZE];
    for (size_t k = 0; k < WALK_PAGES; k++) {
        for (size_t i = 0; i < PAGE_SIZE; i++)
            page[i] = (uint8_t)(k + i);
        if (vfs_write(f, page, PAGE_SIZE) != PAGE_SIZE) {
            vfs_close(f);
            vfs_unlink(WALK_FILE);
            return NULL;
        }
    }
    return f;
}

static void largest_free_run(void *arg, uint64_t n)
{
    volatile uint64_t *sink = arg;
    for (uint64_t i = 0; i < n; i++)
        *sink = pmm_largest_free_run();
}

/* A window-sized shared buffer (8 MiB, a full-HD window) made, one page
 * touched, and dropped: the cost of a buffer barely used (K837). */
static void shm_8mib_touch_one(void *arg, uint64_t n)
{
    struct fault_bench *b = arg;
    for (uint64_t i = 0; i < n; i++) {
        int err = 0;
        struct shm *shm = shm_create(8u << 20, &err);
        if (shm == NULL) {
            keep_error(b, err);
            continue;
        }
        if (shm_page(shm, 0) == PHYS_NULL)
            keep_error(b, -ENOMEM);
        kobject_put(&shm->object);
    }
}

KBENCH(mm_fault)
{
    struct fault_bench b = { .p = sleeper() };
    if (b.p == NULL) {
        kbench_fail(kb, "no program to fault in (spin did not start)");
        return;
    }
    kbench_time(kb, "anon_write_fault", anon_write_fault, &b);
    kbench_time(kb, "unmap_1gib_one_page", unmap_1gib_one_page, &b);
    kbench_time(kb, "shm_8mib_touch_one", shm_8mib_touch_one, &b);
    static const unsigned counts[] = { 1, 2, 4 };
    static const char *const labels[] = { "anon_fault_1_thread", "anon_fault_2_threads",
                                          "anon_fault_4_threads" };
    for (int i = 0; i < 3; i++)
        kbench_parallel(kb, labels[i], counts[i], parallel_fault, &b);
    struct walk_bench walk = { .b = &b, .f = walk_file() };
    if (walk.f == NULL) {
        kbench_fail(kb, "the walk file could not be made in /tmp");
    } else {
        walk.touch = true;
        walk.cold = true;
        kbench_time(kb, "file_walk_cold", file_walk, &walk);
        walk.cold = false;
        struct memory_map_request hold = {
            .address = 0, .length = WALK_PAGES * PAGE_SIZE, .protection = MEMORY_READ,
            .flags = MEMORY_SHARED, .handle = -1, .offset = 0,
        };
        uintptr_t held = 0;
        int err = process_map(b.p, &hold, walk.f, RIGHT_READ, &held);
        for (uint64_t k = 0; err == 0 && k < WALK_PAGES; k++)
            err = process_handle_fault(b.p, held + k * PAGE_SIZE, false, false);
        if (err < 0)
            kbench_fail(kb, "the walk file could not be cached");
        else
            kbench_time(kb, "file_walk_cached", file_walk, &walk);
        if (held != 0)
            process_unmap_range(b.p, held, WALK_PAGES * PAGE_SIZE);
        walk.touch = false;
        kbench_time(kb, "file_map_unmap", file_walk, &walk);
        vfs_close(walk.f);
        vfs_unlink(WALK_FILE);
    }
    if (b.error != 0)
        kbench_fail(kb, "a map, fault or unmap failed: %s", error_name(b.error));
    int code;
    process_kill(b.p);
    process_wait(b.p, &code, false, WAIT_FOREVER);
    process_release(b.p);

    volatile uint64_t run = 0;
    kbench_time(kb, "largest_free_run", largest_free_run, (void *)&run);
}
