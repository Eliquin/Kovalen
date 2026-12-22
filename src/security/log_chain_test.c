/*
 * log_chain_test.c - the security store's logs as one SHA-256 chain,
 * written by the kernel's own writer (security/store.c, G8c; lib/
 * log_chain.h). On a store on a RAM file system, as agents_test.c's
 * rotation test makes one:
 *
 *   - lines appended across two rotations check end to end, from the
 *     oldest copy to the log itself;
 *   - a power cut's remains (half a line, no '\n') are attested by the
 *     next write after an unclean stop and reported as cut, not as
 *     tampering;
 *   - K440: the same bytes after a clean stop, during a run, or after a
 *     write that succeeded are NOT attested (a hand's lines break the
 *     chain); after a write that failed they are; the shutdown's "stopped
 *     cleanly" file is written, read and taken away;
 *   - a byte changed in an old copy, and a line put in, break the chain
 *     at their place;
 *   - `security verify --report` (the program, as root) says the same:
 *     result=intact, then result=broken naming the copy;
 *   - K430: a power cut after every write request of a rotating append
 *     to an agent's log, by securityk and by the kernel's writer, on FAT32
 *     and ext4, loses no line but the oldest copy's and breaks no link
 *     (agent_log_rotation_survives_power_cuts, at the end).
 *   - K439, the kernel's record of this start: a last line cut off, the
 *     links recomputed from a forged start, a copy deleted, and the whole
 *     log deleted are each caught (anchor=cut, changed, dropped,
 *     missing) where the chain alone still checks; only root may read
 *     the record;
 *   - the K439 review: a securityk write cut by its death and followed
 *     by the kernel's writer before its end is read is no "changed"; a
 *     write begun and not ended is "busy", not "cut"; an end unreadable
 *     before a write makes the record "lost", not a later "match"; and
 *     a start taken from the newest old copy is not "dropped" after
 *     SECURITY_LOG_KEEP rotations.
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "security/security.h"
#include "fs/vfs.h"
#include "sched/thread.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/log_chain.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

#define CHAIN_MOUNT  "/tmp/ktchain"
#define CHAIN_STORE  CHAIN_MOUNT "/Kovalen/System"
#define CHAIN_LOG    "ktchain.log"

/* Every copy of the log `log` in the store folder `store`, oldest first,
 * through `v`; false if one could not be read. */
static bool verify_log_at(const char *store, const char *log, struct log_chain_verify *v)
{
    static char line[LOG_CHAIN_LINE_MAX + 1];
    char *chunk = kmalloc(4096);
    if (chunk == NULL)
        return false;
    log_chain_verify_begin(v);
    bool ok = true;
    for (unsigned copy = SECURITY_LOG_KEEP + 1; copy-- > 0 && ok;) {
        char path[FILE_PATH_MAX];
        if (copy == 0)
            ksnprintf(path, sizeof path, "%s/%s", store, log);
        else if (copy == 1)
            ksnprintf(path, sizeof path, "%s/%s.old", store, log);
        else
            ksnprintf(path, sizeof path, "%s/%s.old.%u", store, log, copy);
        struct vfs_file *f;
        int err = vfs_open(path, FILE_READ, &f);
        if (err == -ENOENT)
            continue;
        if (err < 0) {
            ok = false;
            break;
        }
        size_t used = 0;
        uint64_t number = 0;
        long n;
        while ((n = vfs_read(f, chunk, 4096)) > 0)
            for (long i = 0; i < n; i++) {
                if (chunk[i] != '\n') {
                    if (used < sizeof line - 1)
                        line[used++] = chunk[i];
                    continue;
                }
                log_chain_verify_line(v, path, ++number, line, used, true);
                used = 0;
            }
        if (n < 0)
            ok = false;
        if (used > 0)
            log_chain_verify_line(v, path, ++number, line, used, false);
        vfs_close(f);
    }
    log_chain_verify_end(v);
    kfree(chunk);
    return ok;
}

static bool verify_store_log(struct log_chain_verify *v)
{
    return verify_log_at(CHAIN_STORE, CHAIN_LOG, v);
}

/* `count` short lines through the kernel's writer, numbered from `first`. */
static int append_lines(unsigned first, unsigned count)
{
    static char text[SECURITY_REQUEST_DATA_MAX];
    size_t used = 0;
    for (unsigned i = 0; i < count; i++)
        used += ksnprintf(text + used, sizeof text - used,
                          "2026-12-16 12:00:00 ktest uid=0 pid=1 line %u of the chain test "
                          "........................................\n", first + i);
    return security_store_write_kernel(SECURITY_REQUEST_APPEND, CHAIN_LOG, text, used);
}

static struct filesystem *chain_fs;

/* Bytes written past the writer at `offset` (UINT64_MAX: at the end) -
 * a power cut's half line, or someone's hand. The store's guard refuses
 * that while the store is attached (store.c), so it is taken off for the
 * moment, as a disk in another computer would be. */
static int tamper(const char *path, uint64_t offset, const char *bytes)
{
    security_store_detach();
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | (offset == UINT64_MAX ? FILE_APPEND : 0), &f);
    if (err == 0) {
        size_t n = strlen(bytes);
        long w = offset == UINT64_MAX ? vfs_write(f, bytes, n) : vfs_pwrite(f, offset, bytes, n);
        err = w < 0 ? (int)w : (size_t)w == n ? 0 : -EIO;
        vfs_close(f);
    }
    security_store_attach(chain_fs, CHAIN_MOUNT, "Kovalen/System");
    return err;
}

