/*
 * rust_bench.c - what a Rust program costs on Kovalen (docs/RUST.md
 * section 5; docs/BENCHMARKS.md), next to a C program on the same musl.
 *
 *   proc.rust_start   a program started and waited for, whole, with its
 *                     output in a file: `muslhello quiet` (C, Kovalen's musl) and
 *                     `rusthello quiet` (Rust's std on the same musl; its
 *                     start-up adds std's run-time set-up: poll on the
 *                     standard descriptors, SIGPIPE ignored, the signal
 *                     stack for stack overflows).
 *   proc.rust_threads std::thread::spawn + join, an uncontended Mutex and
 *                     a channel's send + receive, as `rusttests bench`
 *                     measures them inside the program (reported as
 *                     values: one run, not 21 samples).
 *
 * Needs the test images' Rust programs (GNUmakefile RUST_PROGRAMS).
 */
#include "test/kbench.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

#define OUT     "/tmp/rust-bench.txt"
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

/* The program's runs that failed (a benchmark of a failing program
 * measures nothing): counted, reported as a failure at the end. */
static uint64_t failed_runs;

static void spawn_muslhello(void *arg, uint64_t n)
{
    (void)arg;
    const char *argv[] = { "muslhello", "quiet" };
    for (uint64_t i = 0; i < n; i++)
        failed_runs += run(argv, 2) != 0;
}

static void spawn_rusthello(void *arg, uint64_t n)
{
    (void)arg;
    const char *argv[] = { "rusthello", "quiet" };
    for (uint64_t i = 0; i < n; i++)
        failed_runs += run(argv, 2) != 0;
}

KBENCH(proc_rust_start)
{
    failed_runs = 0;
    kbench_time(kb, "spawn_wait_muslhello", spawn_muslhello, NULL);
    kbench_time(kb, "spawn_wait_rusthello", spawn_rusthello, NULL);
    vfs_unlink(OUT);
    if (failed_runs != 0)
        kbench_fail(kb, "%llu runs did not exit 0", (unsigned long long)failed_runs);
}

/* The number after `label` on a line of text, or false. */
static bool value_after(const char *text, const char *label, uint64_t *out)
{
    const char *s = strstr(text, label);
    if (s == NULL)
        return false;
    s += strlen(label);
    if (*s < '0' || *s > '9')
        return false;
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') {
        uint64_t d = (uint64_t)(*s - '0');
        if (v > (UINT64_MAX - d) / 10)
            return false;
        v = v * 10 + d;
        s++;
    }
    *out = v;
    return true;
}

KBENCH(proc_rust_threads)
{
    const char *argv[] = { "rusttests", "bench" };
    int code = run(argv, 2);
    void *data = NULL;
    size_t size = 0;
    int err = vfs_read_whole(OUT, 1 << 16, &data, &size);
    vfs_unlink(OUT);
    if (code != 0 || err < 0) {
        kfree(data);
        kbench_fail(kb, "rusttests bench ended with %d (output: %d)", code, err);
        return;
    }
    char *text = kmalloc(size + 1);
    if (text == NULL) {
        kfree(data);
        kbench_fail(kb, "no memory for the output");
        return;
    }
    memcpy(text, data, size);
    text[size] = '\0';
    kfree(data);
    uint64_t spawn_us, mutex_ns, channel_ns;
    if (value_after(text, "thread spawn+join ", &spawn_us) &&
        value_after(text, "uncontended Mutex lock+unlock ", &mutex_ns) &&
        value_after(text, "channel send+recv ", &channel_ns)) {
        kbench_value(kb, "thread_spawn_join", "us", spawn_us);
        kbench_value(kb, "mutex_lock_unlock", "ns", mutex_ns);
        kbench_value(kb, "channel_send_recv", "ns", channel_ns);
    } else {
        kbench_fail(kb, "rusttests bench said something else: %.200s", text);
    }
    kfree(text);
}
