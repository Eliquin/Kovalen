/*
 * proc_bench.c - benchmarks for src/proc and src/abi (G4, the gardening
 * pass; docs/BENCHMARKS.md).
 *
 *   proc.syscall  system calls as a program makes them - into the kernel
 *                 and back, with the checks of each: getpid, random_32
 *                 (SOCKET_RANDOM), pipe_1_byte, open_close, stat,
 *                 map_touch_unmap. Measured in user mode by
 *                 `bench --samples` (user/programs/bench.c), which prints
 *                 21 samples per call; reported here like kbench_time's.
 *   proc.spawn    a process started and waited for (/bin/hello), whole.
 *
 * Kernel-side costs the system calls are made of have their own suites
 * (mm.vmm, sched.switch, lib.random).
 */
#include "test/kbench.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"

#define OUT        "/tmp/proc-bench.txt"
#define RUN_MS     120000              /* bench --samples takes seconds */

/* Run argv as root with its output in OUT; its exit code, or < 0. */
static int run(const char *const *argv, size_t argc, uint64_t limit_ms)
{
    struct vfs_file *log = NULL;
    if (vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log) < 0)
        return -EIO;
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    int err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &root, &std, &p);
    vfs_close(log);
    if (err < 0)
        return err;
    int code = 0;
    if (process_wait(p, &code, false, timer_deadline_ms(limit_ms)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -ETIMEDOUT;
    }
    process_release(p);
    return code;
}

/* A decimal number at *s, moved past it; false if there is none. */
static bool number(const char **s, uint64_t *out)
{
    while (**s == ' ')
        (*s)++;
    if (**s < '0' || **s > '9')
        return false;
    uint64_t v = 0;
    while (**s >= '0' && **s <= '9') {
        uint64_t d = (uint64_t)(**s - '0');
        if (v > (UINT64_MAX - d) / 10)
            return false;
        v = v * 10 + d;
        (*s)++;
    }
    *out = v;
    return true;
}

/* "SAMPLE <label> <iterations> <ps> x n": reported; false if malformed. */
static bool report_line(struct kbench_context *kb, const char *line)
{
    const char *s = line + 7;               /* past "SAMPLE " */
    char label[48];
    size_t len = 0;
    while (*s != ' ' && *s != '\0' && len + 1 < sizeof label)
        label[len++] = *s++;
    label[len] = '\0';
    uint64_t iterations, ps[KBENCH_SAMPLES_MAX];
    size_t count = 0;
    if (len == 0 || !number(&s, &iterations))
        return false;
    while (count < KBENCH_SAMPLES_MAX && number(&s, &ps[count]))
        count++;
    if (count == 0)
        return false;
    kbench_time_samples(kb, label, ps, count, iterations);
    return true;
}

KBENCH(proc_syscall)
{
    const char *argv[] = { "bench", "--samples" };
    int code = run(argv, 2, RUN_MS);
    void *data = NULL;
    size_t size = 0;
    int err = vfs_read_whole(OUT, 1 << 20, &data, &size);
    vfs_unlink(OUT);
    if (err < 0) {
        kbench_fail(kb, "no output from bench --samples (%s)", error_name(err));
        return;
    }
    /* Line by line (the text is ours, but checked like any other). */
    char *text = data;
    size_t reported = 0;
    bool done = false;
    for (size_t at = 0; at < size;) {
        size_t end = at;
        while (end < size && text[end] != '\n')
            end++;
        char line[1024];
        size_t n = end - at < sizeof line - 1 ? end - at : sizeof line - 1;
        memcpy(line, text + at, n);
        line[n] = '\0';
        if (strncmp(line, "SAMPLE ", 7) == 0) {
            if (report_line(kb, line))
                reported++;
            else
                kbench_fail(kb, "a malformed line: %.60s", line);
        } else if (strncmp(line, "SAMPLE-FAILED ", 14) == 0) {
            kbench_fail(kb, "bench could not measure %s", line + 14);
        } else if (strcmp(line, "SAMPLES-DONE") == 0) {
            done = true;
        }
        at = end + 1;
    }
    kfree(data);
    if (!done || code != 0)
        kbench_fail(kb, "bench --samples ended with %d%s", code, done ? "" : " before the end");
    kbench_value(kb, "calls_measured", "calls", reported);
}

static void spawn_hello(void *arg, uint64_t n)
{
    (void)arg;
    const char *argv[] = { "hello" };
    for (uint64_t i = 0; i < n; i++)
        run(argv, 1, 10000);
}

KBENCH(proc_spawn)
{
    kbench_time(kb, "spawn_wait_hello", spawn_hello, NULL);
    vfs_unlink(OUT);
}