static void chain_checks(struct ktest_context *ktest_ctx)
{
    /* ~150 bytes a line, 100 a call: two rotations at 256 KiB. */
    unsigned written = 0;
    int err = 0;
    for (unsigned call = 0; call < 40 && err == 0; call++) {
        err = append_lines(written, 100);
        written += 100;
    }
    KCHECK_EQ(err, 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(CHAIN_STORE "/" CHAIN_LOG ".old.2", &info), 0);
    struct log_chain_verify v;
    KCHECK(verify_store_log(&v));
    KCHECK_EQ(v.broken, 0);
    KCHECK_EQ(v.restarts, 0);
    KCHECK_EQ(v.cut, 0);
    KCHECK_EQ(v.linked, written);
    KCHECK(!v.started_mid_chain);

    /* A power cut's half line, then the writer again in the next start
     * (the stop was not clean): attested, cut. */
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG, UINT64_MAX, "2026-12-16 12:00:01 ktest half a li"),
              0);
    security_store_test_restart(false);
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == 0 && v.cut == 1 && v.cut_at_end);
    KCHECK_EQ(append_lines(written, 5), 0);
    written += 5;
    KCHECK(verify_store_log(&v));
    KCHECK_EQ(v.broken, 0);
    KCHECK_EQ(v.cut, 1);
    KCHECK(!v.cut_at_end);
    KCHECK_EQ(v.linked, written + 1);  /* and the marker */

    /* A line put in by hand, between linked lines: broken there. */
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG, UINT64_MAX,
                     "a line nobody wrote\nand another\nand a third\nand a fourth\n"), 0);
    KCHECK_EQ(append_lines(written, 1), 0);   /* more than a cut leaves: not attested */
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken >= 1);
    KCHECK(strstr(v.first_broken.file, CHAIN_LOG) != NULL);

    /* One byte changed in an old copy: broken in that copy. */
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG ".old.2", 1000, "X"), 0);
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken >= 2);
    KCHECK(strstr(v.first_broken.file, ".old.2") != NULL);
}

/* K440: which stray bytes the writer attests. Each scenario adds one
 * short line by hand (under every limit of a power cut's remains), sets
 * up what the start knows, and appends: an attested one counts as cut,
 * an unattested one as broken. */
static void attest_checks(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(append_lines(0, 3), 0);
    struct log_chain_verify v;
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == 0 && v.cut == 0);
    const char *hand = "2026-12-16 12:00:02 ktest a line nobody wrote\n";
    uint64_t broken = 0, cut = 0;

    /* 1. During a run, after a write that worked: not attested. */
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG, UINT64_MAX, hand), 0);
    KCHECK(!security_store_log_may_attest(CHAIN_LOG));     /* attached again: kept */
    KCHECK_EQ(append_lines(10, 1), 0);
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == broken + 1 && v.cut == cut);
    broken = v.broken;

    /* 2. After a clean stop, the first write of the start: not attested. */
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG, UINT64_MAX, hand), 0);
    security_store_test_restart(true);
    KCHECK(!security_store_log_may_attest(CHAIN_LOG));
    KCHECK_EQ(append_lines(20, 1), 0);
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == broken + 1 && v.cut == cut);
    broken = v.broken;

    /* 3. After an unclean stop, the first write: attested (a cut's). */
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG, UINT64_MAX, hand), 0);
    security_store_test_restart(false);
    KCHECK(security_store_log_may_attest(CHAIN_LOG));
    KCHECK_EQ(append_lines(30, 1), 0);
    KCHECK(!security_store_log_may_attest(CHAIN_LOG));     /* written since */
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == broken && v.cut == cut + 1);
    cut = v.cut;

    /* 4. After a write to it failed in this start: attested once. */
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG, UINT64_MAX, hand), 0);
    security_store_test_restart(true);
    security_store_log_written(CHAIN_LOG, -EIO);
    KCHECK(security_store_log_may_attest(CHAIN_LOG));
    KCHECK(!security_store_log_may_attest("ktchain-other.log"));
    KCHECK_EQ(append_lines(40, 1), 0);
    KCHECK(!security_store_log_may_attest(CHAIN_LOG));
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == broken && v.cut == cut + 1);
    cut = v.cut;

    /* 5. The shutdown: not while a log waits to be attested; then the
     * "stopped cleanly" file, no append after it, and the next start
     * reads it, takes it away, and attests nothing. */
    security_store_log_written(CHAIN_LOG, -EIO);
    KCHECK_EQ(security_store_close_logs(false), -EBUSY);
    struct file_info info;
    KCHECK_EQ(vfs_stat(CHAIN_STORE "/logs-closed", &info), -ENOENT);
    security_store_test_restart(true);
    KCHECK_EQ(security_store_close_logs(true), -EBUSY);     /* the service busy */
    KCHECK_EQ(vfs_stat(CHAIN_STORE "/logs-closed", &info), -ENOENT);
    security_store_test_restart(true);
    KCHECK_EQ(security_store_close_logs(false), 0);
    KCHECK_EQ(vfs_stat(CHAIN_STORE "/logs-closed", &info), 0);
    KCHECK(!security_store_logs_open());
    KCHECK_EQ(append_lines(50, 1), -ECANCELED);
    security_store_test_restart(false);     /* the next start: unknown yet */
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG, UINT64_MAX, hand), 0);  /* attaches */
    KCHECK_EQ(vfs_stat(CHAIN_STORE "/logs-closed", &info), -ENOENT);
    KCHECK(!security_store_log_may_attest(CHAIN_LOG));
    KCHECK_EQ(append_lines(60, 1), 0);
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == broken + 1 && v.cut == cut);
    /* The same store attached again in the start keeps what it knows. */
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG, UINT64_MAX, ""), 0);
    KCHECK(!security_store_log_may_attest(CHAIN_LOG));
    security_store_test_restart(false);
}

