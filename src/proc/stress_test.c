/*
 * stress_test.c - the Foundation's exit check (PLAN.md, v0.3 Foundation;
 * Foundation 2 item 7): user/programs/stress against a real desktop -
 * a big file mapped, 8 threads in two programs sharing a frame ring
 * guarded by futexes across them, a pipe, two sounds at once and a
 * window drawn at the screen's rate - and afterwards every page of kernel
 * memory given back (mm/leakcheck.h).
 *
 * The file must not fit in RAM for the check to mean anything: run with
 * a disk labelled STRESS (`make test-stress` attaches one of 1.2 GB and
 * the file is 1 GB). Without that disk the same run uses a small file in
 * /tmp, so the rest is still checked in every `make test`.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/port.h"
#include "abi/volume.h"
#include "abi/file.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "fs/storage.h"
#include "mm/leakcheck.h"
#include "net/inet.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "mm/page_cache.h"
#include "block/block.h"
#include "lib/string.h"
#include "test/ktest.h"

#define STRESS_FILE_MB_MAX 1024

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p;
    input_reset_state();
    if (process_spawn_flags("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &p) < 0)
        return NULL;
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    return p;
}

static void stop_desktop(struct process *desktop)
{
    if (desktop == NULL)
        return;
    process_kill(desktop);
    int code = -1;
    process_wait(desktop, &code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    input_reset_state();
}

/* Where the big file goes: the STRESS disk if there is one, else /tmp.
 * Its size in MiB (what fits, at most STRESS_FILE_MB_MAX). */
static uint64_t stress_place(char *dir, size_t size)
{
    static struct volume_device list[64];
    size_t n = storage_list(list, 64);
    for (size_t i = 0; i < n && i < 64; i++) {
        struct fs_info info;
        if (list[i].path[0] == '\0' || vfs_statfs(list[i].path, &info) < 0 ||
            strcmp(info.label, "STRESS") != 0)
            continue;
        ksnprintf(dir, size, "%s", list[i].path);
        uint64_t mb = info.free_bytes >> 20;
        mb = mb > 32 ? mb - 32 : 0;
        return mb < STRESS_FILE_MB_MAX ? mb : STRESS_FILE_MB_MAX;
    }
    ksnprintf(dir, size, "/tmp");
    return 16;
}

/* One run of `stress` with a desktop; its exit code (-1: it hung). */
static int stress_round(const char *dir, uint64_t mb, const char *frames, const char *pipe_mb,
                        uint64_t limit_ms)
{
    struct process *desktop = start_desktop();
    if (desktop == NULL)
        return -2;
    char mb_text[24];
    ksnprintf(mb_text, sizeof mb_text, "%lu", (unsigned long)mb);
    /* The window's share of the screen's frames: low, as the test runs
     * on an emulated processor that the rest keeps busy; the program's
     * own default (50 %) is for real machines. */
    const char *argv[] = { "stress", "--mb", mb_text, "--dir", dir, "--frames", frames,
                           "--pipe-mb", pipe_mb, "--min-rate", "10", "--quiet" };
    struct process *p = NULL;
    int code = -1;
    if (process_spawn("stress", argv, sizeof argv / sizeof argv[0], NULL, &p) == 0) {
        if (process_wait(p, &code, false, timer_deadline_ms(limit_ms)) != 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -1;
        }
        process_release(p);
    }
    stop_desktop(desktop);
    return code;
}

/* What the round read from disk stays cached (the block cache) as do
 * programs' files (the page cache, K90): write it out and empty both, so
 * the two counts compare what was really kept. */
static void drop_caches(void)
{
    block_sync(NULL);
    block_cache_drop_clean();
    page_cache_reclaim(SIZE_MAX);
}

KTEST(foundation_stress_program_passes_and_gives_back_all_memory)
{
    if (screen_width() == 0)
        return;                         /* no screen: no window to draw */
    char dir[FILE_PATH_MAX];
    uint64_t mb = stress_place(dir, sizeof dir);
    kprintf("stress test: a %lu MB file in %s\n", (unsigned long)mb, dir);
    KCHECK(mb >= 8);

    struct mem_snapshot idle, before, after;
    tcp_end_time_wait_for_tests();
    mem_snapshot_now(&idle);
    /* A small round first: it warms the caches the measured one uses. */
    KCHECK_EQ(stress_round("/tmp", 4, "100", "1", 120000), 0);
    KCHECK(mem_settle(idle.threads, 10000, &before));
    drop_caches();
    mem_snapshot_now(&before);

    KCHECK_EQ(stress_round(dir, mb, "2000", "4", 60 * 60 * 1000ull), 0);
    tcp_end_time_wait_for_tests();
    KCHECK(mem_settle(before.threads, 20000, &after));
    drop_caches();
    KCHECK(mem_settle_like(&before, 20000, &after));
    KCHECK(after.threads <= before.threads); /* fewer: an earlier test's thread ended; no leak */
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.empty_kernel_tables, 0);
    KCHECK(!screen_console_detached());
}
