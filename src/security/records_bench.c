/*
 * records_bench.c - the "security.records" benchmark suite (G8, the AI
 * foundations: docs/AGENTS.md). What the agent identity, its grants and
 * the action records cost the operations every program does:
 *
 *   event               one security event recorded (the ring, the
 *                       kernel log line, the service kicked)
 *   report_over_budget  a SECURITY_REPORT refused for being over its
 *                       budget: what a program flooding reports costs
 *   open_close_user     a file opened and closed as an ordinary account,
 *                       no agent: the permission checks' baseline
 *   stat_user           the same file's stat
 *   spawn_wait_hello    /bin/hello started as an ordinary account and
 *                       waited for (spawn's cost without an agent)
 *
 * The cases with an agent (open, stat and spawn with 0, 1 and 16 grants,
 * an action recorded) come with the agents themselves.
 *
 * Measured as an ordinary account (CRED_USER), the bench's own thread
 * switching to it: root skips the permission checks altogether, and
 * agents are never root (docs/AGENTS.md).
 */
#include "test/kbench.h"
#include "security/security.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "lib/errno.h"

#define DIR  "/tmp/records-bench"
#define FILE DIR "/file.txt"

static void event(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        security_event(SECURITY_EVENT_SERVICE, UID_USER, 0, "bench", "records bench event %lu",
                       (unsigned long)i);
}

static void report_over(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        (void)security_events_report(UID_USER, 0, "bench", "records bench report");
}

static void open_close(void *arg, uint64_t n)
{
    struct kbench_context *kb = arg;
    for (uint64_t i = 0; i < n; i++) {
        struct vfs_file *f;
        int err = vfs_open(FILE, FILE_READ, &f);
        if (err < 0) {
            kbench_fail(kb, "open %s: %d", FILE, err);
            return;
        }
        vfs_close(f);
    }
}

static void stat_file(void *arg, uint64_t n)
{
    struct kbench_context *kb = arg;
    for (uint64_t i = 0; i < n; i++) {
        struct file_info info;
        int err = vfs_stat(FILE, &info);
        if (err < 0) {
            kbench_fail(kb, "stat %s: %d", FILE, err);
            return;
        }
    }
}

static void spawn_hello(void *arg, uint64_t n)
{
    struct kbench_context *kb = arg;
    const char *argv[] = { "hello" };
    struct cred user = CRED_USER;
    for (uint64_t i = 0; i < n; i++) {
        struct process *p = NULL;
        int err = process_spawn_with("hello", argv, 1, NULL, "/", 0, &user, NULL, &p);
        if (err < 0) {
            kbench_fail(kb, "spawn hello: %d", err);
            return;
        }
        int code = 0;
        if (process_wait(p, &code, false, timer_deadline_ms(10000)) != 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
        }
        process_release(p);
    }
}

KBENCH(security_records)
{
    struct cred saved = cred_set_current(CRED_USER);
    struct vfs_file *f = NULL;
    int err = vfs_mkdir(DIR);
    if (err == 0 || err == -EEXIST)
        err = vfs_open(FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0) {
        cred_set_current(saved);
        kbench_fail(kb, "can't make %s: %d", FILE, err);
        return;
    }
    vfs_close(f);

    kbench_time(kb, "event", event, NULL);
    kbench_time(kb, "report_over_budget", report_over, NULL);
    kbench_time(kb, "open_close_user", open_close, kb);
    kbench_time(kb, "stat_user", stat_file, kb);
    kbench_time(kb, "spawn_wait_hello", spawn_hello, kb);

    vfs_unlink(FILE);
    vfs_rmdir(DIR);
    cred_set_current(saved);
}