#define VERIFY_OUT "/tmp/ktchain-verify.out"

/* `security verify --report` as root; its output in out[size] (cut). */
static int run_verify(char *out, size_t size)
{
    out[0] = '\0';
    struct vfs_file *log = NULL;
    int err = vfs_open(VERIFY_OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
    if (err < 0)
        return err;
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    const char *argv[] = { "/bin/security", "verify", "--report" };
    err = process_spawn_with(argv[0], argv, 3, NULL, "/", 0, &root, &std, &p);
    vfs_close(log);
    if (err < 0)
        return err;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(60000)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    void *data = NULL;
    size_t got = 0;
    if (vfs_read_whole(VERIFY_OUT, 64 * 1024, &data, &got) == 0 && data != NULL) {
        size_t n = got < size - 1 ? got : size - 1;
        memcpy(out, data, n);
        out[n] = '\0';
    }
    kfree(data);
    vfs_unlink(VERIFY_OUT);
    return code;
}

/* The program's view of a store with one log of 20 lines: intact; then
 * with a byte of it changed: broken, at that line, exit code 1. */
static void verify_program_checks(struct ktest_context *ktest_ctx)
{
    KCHECK_EQ(append_lines(0, 20), 0);
    static char out[4096];
    int code = run_verify(out, sizeof out);
    KCHECK_EQ(code, 0);
    KCHECK(strstr(out, "verify v1 log=ktchain.log files=1 lines=20 linked=20") != NULL);
    KCHECK(strstr(out, "result=intact") != NULL);
    KCHECK_EQ(tamper(CHAIN_STORE "/" CHAIN_LOG, 300, "#"), 0);
    code = run_verify(out, sizeof out);
    KCHECK_EQ(code, 1);
    KCHECK(strstr(out, "result=broken") != NULL);
    KCHECK(strstr(out, "first_broken=ktchain.log:") != NULL);
}

/* A store on a RAM file system for `checks`, the machine's own put back
 * after - also when a check failed (the checks run in their own
 * function). */
static void with_test_store(struct ktest_context *ktest_ctx,
                            void (*checks)(struct ktest_context *ktest_ctx))
{
    struct filesystem *saved_fs;
    char *saved_mount = kmalloc(2 * FILE_PATH_MAX);
    KCHECK(saved_mount != NULL);
    if (saved_mount == NULL)
        return;
    char *saved_folder = saved_mount + FILE_PATH_MAX;
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    chain_fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(chain_fs != NULL);
    KCHECK_EQ(vfs_mkdir(CHAIN_MOUNT), 0);
    if (chain_fs == NULL || vfs_mount(CHAIN_MOUNT, chain_fs) != 0) {
        kfree(saved_mount);
        return;
    }
    vfs_mkdir(CHAIN_MOUNT "/Kovalen");
    vfs_mkdir(CHAIN_STORE);
    security_store_attach(chain_fs, CHAIN_MOUNT, "Kovalen/System");
    checks(ktest_ctx);
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    int unmounted = vfs_unmount(CHAIN_MOUNT);
    for (int i = 0; i < 50 && unmounted == -EBUSY; i++) {
        thread_sleep_ms(100);
        unmounted = vfs_unmount(CHAIN_MOUNT);
    }
    KCHECK_EQ(unmounted, 0);
    vfs_rmdir(CHAIN_MOUNT);
    kfree(saved_mount);
}

/* ------------------------------------------------ the anchor (K439) -- */

/* Guard off for a moment, as a disk in another computer: */
/* the last line of `path` cut off; */
static int cut_last_line(const char *path)
{
    security_store_detach();
    void *data = NULL;
    size_t size = 0;
    int err = vfs_read_whole(path, 1u << 20, &data, &size);
    if (err == 0 && size < 2)
        err = -EINVAL;
    if (err == 0) {
        const char *text = data;
        size_t keep = size - 1;
        while (keep > 0 && text[keep - 1] != '\n')
            keep--;
        struct vfs_file *f;
        err = vfs_open(path, FILE_WRITE, &f);
        if (err == 0) {
            err = vfs_truncate(f, keep);
            vfs_close(f);
        }
    }
    kfree(data);
    security_store_attach(chain_fs, CHAIN_MOUNT, "Kovalen/System");
    return err;
}

/* `path` replaced by `count` new lines whose links are all computed
 * again from the start - a chain that checks by itself; */
static int recompute(const char *path, unsigned count)
{
    static char text[4096], sealed[8192];
    size_t used = 0;
    for (unsigned i = 0; i < count; i++)
        used += ksnprintf(text + used, sizeof text - used,
                          "2026-12-16 12:00:00 ktest uid=0 pid=1 forged line %u\n", i);
    struct log_chain chain;
    memset(&chain, 0, sizeof chain);
    size_t need = log_chain_sealed_size(text, used, NULL);
    if (need > sizeof sealed)
        return -ENOSPC;
    size_t n = log_chain_seal(&chain, NULL, text, used, sealed, sizeof sealed);
    security_store_detach();
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long w = vfs_write(f, sealed, n);
        err = w == (long)n ? 0 : -EIO;
        vfs_close(f);
    }
    security_store_attach(chain_fs, CHAIN_MOUNT, "Kovalen/System");
    return err;
}

/* `path` deleted. */
static int drop(const char *path)
{
    security_store_detach();
    int err = vfs_unlink(path);
    security_store_attach(chain_fs, CHAIN_MOUNT, "Kovalen/System");
    return err;
}

/* A new start: forgotten what this one knew, the store attached again
 * before anything is written (as a boot does). */
