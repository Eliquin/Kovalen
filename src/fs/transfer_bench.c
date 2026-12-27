/*
 * transfer_bench.c - what the transfer engine costs (user/transfer;
 * docs/TRANSFERS.md section 8; docs/BENCHMARKS.md), measured by
 * `transfertest bench` in /tmp (RAM, so the engine's own work shows, not
 * a disk's) next to a plain copy loop doing the same work:
 *
 *   fs.transfer   big_plain_copy, big_engine_copy, big_engine_copy_verified
 *                 (MiB/s, one 32 MiB file); small_plain_copy,
 *                 small_engine_copy (files/s, 500 files of 4 KiB, a sync
 *                 each); move_rename_500_files and delete_500_files (ms).
 *
 * Reported as values: one run of each, as the program measures it (like
 * proc.rust_threads). Needs the test images' transfertest.
 */
#include "test/kbench.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

#define OUT     "/tmp/transfer-bench.txt"
#define RUN_MS  300000

static const struct { const char *label, *unit; } results[] = {
    { "big_plain_copy", "MiB/s" },
    { "big_engine_copy", "MiB/s" },
    { "big_engine_copy_verified", "MiB/s" },
    { "small_plain_copy", "files/s" },
    { "small_engine_copy", "files/s" },
    { "move_rename_500_files", "ms" },
    { "delete_500_files", "ms" },
};

/* The number after "transfer bench LABEL " in text, or false. */
static bool value_of(const char *text, const char *label, uint64_t *out)
{
    char key[64];
    size_t n = strlen(label);
    if (n + 17 > sizeof key)
        return false;
    memcpy(key, "transfer bench ", 15);
    memcpy(key + 15, label, n);
    key[15 + n] = ' ';
    key[16 + n] = '\0';
    const char *s = strstr(text, key);
    if (s == NULL)
        return false;
    s += 16 + n;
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

KBENCH(fs_transfer)
{
    struct vfs_file *log = NULL;
    if (vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log) < 0) {
        kbench_fail(kb, "can't make %s", OUT);
        return;
    }
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct cred user = CRED_USER;
    struct process *p = NULL;
    const char *argv[] = { "transfertest", "bench" };
    int err = process_spawn_with(argv[0], argv, 2, NULL, "/", 0, &user, &std, &p);
    vfs_close(log);
    int code = err;
    if (err == 0) {
        if (process_wait(p, &code, false, timer_deadline_ms(RUN_MS)) != 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -ETIMEDOUT;
        }
        process_release(p);
    }
    void *data = NULL;
    size_t size = 0;
    err = vfs_read_whole(OUT, 1 << 16, &data, &size);
    vfs_unlink(OUT);
    if (code != 0 || err < 0) {
        kfree(data);
        kbench_fail(kb, "transfertest bench ended with %d (output: %d)", code, err);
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
    for (size_t i = 0; i < sizeof results / sizeof results[0]; i++) {
        uint64_t v;
        if (!value_of(text, results[i].label, &v)) {
            kbench_fail(kb, "transfertest bench said no %s: %.200s", results[i].label, text);
            break;
        }
        kbench_value(kb, results[i].label, results[i].unit, v);
    }
    kfree(text);
}
