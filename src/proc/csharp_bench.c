/*
 * csharp_bench.c - what a C# program costs on Kovalen (docs/CSHARP.md
 * section 8; docs/BENCHMARKS.md), next to a C and a Rust program on the
 * same musl.
 *
 *   proc.csharp_start  a program started and waited for, whole, with its
 *                      output in a file: `muslhello quiet` (C),
 *                      `rusthello quiet` (Rust's std) and `cshello quiet`
 *                      (NativeAOT's runtime: its GC reserving its range and
 *                      committing its first regions, the thread for
 *                      finalizers, the runtime's own set-up, then Main).
 *
 * Needs the test images' Rust and C# programs (GNUmakefile RUST_PROGRAMS,
 * CSHARP_PROGRAMS). `make bench KBENCH=csharp`.
 */
#include "test/kbench.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "lib/errno.h"

#define OUT     "/tmp/csharp-bench.txt"
#define RUN_MS  60000

/* Run argv as a user with its output in OUT; its exit code, or < 0. */
static int run(const char *const *argv, size_t argc)
{
    struct vfs_file *log = NULL;
    if (vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log) < 0)
        return -EIO;
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct cred user = CRED_USER;
    struct process *p = NULL;
    int err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &user, &std, &p);
    vfs_close(log);
    if (err < 0)
        return err;
    int code = 0;
    if (process_wait(p, &code, false, timer_deadline_ms(RUN_MS)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -ETIMEDOUT;
    }
    process_release(p);
    return code;
}

/* Runs that failed (a failing program measures nothing): counted,
 * reported as a failure at the end. */
static uint64_t failed_runs;

static void spawn_quiet(void *arg, uint64_t n)
{
    const char *argv[] = { arg, "quiet" };
    for (uint64_t i = 0; i < n; i++)
        failed_runs += run(argv, 2) != 0;
}

KBENCH(proc_csharp_start)
{
    failed_runs = 0;
    kbench_time(kb, "spawn_wait_muslhello", spawn_quiet, (void *)"muslhello");
    kbench_time(kb, "spawn_wait_rusthello", spawn_quiet, (void *)"rusthello");
    kbench_time(kb, "spawn_wait_cshello", spawn_quiet, (void *)"cshello");
    vfs_unlink(OUT);
    if (failed_runs != 0)
        kbench_fail(kb, "%llu runs did not exit 0", (unsigned long long)failed_runs);
}