static void new_start(void)
{
    security_store_test_restart(false);
    security_store_detach();
    security_store_attach(chain_fs, CHAIN_MOUNT, "Kovalen/System");
}

/* The kernel's record of the test log, or NULL. */
static const struct security_log_anchor *chain_anchor(void)
{
    static struct security_log_anchor list[SECURITY_ANCHORS_MAX];
    size_t n = security_store_log_anchors(list, SECURITY_ANCHORS_MAX);
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, CHAIN_LOG) == 0)
            return &list[i];
    return NULL;
}

/* `security verify --report`: its exit code, and whether the test log's
 * line holds `result` and `anchor` (words as the program prints them). */
static int verify_says(const char *result, const char *anchor, bool *says)
{
    static char out[8192];
    int code = run_verify(out, sizeof out);
    const char *line = strstr(out, "log=" CHAIN_LOG " ");
    char want[96];
    ksnprintf(want, sizeof want, "result=%s anchor=%s\n", result, anchor);
    const char *end = line != NULL ? strchr(line, '\n') : NULL;
    const char *at = line != NULL ? strstr(line, want) : NULL;
    *says = at != NULL && end != NULL && at + strlen(want) - 1 == end;
    if (!*says)
        kprintf("(verify said: %s) ", out);
    return code;
}

static void anchor_checks(struct ktest_context *ktest_ctx)
{
    bool says;
    struct log_chain_verify v;
    /* Written in this start: the files agree with the record. */
    KCHECK_EQ(append_lines(0, 20), 0);
    const struct security_log_anchor *a = chain_anchor();
    KCHECK(a != NULL);
    if (a == NULL)
        return;
    KCHECK_EQ(a->writes, 1);
    KCHECK_EQ(a->flags, SECURITY_ANCHOR_END_KNOWN);   /* a new log: no start */
    KCHECK_EQ(verify_says("intact", "match", &says), 0);
    KCHECK(says);

    /* 1. The last line cut off: the chain alone still checks; the
     * record doesn't. */
    KCHECK_EQ(cut_last_line(CHAIN_STORE "/" CHAIN_LOG), 0);
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == 0 && v.restarts == 0 && v.linked == 19);
    KCHECK_EQ(verify_says("broken", "cut", &says), 1);
    KCHECK(says);
    /* ... and the next write can't hide it: it finds the end moved. */
    KCHECK_EQ(append_lines(20, 2), 0);
    a = chain_anchor();
    KCHECK(a != NULL && (a->flags & SECURITY_ANCHOR_CHANGED));
    KCHECK_EQ(verify_says("broken", "changed", &says), 1);
    KCHECK(says);

    /* 2. A new start finds the log as it is (what came before a start is
     * not covered); then every link computed again from a forged
     * start: it checks by itself, not against the record. */
    new_start();
    KCHECK_EQ(append_lines(30, 3), 0);
    a = chain_anchor();
    KCHECK(a != NULL && a->flags == (SECURITY_ANCHOR_START_KNOWN | SECURITY_ANCHOR_END_KNOWN));
    KCHECK_EQ(verify_says("intact", "match", &says), 0);
    KCHECK(says);
    KCHECK_EQ(recompute(CHAIN_STORE "/" CHAIN_LOG, 12), 0);
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == 0 && v.restarts == 0 && !v.started_mid_chain);
    KCHECK_EQ(verify_says("broken", "cut", &says), 1);
    KCHECK(says);

    /* 3. Another start; rotated once: still agrees. The copy that holds
     * where this start began deleted: the chain alone calls the rest
     * intact ("its start was rotated away"), the record doesn't. */
    new_start();
    KCHECK_EQ(append_lines(40, 1), 0);
    int err = 0;
    for (unsigned call = 0; call < 20 && err == 0; call++)
        err = append_lines(100 + call * 100, 100);
    KCHECK_EQ(err, 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(CHAIN_STORE "/" CHAIN_LOG ".old", &info), 0);
    a = chain_anchor();
    KCHECK(a != NULL && a->rotations == 1 && a->writes == 21);
    KCHECK_EQ(verify_says("intact", "match", &says), 0);
    KCHECK(says);
    KCHECK_EQ(drop(CHAIN_STORE "/" CHAIN_LOG ".old"), 0);
    KCHECK(verify_store_log(&v));
    KCHECK(v.broken == 0 && v.started_mid_chain);
    KCHECK_EQ(verify_says("broken", "dropped", &says), 1);
    KCHECK(says);

    /* 4. Every copy gone: the record says it was written. */
    KCHECK_EQ(drop(CHAIN_STORE "/" CHAIN_LOG), 0);
    KCHECK_EQ(verify_says("broken", "missing", &says), 1);
    KCHECK(says);

    /* Only root may read the record; agents never (their lot). */
    struct cred user = CRED_USER;
    struct cred saved = cred_set_current(user);
    struct security_log_anchor one;
    KCHECK_EQ(security_syscall(SECURITY_LOG_ANCHORS, (uint64_t)(uintptr_t)&one, 1, 0, 0),
              -EPERM);
    cred_set_current(saved);
    security_store_test_restart(false);
}

/* Lines sealed onto the chain's end as securityk would write them (the
 * test plays it: its request begun, its lines on the disk, its answer
 * not in yet), past the guard as tamper() does. */
static int foreign_lines(unsigned first, unsigned count)
{
    static char text[2048], sealed[4096];
    struct log_chain_verify v;
    if (!verify_store_log(&v))
        return -EIO;
    size_t used = 0;
    for (unsigned i = 0; i < count; i++)
        used += ksnprintf(text + used, sizeof text - used,
                          "2026-12-16 12:00:00 securityk uid=0 pid=2 line %u\n", first + i);
    struct log_chain chain = v.chain;
    if (log_chain_sealed_size(text, used, NULL) >= sizeof sealed)
        return -ENOSPC;
    size_t n = log_chain_seal(&chain, NULL, text, used, sealed, sizeof sealed - 1);
    sealed[n] = '\0';
    return tamper(CHAIN_STORE "/" CHAIN_LOG, UINT64_MAX, sealed);
}

