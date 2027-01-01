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
 * With an agent (G8, security/agents.h), as its owner's account:
 *   open_close_agent_1_grant     the same open, one folder grant covers it
 *   open_close_agent_16_grants   sixteen grants, the one that covers it
 *                                last (the worst walk)
 *   stat_agent_16_grants
 *   open_refused_agent_0_grants  no grant: refused, and the refusal's
 *                                action record made
 *   spawn_wait_hello_agent       /bin/hello started as the agent
 *
 * The private folders' identity rule (audit 17 review M-2, K1702:
 * vfs_private_alias_locked), a file seven parts deep (H/a/b/c/d/e/file):
 *   fat_deep_user               on a FAT32 volume, the owner, no agent
 *   fat_deep_agent              an agent with a grant on H, no .search
 *   fat_deep_agent_search       the same with H/.search (the home's case)
 *   fat_deep_agent_refused      no grant covers it: refused
 *   ram_deep_agent_search       the RAM file system with H/.search (one
 *                               name per entry: no identity walk)
 * The same path each time: the private-name cache (fs/vfs.c) knows its
 * folders after the first open, so these are the warm figures; the cold
 * ones (after a name on the volume changed) are in PLAN.md's K1702.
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
#include "lib/format.h"
#include "security/agents.h"
#include "proc/accounts.h"
#include "test/ktest_disk.h"

#define OWNER "kbagentowner"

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

static void open_refused(void *arg, uint64_t n)
{
    struct kbench_context *kb = arg;
    for (uint64_t i = 0; i < n; i++) {
        struct vfs_file *f;
        int err = vfs_open(FILE, FILE_READ, &f);
        if (err != -EACCES) {
            if (err == 0)
                vfs_close(f);
            kbench_fail(kb, "open %s with no grant: %d, not -EACCES", FILE, err);
            return;
        }
    }
}

/* The agent spawn's measured as: its id, its owner's cred. */
static uint32_t spawn_agent;
static struct cred spawn_cred;

static void spawn_hello(void *arg, uint64_t n)
{
    struct kbench_context *kb = arg;
    const char *argv[] = { "hello" };
    struct cred user = spawn_agent != 0 ? spawn_cred : CRED_USER;
    for (uint64_t i = 0; i < n; i++) {
        struct process *p = NULL;
        int err = process_spawn_agent("hello", argv, 1, NULL, "/", 0, &user, NULL, NULL, NULL,
                                      spawn_agent, &p);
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

/* ------------------------------------------------ the identity rule -- */

#define FAT_MOUNT "/tmp/records-fat"
#define DEEP      "/a/b/c/d/e"

static const char *deep_file;           /* what open_deep opens */

static void open_deep(void *arg, uint64_t n)
{
    struct kbench_context *kb = arg;
    for (uint64_t i = 0; i < n; i++) {
        struct vfs_file *f;
        int err = vfs_open(deep_file, FILE_READ, &f);
        if (err < 0) {
            kbench_fail(kb, "open %s: %d", deep_file, err);
            return;
        }
        vfs_close(f);
    }
}

static void open_deep_refused(void *arg, uint64_t n)
{
    struct kbench_context *kb = arg;
    for (uint64_t i = 0; i < n; i++) {
        struct vfs_file *f;
        int err = vfs_open(deep_file, FILE_READ, &f);
        if (err != -EACCES) {
            if (err == 0)
                vfs_close(f);
            kbench_fail(kb, "open %s with no grant: %d, not -EACCES", deep_file, err);
            return;
        }
    }
}

/* H/a/b/c/d/e/file under `top` (made as the current account). */
static int deep_tree(const char *top)
{
    static const char *const parts[] = { "/H", "/H/a", "/H/a/b", "/H/a/b/c", "/H/a/b/c/d",
                                         "/H" DEEP };
    char path[FILE_PATH_MAX];
    int err = 0;
    for (size_t i = 0; i < sizeof parts / sizeof parts[0] && err == 0; i++) {
        ksnprintf(path, sizeof path, "%s%s", top, parts[i]);
        err = vfs_mkdir(path);
        if (err == -EEXIST)
            err = 0;
    }
    struct vfs_file *f = NULL;
    ksnprintf(path, sizeof path, "%s/H" DEEP "/file", top);
    if (err == 0)
        err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0)
        vfs_close(f);
    return err;
}

static void deep_cases(struct kbench_context *kb, const struct account_entry *e,
                       const char *top, bool fat, uint32_t none)
{
    char grant_text[FILE_PATH_MAX + 8], file[FILE_PATH_MAX], search[FILE_PATH_MAX];
    ksnprintf(grant_text, sizeof grant_text, "read %s/H", top);
    ksnprintf(file, sizeof file, "%s/H" DEEP "/file", top);
    ksnprintf(search, sizeof search, "%s/H/.search", top);
    deep_file = file;
    uint32_t id = 0;
    struct agent_grant g;
    int err = agent_create("kbench-deep", e->uid, UID_ROOT, &id);
    if (err == 0 && agent_grant_parse(grant_text, &g))
        err = (int)agent_grant_add(id, &g, UID_ROOT) > 0 ? 0 : -EINVAL;
    if (err < 0) {
        kbench_fail(kb, "can't make the deep agent: %d", err);
    } else if (fat) {
        struct cred saved = cred_set_current((struct cred){ e->uid, e->gid, 0 });
        kbench_time(kb, "fat_deep_user", open_deep, kb);
        cred_set_current((struct cred){ e->uid, e->gid, id });
        kbench_time(kb, "fat_deep_agent", open_deep, kb);
        cred_set_current(saved);
        err = vfs_mkdir(search);
        if (err < 0) {
            kbench_fail(kb, "can't make %s: %d", search, err);
        } else {
            cred_set_current((struct cred){ e->uid, e->gid, id });
            kbench_time(kb, "fat_deep_agent_search", open_deep, kb);
            cred_set_current((struct cred){ e->uid, e->gid, none });
            kbench_time(kb, "fat_deep_agent_refused", open_deep_refused, kb);
            cred_set_current(saved);
            vfs_rmdir(search);
        }
    } else {
        err = vfs_mkdir(search);
        if (err < 0 && err != -EEXIST) {
            kbench_fail(kb, "can't make %s: %d", search, err);
        } else {
            struct cred saved = cred_set_current((struct cred){ e->uid, e->gid, id });
            kbench_time(kb, "ram_deep_agent_search", open_deep, kb);
            cred_set_current(saved);
            vfs_rmdir(search);
        }
    }
    if (id != 0)
        agent_remove(id, UID_ROOT);
    deep_file = NULL;
}

/* The FAT volume (its entries are root's and readable by all), then the
 * RAM file system's /tmp. */
static void identity_cases(struct kbench_context *kb, const struct account_entry *e,
                           uint32_t none)
{
    struct ktest_volume v;
    int err = ktest_volume_make(&v, KTEST_FS_FAT32, "kbrecfat", 40u * 2048, FAT_MOUNT);
    if (err == 0)
        err = ktest_volume_mount(&v);
    if (err == 0)
        err = deep_tree(FAT_MOUNT);
    if (err < 0)
        kbench_fail(kb, "the FAT volume: %d", err);
    else
        deep_cases(kb, e, FAT_MOUNT, true, none);
    ktest_volume_drop(&v);
    struct cred owner = { e->uid, e->gid, 0 };
    struct cred saved = cred_set_current(owner);
    err = deep_tree(DIR);
    cred_set_current(saved);
    if (err < 0)
        kbench_fail(kb, "the RAM tree: %d", err);
    else
        deep_cases(kb, e, DIR, false, none);
    static const char *const parts[] = { "/H" DEEP "/file", "/H" DEEP, "/H/a/b/c/d",
                                         "/H/a/b/c", "/H/a/b", "/H/a", "/H" };
    char path[FILE_PATH_MAX];
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        ksnprintf(path, sizeof path, DIR "%s", parts[i]);
        if (i == 0)
            vfs_unlink(path);
        else
            vfs_rmdir(path);
    }
}

/* The agent's cases: an owner account, the folders, the grants. */
static void agent_cases(struct kbench_context *kb)
{
    uint32_t uid;
    struct account_entry e;
    if (!account_by_name(OWNER, &e) && account_create(OWNER, "kbench agent owner 1", &uid) < 0) {
        kbench_fail(kb, "can't make the account %s", OWNER);
        return;
    }
    if (!account_by_name(OWNER, &e)) {
        kbench_fail(kb, "no account %s", OWNER);
        return;
    }
    struct cred owner = { e.uid, e.gid, 0 };
    struct cred saved = cred_set_current(owner);
    struct vfs_file *f = NULL;
    char path[FILE_PATH_MAX];
    int err = vfs_mkdir(DIR);
    for (int i = 0; i < 16 && (err == 0 || err == -EEXIST); i++) {
        ksnprintf(path, sizeof path, DIR "/g%02d", i);
        err = vfs_mkdir(path);
    }
    if (err == 0 || err == -EEXIST)
        err = vfs_open(FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    cred_set_current(saved);
    if (err < 0) {
        kbench_fail(kb, "can't make the folders: %d", err);
        return;
    }
    vfs_close(f);
    uint32_t none = 0, one = 0, many = 0;
    err = agent_create("kbench-none", e.uid, UID_ROOT, &none);
    if (err == 0)
        err = agent_create("kbench-one", e.uid, UID_ROOT, &one);
    if (err == 0)
        err = agent_create("kbench-many", e.uid, UID_ROOT, &many);
    struct agent_grant g;
    if (err == 0 && agent_grant_parse("read " DIR, &g))
        err = (int)agent_grant_add(one, &g, UID_ROOT) > 0 ? 0 : -EINVAL;
    for (int i = 0; err == 0 && i < 15; i++) {
        char text[64];
        ksnprintf(text, sizeof text, "read " DIR "/g%02d", i);
        err = agent_grant_parse(text, &g) && agent_grant_add(many, &g, UID_ROOT) > 0 ? 0
                                                                                   : -EINVAL;
    }
    if (err == 0 && agent_grant_parse("read " DIR, &g))
        err = (int)agent_grant_add(many, &g, UID_ROOT) > 0 ? 0 : -EINVAL;
    if (err < 0) {
        kbench_fail(kb, "can't make the agents: %d", err);
    } else {
        cred_set_current((struct cred){ e.uid, e.gid, one });
        kbench_time(kb, "open_close_agent_1_grant", open_close, kb);
        cred_set_current((struct cred){ e.uid, e.gid, many });
        kbench_time(kb, "open_close_agent_16_grants", open_close, kb);
        kbench_time(kb, "stat_agent_16_grants", stat_file, kb);
        cred_set_current((struct cred){ e.uid, e.gid, none });
        kbench_time(kb, "open_refused_agent_0_grants", open_refused, kb);
        cred_set_current(saved);
        spawn_agent = one;
        spawn_cred = owner;
        kbench_time(kb, "spawn_wait_hello_agent", spawn_hello, kb);
        spawn_agent = 0;
        identity_cases(kb, &e, none);
    }
    cred_set_current(saved);
    if (none != 0)
        agent_remove(none, UID_ROOT);
    if (one != 0)
        agent_remove(one, UID_ROOT);
    if (many != 0)
        agent_remove(many, UID_ROOT);
    vfs_unlink(FILE);
    for (int i = 0; i < 16; i++) {
        ksnprintf(path, sizeof path, DIR "/g%02d", i);
        vfs_rmdir(path);
    }
    vfs_rmdir(DIR);
    account_delete(OWNER);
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
    spawn_agent = 0;
    kbench_time(kb, "spawn_wait_hello", spawn_hello, kb);
    cred_set_current(saved);
    vfs_unlink(FILE);
    vfs_rmdir(DIR);
    agent_cases(kb);
}