/*
 * The fresh review of K439:
 *   1. securityk dies in a write and the kernel's writer, woken by its
 *      end, writes before the dead write's end is read back: no false
 *      "changed" (the next write's before ends the dead one; the late
 *      after does nothing);
 *   2. a write begun and not ended (securityk writing) is reported busy,
 *      not cut, and matches once ended;
 *   3. an end that can't be read before a write: lost for the start, not
 *      a later "match" that would hide a cut in between;
 *   4. a start read from the newest old copy (the log itself gone at the
 *      start's first write) is not called dropped after SECURITY_LOG_KEEP
 *      rotations, when it was rotated away.
 */
static void anchor_review_checks(struct ktest_context *ktest_ctx)
{
    bool says;
    const char *path = CHAIN_STORE "/" CHAIN_LOG;
    KCHECK_EQ(append_lines(0, 5), 0);

    /* 2: begun, its lines on the disk, not ended: busy; ended: match. */
    uint64_t token = security_store_log_anchor_before(path);
    KCHECK(token != 0);
    KCHECK_EQ(foreign_lines(100, 3), 0);
    const struct security_log_anchor *a = chain_anchor();
    KCHECK(a != NULL && (a->flags & SECURITY_ANCHOR_BUSY));
    KCHECK_EQ(verify_says("intact", "busy", &says), 0);
    KCHECK(says);
    security_store_log_anchor_after(path, token);
    a = chain_anchor();
    KCHECK(a != NULL && !(a->flags & SECURITY_ANCHOR_BUSY) && a->writes == 2);
    KCHECK_EQ(verify_says("intact", "match", &says), 0);
    KCHECK(says);

    /* 1: begun, lines written, the writer gone; the kernel's writer comes
     * first, the dead write's after late. */
    token = security_store_log_anchor_before(path);
    KCHECK_EQ(foreign_lines(200, 2), 0);
    KCHECK_EQ(append_lines(10, 4), 0);
    security_store_log_anchor_after(path, token);       /* late: nothing */
    a = chain_anchor();
    KCHECK(a != NULL);
    if (a != NULL) {
        KCHECK_EQ(a->flags & (SECURITY_ANCHOR_CHANGED | SECURITY_ANCHOR_BUSY |
                              SECURITY_ANCHOR_LOST), 0);
        KCHECK_EQ(a->writes, 4);                        /* both, once each */
    }
    KCHECK_EQ(verify_says("intact", "match", &says), 0);
    KCHECK(says);
    KCHECK_EQ(append_lines(20, 2), 0);                  /* and on as before */
    KCHECK_EQ(verify_says("intact", "match", &says), 0);
    KCHECK(says);

    /* 3: the last line cut off between two writes, and the next write
     * can't read the end first: not a match - lost. */
    KCHECK_EQ(cut_last_line(path), 0);
    security_store_test_fail_end_reads(CHAIN_LOG, 1);
    KCHECK_EQ(append_lines(30, 2), 0);
    security_store_test_fail_end_reads(NULL, 0);
    a = chain_anchor();
    KCHECK(a != NULL && (a->flags & SECURITY_ANCHOR_LOST));
    KCHECK_EQ(verify_says("intact", "lost", &says), 0);
    KCHECK(says);

    /* 4: a new start; the log itself gone, its old copy there: the start
     * comes from the old copy. Rotated SECURITY_LOG_KEEP times, that copy
     * is gone by design: a match, not "dropped"; one rotation fewer, the
     * start is still found. */
    new_start();
    int err = 0;
    struct file_info info;
    for (unsigned call = 0; call < 60 && vfs_stat(CHAIN_STORE "/" CHAIN_LOG ".old", &info) != 0
                            && err == 0; call++)
        err = append_lines(1000 + call * 100, 100);
    KCHECK_EQ(err, 0);
    KCHECK_EQ(vfs_stat(CHAIN_STORE "/" CHAIN_LOG ".old", &info), 0);
    new_start();
    KCHECK_EQ(drop(path), 0);
    KCHECK_EQ(append_lines(9000, 1), 0);
    a = chain_anchor();
    KCHECK(a != NULL && (a->flags & SECURITY_ANCHOR_START_OLD) &&
           (a->flags & SECURITY_ANCHOR_START_KNOWN));
    for (unsigned call = 0; call < 400 && err == 0; call++) {
        a = chain_anchor();
        if (a == NULL || a->rotations == SECURITY_LOG_KEEP)
            break;
        uint32_t before = a->rotations;
        err = append_lines(10000 + call * 100, 100);
        a = chain_anchor();
        if (a != NULL && a->rotations != before && a->rotations == SECURITY_LOG_KEEP - 1) {
            bool found;
            KCHECK_EQ(verify_says("intact", "match", &found), 0);
            KCHECK(found);
        }
    }
    KCHECK_EQ(err, 0);
    a = chain_anchor();
    KCHECK(a != NULL && a->rotations == SECURITY_LOG_KEEP);
    KCHECK_EQ(verify_says("intact", "match", &says), 0);
    KCHECK(says);
    security_store_test_restart(false);
}

KTEST(security_verify_anchor_survives_a_dead_writer_busy_and_lost_ends)
{
    with_test_store(ktest_ctx, anchor_review_checks);
}

/* The record belongs to the store's volume, not its path (found by the
 * full test run, 22 December 2026): the same mount attached again keeps
 * it; a different volume mounted at the same place starts over, instead
 * of being judged against the old volume's records ("changed"). */
static void anchor_volume_checks(struct ktest_context *ktest_ctx)
{
    bool says;
    KCHECK_EQ(append_lines(0, 5), 0);
    const struct security_log_anchor *a = chain_anchor();
    KCHECK(a != NULL && a->writes == 1);
    /* The same mount again: the record goes on. */
    security_store_detach();
    security_store_attach(chain_fs, CHAIN_MOUNT, "Kovalen/System");
    KCHECK_EQ(append_lines(5, 5), 0);
    a = chain_anchor();
    KCHECK(a != NULL && a->writes == 2 && !(a->flags & SECURITY_ANCHOR_CHANGED));
    /* Another volume at the same place, holding another log of that name. */
    security_store_detach();
    int unmounted = vfs_unmount(CHAIN_MOUNT);
    for (int i = 0; i < 50 && unmounted == -EBUSY; i++) {
        thread_sleep_ms(100);
        unmounted = vfs_unmount(CHAIN_MOUNT);
    }
    KCHECK_EQ(unmounted, 0);
    chain_fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(chain_fs != NULL);
    if (chain_fs == NULL || vfs_mount(CHAIN_MOUNT, chain_fs) != 0) {
        chain_fs = NULL;
        return;
    }
    vfs_mkdir(CHAIN_MOUNT "/Kovalen");
    vfs_mkdir(CHAIN_STORE);
    security_store_attach(chain_fs, CHAIN_MOUNT, "Kovalen/System");
    KCHECK(chain_anchor() == NULL);             /* nothing known about it yet */
    KCHECK_EQ(append_lines(0, 3), 0);
    a = chain_anchor();
    KCHECK(a != NULL && a->writes == 1 && !(a->flags & SECURITY_ANCHOR_CHANGED));
    KCHECK_EQ(verify_says("intact", "match", &says), 0);
    KCHECK(says);
}

KTEST(security_log_record_is_the_volumes_not_the_paths)
{
    with_test_store(ktest_ctx, anchor_volume_checks);
}

/* The record lives in the start; the checks run as the others do. */
KTEST(security_verify_compares_the_logs_with_the_kernels_record)
{
    with_test_store(ktest_ctx, anchor_checks);
}

KTEST(security_verify_program_reports_intact_and_broken_logs)
{
    with_test_store(ktest_ctx, verify_program_checks);
}

/* The checks run in their own function, so a failed check still gets
 * the machine's own store back. */
KTEST(security_logs_are_one_chain_through_rotation_and_power_cuts)
{
    with_test_store(ktest_ctx, chain_checks);
}

KTEST(security_logs_attest_cut_lines_only_after_an_unclean_stop)
{
    with_test_store(ktest_ctx, attest_checks);
}

/* ------------------------------------- power cuts in a rotation (K430) -- */

/*
 * K430: the power goes after every single write request of the append
 * that ROTATES an agent's log (its oldest copy deleted, each copy renamed
 * one older, the log itself renamed .old, the lines written into a new
 * file), by each of the two writers: the kernel's own (security/store.c,
 * append_locked) on FAT32, exFAT and ext4, and securityk (user/programs/
 * securityk.c, rotate; started by the test) on ext4 - two codes that
 * must do the same. Through the power-cut wrapper (test/ktest_disk.h), as
 * accounts_store_test.c does. After each cut the "reboot", the volume's
 * own checker (clean, or repaired to clean), and then:
 *   - the chain over every copy checks: no link broken, no restart (a
 *     copy lost from the middle, or two copies holding the same lines,
 *     would break it; lines a cut left half are allowed);
 *   - no line older than the append is lost but the oldest copy's (the
 *     one the rotation deletes): the newest line before it is there, and
 *     at least as many lines as were outside the oldest copy;
 *   - a write that lost nothing left the new state exactly;
 *   - the next start (not a clean stop) appends again, and the chain still
 *     checks to the end: the writer finds where it ended after any cut.
 */
#define CUT_TOP      "/tmp/ktlogcut"
#define CUT_STORE    CUT_TOP "/Kovalen/System"
#define CUT_LOG      "agent-0-ktcut.log"
#define CUT_FAT      (40u * 2048)          /* FAT32 and exFAT */
#define CUT_EXT4     (24u * 2048)
#define CUT_MAX      2000u
#define CUT_LINES    100u              /* one request's lines (~15 KiB)   */

static unsigned cut_written;            /* lines numbered so far            */

/* `count` lines like an agent's records, numbered from cut_written; by
 * the kernel's writer, or (`service`) by securityk. */
static int cut_append(unsigned count, bool service)
{
    static char text[SECURITY_REQUEST_DATA_MAX];
    size_t used = 0;
    for (unsigned i = 0; i < count; i++)
        used += ksnprintf(text + used, sizeof text - used,
                          "2026-12-22 12:00:00 v1 seq=%u agent=ktcut id=1 uid=0 pid=1 kind=used "
                          "right=read result=0 approval=none grant=0 detail=\"line %u\" "
                          "target=\"\"\n", cut_written + i, cut_written + i);
    cut_written += count;
    if (!service)
        return security_store_write_kernel(SECURITY_REQUEST_APPEND, CUT_LOG, text, used);
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%s", CUT_STORE, CUT_LOG);
    uint32_t kind = SECURITY_REQUEST_APPEND |
                    (security_store_log_may_attest(CUT_LOG) ? SECURITY_REQUEST_ATTEST : 0);
    int err = security_service_request(kind, path, text, used);
    security_store_log_written(CUT_LOG, err);
    return err;
}

static int cut_use(struct ktest_volume *v)
{
    int err = ktest_volume_mount(v);
    struct filesystem *fs = err == 0 ? vfs_mounted_at(CUT_TOP) : NULL;
    if (fs == NULL)
        return err < 0 ? err : -ENODEV;
    security_store_attach(fs, CUT_TOP, "Kovalen/System");
    return 0;
}

/* The store let go of and the volume unmounted (a log write the service
 * or the kernel's log thread is finishing may hold it a moment). */
static int cut_leave(struct ktest_volume *v)
{
    security_store_detach();
    int err = ktest_volume_unmount(v);
    for (int i = 0; i < 50 && err == -EBUSY; i++) {
        thread_sleep_ms(100);
        err = ktest_volume_unmount(v);
    }
    return err;
}

/* Lines in a store file ('\n's); 0 when it is missing. */
static uint64_t cut_lines_in(const char *name)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%s", CUT_STORE, name);
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(path, 4u << 20, &data, &size) < 0)
        return 0;
    uint64_t n = 0;
    for (size_t i = 0; i < size; i++)
        n += ((char *)data)[i] == '\n';
    kfree(data);
    return n;
}

/* Print each copy's line count (said when a check is about to fail). */
static void cut_dump(void)
{
    for (unsigned n = 0; n <= SECURITY_LOG_KEEP; n++) {
        char name[64];
        if (n == 0)
            ksnprintf(name, sizeof name, CUT_LOG);
        else if (n == 1)
            ksnprintf(name, sizeof name, CUT_LOG ".old");
        else
            ksnprintf(name, sizeof name, CUT_LOG ".old.%u", n);
        char path[FILE_PATH_MAX];
        ksnprintf(path, sizeof path, "%s/%s", CUT_STORE, name);
        struct file_info info;
        int err = vfs_stat(path, &info);
        kprintf(" [%s] %lu lines, %ld bytes", name + strlen(CUT_LOG),
                (unsigned long)cut_lines_in(name), err < 0 ? (long)err : (long)info.size);
    }
}

/* Whether the record numbered `seq` is in the log or its newest old copy. */
static bool cut_has_line(unsigned seq)
{
    char needle[48];
    ksnprintf(needle, sizeof needle, "detail=\"line %u\"", seq);
    static const char *const names[] = { CUT_LOG, CUT_LOG ".old" };
    bool found = false;
    for (size_t k = 0; k < 2 && !found; k++) {
        char path[FILE_PATH_MAX];
        ksnprintf(path, sizeof path, "%s/%s", CUT_STORE, names[k]);
        void *data = NULL;
        size_t size = 0;
        if (vfs_read_whole(path, 4u << 20, &data, &size) < 0)
            continue;
        char *text = kmalloc(size + 1);
        if (text != NULL) {
            memcpy(text, data, size);
            text[size] = '\0';
            found = strstr(text, needle) != NULL;
            kfree(text);
        }
        kfree(data);
    }
    return found;
}

/* The log and all SECURITY_LOG_KEEP old copies, the log at the size
 * where the next append rotates it. */
static void cut_fill(struct ktest_context *ktest_ctx, bool service)
{
    char oldest[FILE_PATH_MAX], log[FILE_PATH_MAX];
    ksnprintf(oldest, sizeof oldest, "%s/%s.old.%u", CUT_STORE, CUT_LOG, SECURITY_LOG_KEEP);
    ksnprintf(log, sizeof log, "%s/%s", CUT_STORE, CUT_LOG);
    for (unsigned call = 0; call < 200; call++) {
        struct file_info info;
        if (vfs_stat(oldest, &info) == 0 && vfs_stat(log, &info) == 0 &&
            info.size >= SECURITY_LOG_ROTATE)
            return;
        KCHECK_EQ(cut_append(CUT_LINES, service), 0);
    }
    KCHECK(!"the log never grew to its rotation");
}

struct cut_counts {
    uint64_t cuts;
    unsigned old_state, new_state, between;
};

/* The checks, in their own function: a failed one returns here, and
 * cut_rotations still takes the volume away. The store is attached and
 * filled; on return the volume is unmounted, or mounted when a check
 * failed. */
static void cut_loop(struct ktest_context *ktest_ctx, struct ktest_volume *v, bool service,
                     struct cut_counts *c)
{
    cut_fill(ktest_ctx, service);
    if (ktest_ctx->failed)
        return;
    struct log_chain_verify before;
    KCHECK(verify_log_at(CUT_STORE, CUT_LOG, &before));
    KCHECK_EQ(before.broken, 0);
    char oldest_name[64];
    ksnprintf(oldest_name, sizeof oldest_name, CUT_LOG ".old.%u", SECURITY_LOG_KEEP);
    uint64_t oldest = cut_lines_in(oldest_name);
    KCHECK(oldest > 0);
    unsigned newest = cut_written - 1, at_mark = cut_written;
    KCHECK_EQ(cut_leave(v), 0);
    powercut_mark();
    for (c->cuts = 0; c->cuts < CUT_MAX; c->cuts++) {
        cut_written = at_mark;
        KCHECK_EQ(cut_use(v), 0);
        powercut_arm_writes(c->cuts, POWERCUT_DROP);
        int wrote = cut_append(CUT_LINES, service);
        bool lost = powercut_dropped();
        cut_leave(v);
        lost |= powercut_dropped();
        KCHECK(lost || wrote == 0);
        KCHECK_EQ(ktest_volume_reboot(v), 0);
        struct ktest_fsck check;
        KCHECK_EQ(ktest_volume_fsck(v, true, &check), 0);
        KCHECK_EQ(check.left, 0);
        security_store_test_restart(false);     /* the next start: unclean */
        KCHECK_EQ(cut_use(v), 0);
        struct log_chain_verify after;
        KCHECK(verify_log_at(CUT_STORE, CUT_LOG, &after));
        if (after.broken != 0 || after.restarts != 0)
            kprintf("\n      cut after write %lu: broken %lu (first %s:%lu), restarts %lu",
                    (unsigned long)c->cuts, (unsigned long)after.broken,
                    after.first_broken.file, (unsigned long)after.first_broken.line,
                    (unsigned long)after.restarts);
        if (after.linked < before.linked - oldest) {
            kprintf("\n      cut after write %lu: %lu linked, %lu before, %lu in the oldest;",
                    (unsigned long)c->cuts, (unsigned long)after.linked,
                    (unsigned long)before.linked, (unsigned long)oldest);
            cut_dump();
        }
        KCHECK_EQ(after.broken, 0);
        KCHECK_EQ(after.restarts, 0);
        KCHECK(after.linked >= before.linked - oldest);
        KCHECK(cut_has_line(newest));
        if (!lost)
            KCHECK_EQ(after.linked, before.linked - oldest + CUT_LINES);
        if (after.linked == before.linked)
            c->old_state++;
        else if (after.linked == before.linked - oldest + CUT_LINES)
            c->new_state++;
        else
            c->between++;
        /* The next start writes on: the chain still checks to the end. */
        unsigned next = cut_written;
        KCHECK_EQ(cut_append(10, service), 0);
        KCHECK(verify_log_at(CUT_STORE, CUT_LOG, &after));
        KCHECK_EQ(after.broken, 0);
        KCHECK_EQ(after.restarts, 0);
        KCHECK(!after.cut_at_end);
        KCHECK(cut_has_line(next + 9));
        KCHECK_EQ(cut_leave(v), 0);
        KCHECK_EQ(ktest_volume_rewind(v), 0);
        if (!lost)
            return;
    }
    KCHECK(!"a rotation that never ends");
}

static void cut_rotations(struct ktest_context *ktest_ctx, enum ktest_fs kind, bool service)
{
    struct ktest_volume v;
    int err = ktest_volume_make(&v, kind, "ktlogcut", kind != KTEST_FS_EXT4 ? CUT_FAT
                                                                                : CUT_EXT4,
                                CUT_TOP);
    KCHECK_EQ(err, 0);
    cut_written = 0;
    /* securityk writes as its own account: the folder is its, as on a
     * system disk (homes.c). */
    bool ready = ktest_volume_mount(&v) == 0 && vfs_mkdir(CUT_TOP "/Kovalen") == 0 &&
                 vfs_mkdir(CUT_STORE) == 0 && vfs_chmod(CUT_STORE, 0700) == 0 &&
                 (!service ||
                  vfs_chown(CUT_STORE, SECURITY_SERVICE_UID, SECURITY_SERVICE_UID) == 0) &&
                 ktest_volume_unmount(&v) == 0 && cut_use(&v) == 0;
    struct cut_counts c = { 0 };
    struct process *keeper = NULL;
    if (ready && service) {
        /* Its own copy, protected, as initk starts it (security_test.c). */
        const char *argv[] = { SECURITY_SERVICE_PROGRAM };
        struct cred own = SECURITY_SERVICE_CRED;
        ready = process_spawn_as(SECURITY_SERVICE_PROGRAM, argv, 1, NULL, "/",
                                 SPAWN_PROTECTED, &own, &keeper) == 0;
        for (int i = 0; i < 300 && ready && !security_service_running(NULL); i++)
            thread_sleep_ms(10);
        ready = ready && security_service_running(NULL);
    }
    if (ready)
        cut_loop(ktest_ctx, &v, service, &c);
    if (keeper != NULL) {
        int code;
        process_kill(keeper);
        process_wait(keeper, &code, false, WAIT_FOREVER);
        process_release(keeper);
    }
    powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
    kprintf("\n      %s, %s: %lu cuts: old state %u, new %u, between %u", ktest_fs_name(kind),
            service ? "securityk" : "the kernel's writer", (unsigned long)c.cuts + 1,
            c.old_state, c.new_state, c.between);
    security_store_detach();
    if (v.mounted)
        cut_leave(&v);
    ktest_volume_drop(&v);
    vfs_rmdir(CUT_TOP);
    KCHECK(ready);
}

KTEST(agent_log_rotation_survives_power_cuts)
{
    struct filesystem *saved_fs;
    char *saved_mount = kmalloc(2 * FILE_PATH_MAX);
    KCHECK(saved_mount != NULL);
    if (saved_mount == NULL)
        return;
    char *saved_folder = saved_mount + FILE_PATH_MAX;
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    bool failed_before = security_service_failed();
    uint32_t restarts_before = security_service_restarts();
    /* The test kernel runs no securityk (the session's keeper does not
     * start in test mode): the kernel's writer on both file systems, then
     * a securityk of the test's own on ext4 (FAT has no owners to give the
     * store folder to the service's account). */
    cut_rotations(ktest_ctx, KTEST_FS_FAT32, false);
    if (!ktest_ctx->failed)
        cut_rotations(ktest_ctx, KTEST_FS_EXFAT, false);
    if (!ktest_ctx->failed)
        cut_rotations(ktest_ctx, KTEST_FS_EXT4, false);
    if (!ktest_ctx->failed && !security_service_running(NULL))
        cut_rotations(ktest_ctx, KTEST_FS_EXT4, true);
    security_service_test_restore(failed_before, restarts_before);
    security_store_test_restart(false);
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    kfree(saved_mount);
}
