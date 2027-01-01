/*
 * agents_test.c - the agent identity, its grants, its records, and the
 * security log's flood protection (G8; security/agents.h, docs/AGENTS.md).
 *
 * Most checks act AS the agent from this kernel thread: a thread's cred
 * carries the agent like a program's (proc/cred.h), and the VFS, the
 * network and the gate look only at that. What only a program can show -
 * the system call gate, inheritance through SYS_SPAWN, a handle taken
 * away - runs user/programs/agenttest.c as the agent.
 *
 *   agents_are_made_only_for_people_with_good_names
 *   agent_identity_is_inherited_and_cannot_be_dropped_or_forged
 *   agent_folder_grants_confine_every_spelling      .., links, rename out,
 *                                                   hard links, binds,
 *                                                   mounts, read-only
 *   agent_program_gets_only_its_lot                 agenttest check
 *   agent_revocation_closes_open_files              agenttest hold
 *   agent_revocation_ends_mapped_files              agenttest map
 *   agent_revocation_during_a_file_map_still_ends_the_mapping  (K430 review)
 *   agent_timed_grant_ends_by_itself
 *   agent_network_needs_a_grant_or_a_rule
 *   agent_calls_outside_its_lot_are_refused
 *   agent_pause_resume_and_stop
 *   agent_pause_holds_against_sched_resume          audit 8, K980
 *   agent_removed_ends_a_program_started_during_its_stop   K982
 *   agent_grant_added_while_the_expiry_thread_looks_still_ends  K981
 *   agent_console_input_and_mode_are_refused        G8b: the console is
 *                                                   the person's
 *   agent_stop_key_pauses_every_agent               G8b: Ctrl+Alt+Pause
 *   agent_record_flood_stays_its_own                the quota per principal
 *   agent_asks_and_only_its_person_answers          TK5b: ask, allow
 *   agent_denied_question_keeps_it_quiet            deny, the setting, quiet
 *   agent_question_expires_or_is_withdrawn          no answer; a stop
 *   only_the_systems_services_record_refusals_for_agents  K1433
 *   agent_question_names_the_folder_it_gets         a link or .. refused;
                                                    a grant that can't be
                                                    made ends the question
 *   security_reports_have_a_budget_per_account
 *   security_logs_rotate_keeping_old_copies
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "security/agents.h"
#include "security/security.h"
#include "proc/process.h"
#include "proc/port.h"
#include "proc/object.h"
#include "proc/syscall_memory.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "session/session.h"
#include "fs/vfs.h"
#include "net/firewall.h"
#include "net/netaccess.h"
#include "abi/socket.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "abi/syscall.h"
#include "abi/clipboard.h"
#include "abi/pipe.h"
#include "abi/hwinfo.h"
#include "abi/input.h"
#include "input/input.h"

#define ROOT_DIR  "/tmp/ktag"
#define IN        ROOT_DIR "/in"
#define OUT       ROOT_DIR "/out"
#define OWNER     "ktagentowner"

struct fixture {
    uint32_t uid, gid;
    struct cred owner;
};

/* An account for the agents to act for, and the folders, made as it. */
static bool setup(struct fixture *f)
{
    memset(f, 0, sizeof *f);
    struct account_entry e;
    if (account_by_name(OWNER, &e)) {
        f->uid = e.uid;
    } else if (account_create(OWNER, "agents test password 1", &f->uid) < 0) {
        return false;
    }
    if (!account_by_uid(f->uid, &e))
        return false;
    f->gid = e.gid;
    f->owner = (struct cred){ f->uid, f->gid, 0 };
    vfs_mkdir(ROOT_DIR);
    vfs_chown(ROOT_DIR, f->uid, f->gid);
    struct cred saved = cred_set_current(f->owner);
    vfs_mkdir(IN);
    vfs_mkdir(OUT);
    struct vfs_file *file;
    bool ok = vfs_open(IN "/a", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file) == 0;
    if (ok)
        vfs_close(file);
    ok = ok && vfs_open(OUT "/x", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file) == 0;
    if (ok)
        vfs_close(file);
    cred_set_current(saved);
    return ok;
}

/* Everything under ROOT_DIR, a few levels (what the tests make). */
static void remove_tree(const char *path, int depth)
{
    struct vfs_file *dir;
    if (depth > 4 || vfs_open(path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW, &dir) < 0) {
        vfs_unlink(path);
        return;
    }
    /* (On the heap: the kernel stack can't hold a folder's names at
     * every level.) */
    struct file_entry *e = kmalloc(sizeof *e);
    char (*names)[64] = kmalloc(16 * 64);
    size_t n = 0;
    while (e != NULL && names != NULL && n < 16 && vfs_readdir(dir, e) == 1)
        strlcpy(names[n++], e->name, 64);
    vfs_close(dir);
    kfree(e);
    for (size_t i = 0; i < n; i++) {
        char child[FILE_PATH_MAX];
        ksnprintf(child, sizeof child, "%s/%s", path, names[i]);
        remove_tree(child, depth + 1);
    }
    kfree(names);
    vfs_rmdir(path);
}

static void teardown(void)
{
    remove_tree(ROOT_DIR, 0);
    account_delete(OWNER);
}

static int64_t grant_text(uint32_t id, const char *text)
{
    struct agent_grant g;
    if (!agent_grant_parse(text, &g))
        return -EINVAL;
    return agent_grant_add(id, &g, UID_ROOT);
}

/* As agent `id` (the owner's account): an open's result. */
static int open_as(const struct fixture *f, uint32_t id, const char *path, unsigned flags)
{
    struct cred saved = cred_set_current((struct cred){ f->uid, f->gid, id });
    struct vfs_file *file;
    int err = vfs_open(path, flags, &file);
    if (err == 0)
        vfs_close(file);
    cred_set_current(saved);
    return err;
}

/* Does agent `id` hold a record of `kind` (and result `result`)? */
static bool has_record(uint32_t id, uint32_t kind, int32_t result)
{
    struct agent_record *r = kmalloc(sizeof *r * AGENT_RECORDS_KEPT);
    if (r == NULL)
        return false;
    long n = agent_records_copy(id, r, AGENT_RECORDS_KEPT, 0);
    bool found = false;
    for (long i = 0; i < n; i++)
        found |= r[i].kind == kind && r[i].result == result;
    kfree(r);
    return found;
}

static bool has_detail(uint32_t id, const char *words);

static int finish(struct process *p, uint64_t ms)
{
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -ETIMEDOUT;
    }
    process_release(p);
    return code;
}

/* ------------------------------------------------------------- identity -- */

KTEST(agents_are_made_only_for_people_with_good_names)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0, id2 = 0, again = 0;
    KCHECK_EQ(agent_create("Bad Name", f.uid, UID_ROOT, &id), -EINVAL);
    KCHECK_EQ(agent_create("-dash", f.uid, UID_ROOT, &id), -EINVAL);
    KCHECK_EQ(agent_create("ktag", UID_ROOT, UID_ROOT, &id), -EINVAL);       /* never root */
    KCHECK_EQ(agent_create("ktag", ACCOUNT_SVC_UID_NETK, UID_ROOT, &id), -EINVAL);
    KCHECK_EQ(agent_create("ktag", 64000, UID_ROOT, &id), -EINVAL);          /* no account */
    KCHECK_EQ(agent_create("ktag", f.uid, UID_ROOT, &id), 0);
    KCHECK(id != 0);
    KCHECK_EQ(agent_create("ktag", f.uid, UID_ROOT, &id2), -EEXIST);
    struct agent_info info;
    KCHECK_EQ(agent_info_get(id, &info), 0);
    KCHECK_EQ(info.version, AGENT_INFO_VERSION);
    KCHECK_EQ(info.owner_uid, f.uid);
    KCHECK_EQ(info.grants, 0u);                         /* nothing to start with */
    KCHECK_EQ(info.state, AGENT_STATE_ACTIVE);
    KCHECK(has_record(id, AGENT_RECORD_CREATED, 0));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    KCHECK_EQ(agent_info_get(id, &info), -ESRCH);
    KCHECK_EQ(agent_create("ktag", f.uid, UID_ROOT, &again), 0);       /* name free again */
    KCHECK(again != id);                                /* an id is never reused */
    KCHECK_EQ(agent_remove(again, UID_ROOT), 0);
    teardown();
}

KTEST(agent_identity_is_inherited_and_cannot_be_dropped_or_forged)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t a = 0, b = 0;
    KCHECK_EQ(agent_create("ktag-a", f.uid, UID_ROOT, &a), 0);
    KCHECK_EQ(agent_create("ktag-b", f.uid, UID_ROOT, &b), 0);
    const char *argv[] = { "spin", "sleep" };
    struct process *p = NULL;
    /* Started as A: its cred says A, with the owner's account. */
    KCHECK_EQ(process_spawn_agent("spin", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, NULL, NULL,
                                  NULL, a, &p), 0);
    if (p != NULL) {
        KCHECK_EQ(process_cred(p).agent, a);
        KCHECK_EQ(process_cred(p).uid, f.uid);
        process_put(p);
        process_kill(p);
        finish(p, 5000);
    }
    /* Never as root, nor as another account: only the owner's. */
    struct cred root = CRED_ROOT;
    KCHECK_EQ(process_spawn_agent("spin", argv, 2, NULL, "/", 0, &root, NULL, NULL, NULL, a, &p),
              -EPERM);
    /* From A (this thread acting as it): its children are A, whatever
     * the call asks - not B, not "nobody", not root. */
    struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, a });
    KCHECK_EQ(process_spawn_agent("spin", argv, 2, NULL, "/", 0, NULL, NULL, NULL, NULL, b, &p),
              -EPERM);
    p = NULL;
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, &p), 0);
    if (p != NULL) {
        KCHECK_EQ(process_cred(p).agent, a);            /* the cred asked had none */
        process_put(p);
        process_kill(p);
        finish(p, 5000);
    }
    KCHECK_EQ(process_spawn_as("spin", argv, 2, NULL, "/", 0, &root, &p), -EPERM);
    cred_set_current(saved);
    KCHECK_EQ(agent_remove(a, UID_ROOT), 0);
    KCHECK_EQ(agent_remove(b, UID_ROOT), 0);
    /* A removed agent's id matches nothing: refused everything. */
    KCHECK_EQ(open_as(&f, a, "/bin/hello", FILE_READ), 0);     /* the system's: always */
    KCHECK_EQ(open_as(&f, a, IN "/a", FILE_READ), -EACCES);
    teardown();
}

/* ------------------------------------------------------------- folders -- */

KTEST(agent_folder_grants_confine_every_spelling)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-files", f.uid, UID_ROOT, &id), 0);
    /* Nothing yet: not even its own owner's files. */
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), -EACCES);
    int64_t read_grant = grant_text(id, "read " IN);
    KCHECK(read_grant > 0);
    KCHECK_EQ(grant_text(id, "read " IN), -EEXIST);
    KCHECK_EQ(grant_text(id, "read " IN "/a"), -ENOTDIR);
    KCHECK_EQ(grant_text(id, "read " ROOT_DIR "/missing"), -ENOENT);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), 0);
    KCHECK_EQ(open_as(&f, id, IN, FILE_READ | FILE_DIRECTORY), 0);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_WRITE), -EACCES);          /* read only */
    KCHECK_EQ(open_as(&f, id, IN "/new", FILE_WRITE | FILE_CREATE), -EACCES);
    KCHECK_EQ(open_as(&f, id, OUT "/x", FILE_READ), -EACCES);
    KCHECK_EQ(open_as(&f, id, IN "/../out/x", FILE_READ), -EACCES);
    KCHECK_EQ(open_as(&f, id, ROOT_DIR, FILE_READ | FILE_DIRECTORY), -EACCES);
    KCHECK_EQ(open_as(&f, id, "/bin/hello", FILE_READ), 0);           /* the system's */
    KCHECK(has_record(id, AGENT_RECORD_FILE, -EACCES));

    /* Links the owner made inside, leading out: absolute and relative. */
    struct cred saved = cred_set_current(f.owner);
    KCHECK_EQ(vfs_symlink(OUT "/x", IN "/abs"), 0);
    KCHECK_EQ(vfs_symlink("../out/x", IN "/rel"), 0);
    KCHECK_EQ(vfs_symlink("../out", IN "/dir"), 0);
    cred_set_current(saved);
    KCHECK_EQ(open_as(&f, id, IN "/abs", FILE_READ), -EACCES);
    KCHECK_EQ(open_as(&f, id, IN "/rel", FILE_READ), -EACCES);
    KCHECK_EQ(open_as(&f, id, IN "/dir/x", FILE_READ), -EACCES);

    /* Write: inside yes; out by rename or a hard link, no. */
    int64_t write_grant = grant_text(id, "write " IN);
    KCHECK(write_grant > 0);
    KCHECK_EQ(open_as(&f, id, IN "/new", FILE_WRITE | FILE_CREATE), 0);
    saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    KCHECK_EQ(vfs_mkdir(IN "/d"), 0);
    KCHECK_EQ(vfs_rename(IN "/new", OUT "/new"), -EACCES);
    KCHECK_EQ(vfs_rename(OUT "/x", IN "/x"), -EACCES);
    KCHECK_EQ(vfs_link(OUT "/x", IN "/hard"), -EACCES);
    KCHECK_EQ(vfs_link(IN "/new", OUT "/hard"), -EACCES);
    KCHECK_EQ(vfs_chmod(OUT "/x", 0777), -EACCES);
    KCHECK_EQ(vfs_unlink(OUT "/x"), -EACCES);
    KCHECK_EQ(vfs_symlink("/etc", OUT "/l"), -EACCES);
    KCHECK_EQ(vfs_unlink(IN "/new"), 0);
    cred_set_current(saved);

    /* A bind mount inside showing the folder outside: its place is
     * outside, whatever the path says. */
    KCHECK_EQ(vfs_mkdir(IN "/b"), 0);
    KCHECK_EQ(vfs_bind(IN "/b", OUT), 0);
    KCHECK_EQ(open_as(&f, id, IN "/b/x", FILE_READ), -EACCES);
    KCHECK_EQ(vfs_unmount(IN "/b"), 0);
    /* Another file system mounted inside: not the granted one. */
    struct filesystem *other = ramfs_create(f.uid, f.gid, 0755);
    KCHECK(other != NULL);
    KCHECK_EQ(vfs_mkdir(IN "/m"), 0);
    if (other != NULL && vfs_mount(IN "/m", other) == 0) {
        KCHECK_EQ(open_as(&f, id, IN "/m", FILE_READ | FILE_DIRECTORY), -EACCES);
        KCHECK_EQ(open_as(&f, id, IN "/m/y", FILE_WRITE | FILE_CREATE), -EACCES);
        KCHECK_EQ(vfs_unmount(IN "/m"), 0);
    }
    /* Taken back: at once. */
    KCHECK_EQ(agent_revoke(id, (uint32_t)write_grant, UID_ROOT), 0);
    KCHECK_EQ(agent_revoke(id, (uint32_t)write_grant, UID_ROOT), -ENOENT);
    KCHECK_EQ(open_as(&f, id, IN "/new2", FILE_WRITE | FILE_CREATE), -EACCES);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), 0);
    KCHECK(has_record(id, AGENT_RECORD_REVOKED, 0));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* Audit 17 F5: Search's index (~/.search) names every file the person can
 * see, on every disk: a grant on the folder around it must not hand an
 * agent those names. No grant covers it - not a read grant, not a write
 * grant, not one on the folder itself - and the record says why. */
KTEST(agent_grant_never_covers_the_search_index)
{
    struct fixture f;
    KCHECK(setup(&f));
    struct cred saved = cred_set_current(f.owner);
    KCHECK_EQ(vfs_mkdir(IN "/.search"), 0);
    KCHECK_EQ(vfs_mkdir(IN "/deep"), 0);
    KCHECK_EQ(vfs_mkdir(IN "/deep/.SEARCH"), 0);
    KCHECK_EQ(vfs_mkdir(IN "/.searching"), 0);
    struct vfs_file *file;
    static const char *const made[] = { IN "/.search/index", IN "/deep/.SEARCH/index",
                                        IN "/.searching/x" };
    for (size_t i = 0; i < sizeof made / sizeof made[0]; i++)
        if (vfs_open(made[i], FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file) == 0)
            vfs_close(file);
    cred_set_current(saved);
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-index", f.uid, UID_ROOT, &id), 0);
    KCHECK(grant_text(id, "write " IN) > 0);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), 0);             /* the rest: its own */
    KCHECK_EQ(open_as(&f, id, IN "/.searching/x", FILE_READ), 0);  /* only the exact name */
    KCHECK_EQ(open_as(&f, id, IN "/.search/index", FILE_READ), -EACCES);
    KCHECK_EQ(open_as(&f, id, IN "/.search", FILE_READ | FILE_DIRECTORY), -EACCES);
    KCHECK_EQ(open_as(&f, id, IN "/.search/index", FILE_WRITE), -EACCES);
    KCHECK_EQ(open_as(&f, id, IN "/.search/new", FILE_WRITE | FILE_CREATE), -EACCES);
    KCHECK_EQ(open_as(&f, id, IN "/deep/.SEARCH/index", FILE_READ), -EACCES);  /* any case */
    KCHECK_EQ(open_as(&f, id, IN "/deep/../.search/index", FILE_READ), -EACCES);
    KCHECK(has_detail(id, "the person's alone"));
    /* No second name for the index elsewhere, for the person or root
     * (review r2 I1, K1706): a hard link under a grant would hand it on. */
    saved = cred_set_current(f.owner);
    KCHECK_EQ(vfs_link(IN "/.search/index", IN "/idx"), -EPERM);
    KCHECK_EQ(vfs_link(IN "/deep/.SEARCH/index", IN "/idx"), -EPERM);
    KCHECK_EQ(vfs_link(IN "/a", IN "/a2"), 0);                  /* the rest: as ever */
    cred_set_current(saved);
    KCHECK_EQ(vfs_link(IN "/.search/index", IN "/idx"), -EPERM);
    vfs_unlink(IN "/a2");
    /* Not even a grant on the folder itself. */
    KCHECK(grant_text(id, "read " IN "/.search") > 0);
    KCHECK_EQ(open_as(&f, id, IN "/.search/index", FILE_READ), -EACCES);
    /* The person still reaches it. */
    KCHECK_EQ(open_as(&f, 0, IN "/.search/index", FILE_READ), 0);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* Audit 17 review M-1 (K1691): a name is not the folder. FAT gives
 * ".search" the 8.3 alias "SEARCH~1" and finds the entry by either, so a
 * rule on spellings alone let "IN/SEARCH~1/index" through a grant on IN.
 * The kernel compares what the parts reach (vfs_private_alias_locked):
 * every spelling of the alias is refused - reading, listing, writing,
 * creating inside, renaming it away - while a real folder "SEARCH" beside
 * it (another entry) and the rest of IN stay the agent's. exFAT, with no
 * aliases, is the control: there "SEARCH~1" is simply not there. */
/* How many of agent `id`'s records say `words` (with `right`, if not 0)? */
static long detail_count(uint32_t id, const char *words, uint32_t right)
{
    struct agent_record *r = kmalloc(sizeof *r * AGENT_RECORDS_KEPT);
    if (r == NULL)
        return -1;
    long n = agent_records_copy(id, r, AGENT_RECORDS_KEPT, 0);
    long found = 0;
    for (long i = 0; i < n; i++)
        found += strstr(r[i].detail, words) != NULL && (right == 0 || r[i].right == right);
    kfree(r);
    return found;
}

/* Review r2 M1 (K1704), through the real spawn path: a program of the
 * person's whose standard input is `file` (redirected at its start)
 * starts a program of agent `id` with no handles of its own given
 * (AGENT_SPAWN's way: std NULL, the person's program the parent). Does
 * the agent's program start holding it? -1 if the programs can't start. */
static int agent_child_inherits(const struct fixture *f, uint32_t id, struct vfs_file *file)
{
    struct spawn_std std;
    memset(&std, 0, sizeof std);
    std.object[0] = &file->object;
    std.rights[0] = RIGHT_READ;
    const char *argv[] = { "spin", "sleep" };
    struct process *person = NULL, *child = NULL;
    if (process_spawn_with("spin", argv, 2, NULL, "/", SPAWN_HOLD, &f->owner, &std,
                           &person) < 0)
        return -1;
    int held = -1;
    if (process_spawn_agent("spin", argv, 2, person, "/", SPAWN_HOLD, &f->owner, NULL, NULL,
                            NULL, id, &child) == 0) {
        struct kobject *object = NULL;
        uint32_t rights = 0;
        held = handle_get(&child->handles, 0, KOBJECT_ANY, 0, &object, &rights) == 0;
        if (held)
            kobject_put(object);
        process_put(child);
        process_kill(child);
        finish(child, 5000);
    }
    process_put(person);
    process_kill(person);
    finish(person, 5000);
    return held;
}

/* Audit 17 review M1 (K1691): a handle the person's own program opened
 * through the alias, handed to the agent through a port or left to its
 * program at a start, is judged like the agent's own open: refused. */
static void alias_handles(struct ktest_context *ktest_ctx, const struct fixture *f, uint32_t id,
                          const char *in)
{
    char path[128];
    struct vfs_file *alias = NULL, *plain = NULL;
    struct cred saved = cred_set_current(f->owner);
    ksnprintf(path, sizeof path, "%s/SEARCH~1/index", in);
    int opened = vfs_open(path, FILE_READ, &alias);
    ksnprintf(path, sizeof path, "%s/other/index", in);
    int opened_plain = vfs_open(path, FILE_READ, &plain);
    cred_set_current(saved);
    KCHECK_EQ(opened, 0);
    KCHECK_EQ(opened_plain, 0);
    const char *words = "a handle to the person's alone";
    long before = detail_count(id, words, 0);
    if (opened == 0) {
        KCHECK_EQ(agent_received_handle_check(id, &alias->object, RIGHT_READ), -EACCES);
        KCHECK_EQ(detail_count(id, words, 0), before + 1);
        KCHECK_EQ(agent_inherited_handle_check(id, false, 0, &alias->object, RIGHT_READ),
                  -EACCES);
        KCHECK_EQ(detail_count(id, words, 0), before + 2);
        vfs_close(alias);
    }
    if (opened_plain == 0) {             /* the rest of IN still goes */
        KCHECK_EQ(agent_received_handle_check(id, &plain->object, RIGHT_READ), 0);
        KCHECK_EQ(agent_inherited_handle_check(id, false, 0, &plain->object, RIGHT_READ), 0);
    }
    /* Through the real spawn path (review r2 M1): the person's program's
     * redirected standard input, left to an agent's program it starts. */
    saved = cred_set_current(f->owner);
    ksnprintf(path, sizeof path, "%s/SEARCH~1/index", in);
    opened = vfs_open(path, FILE_READ, &alias);
    struct vfs_file *outside = NULL;
    int opened_outside = vfs_open(OUT "/x", FILE_READ, &outside);
    cred_set_current(saved);
    KCHECK_EQ(opened, 0);
    KCHECK_EQ(opened_outside, 0);
    if (opened == 0) {
        before = detail_count(id, words, 0);
        KCHECK_EQ(agent_child_inherits(f, id, alias), 0);
        KCHECK(detail_count(id, words, 0) > before);
        vfs_close(alias);
    }
    if (opened_outside == 0) {           /* outside every grant */
        KCHECK_EQ(agent_child_inherits(f, id, outside), 0);
        vfs_close(outside);
    }
    if (opened_plain == 0) {
        KCHECK_EQ(agent_child_inherits(f, id, plain), 1);
        vfs_close(plain);
    }
}

static void alias_case(struct ktest_context *ktest_ctx, enum ktest_fs kind, const char *mount)
{
    struct fixture f;
    KCHECK(setup(&f));
    struct ktest_volume v;
    int err = ktest_volume_make(&v, kind, kind == KTEST_FS_FAT32 ? "ktagfat" : "ktagexf",
                                40u * 2048, mount);       /* FAT32 needs 65525 clusters */
    if (err == 0)
        err = ktest_volume_mount(&v);
    KCHECK_EQ(err, 0);
    if (err != 0) {
        teardown();
        return;
    }
    char in[64], path[128], to[128];
    ksnprintf(in, sizeof in, "%s/IN", mount);
    KCHECK_EQ(vfs_mkdir(in), 0);
    static const char *const dirs[] = { ".search", "SEARCH", "other" };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        ksnprintf(path, sizeof path, "%s/%s", in, dirs[i]);
        KCHECK_EQ(vfs_mkdir(path), 0);
        ksnprintf(path, sizeof path, "%s/%s/index", in, dirs[i]);
        struct vfs_file *file;
        int made = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file);
        KCHECK_EQ(made, 0);
        if (made == 0)
            vfs_close(file);
    }
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-alias", f.uid, UID_ROOT, &id), 0);
    char grant[96];
    ksnprintf(grant, sizeof grant, "write %s", in);
    KCHECK(grant_text(id, grant) > 0);
    /* The rest of IN, and a real folder named like the alias's basis. */
    ksnprintf(path, sizeof path, "%s/other/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), 0);
    ksnprintf(path, sizeof path, "%s/SEARCH/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), 0);
    ksnprintf(path, sizeof path, "%s/.search/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), -EACCES);
    /* (The volume's entries are root's, so the person's writes here are
     * refused by their modes too: the reads and the listing are what
     * show the rule; the record below says it decided.) */
    static const char *const aliases[] = { "SEARCH~1", "search~1", "Search~1" };
    int want = kind == KTEST_FS_FAT32 ? -EACCES : -ENOENT;
    const char *other_name = "another name for it";
    for (size_t i = 0; i < sizeof aliases / sizeof aliases[0]; i++) {
        ksnprintf(path, sizeof path, "%s/%s/index", in, aliases[i]);
        KCHECK_EQ(open_as(&f, id, path, FILE_READ), want);
        /* A write asks the agents' rule before the volume's modes: the
         * write's own record shows the rule decided (review L3). */
        long writes = detail_count(id, other_name, AGENT_RIGHT_WRITE);
        KCHECK_EQ(open_as(&f, id, path, FILE_WRITE), want);
        ksnprintf(path, sizeof path, "%s/%s/new", in, aliases[i]);
        KCHECK_EQ(open_as(&f, id, path, FILE_WRITE | FILE_CREATE), want);
        if (kind == KTEST_FS_FAT32)
            KCHECK(detail_count(id, other_name, AGENT_RIGHT_WRITE) >= writes + 2);
        ksnprintf(path, sizeof path, "%s/%s", in, aliases[i]);
        KCHECK_EQ(open_as(&f, id, path, FILE_READ | FILE_DIRECTORY), want);
    }
    /* A confined lookup below a handle on IN (FILE_BENEATH_OPEN). */
    {
        struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, id });
        struct vfs_file *base = NULL, *found = NULL;
        int opened = vfs_open(in, FILE_READ | FILE_DIRECTORY, &base);
        KCHECK_EQ(opened, 0);
        if (opened == 0) {
            int err = vfs_open_beneath(base, "SEARCH~1/index", FILE_READ, &found);
            if (err == 0)
                vfs_close(found);
            KCHECK_EQ(err, want);
            err = vfs_open_beneath(base, "other/index", FILE_READ, &found);
            if (err == 0)
                vfs_close(found);
            KCHECK_EQ(err, 0);
            vfs_close(base);
        }
        cred_set_current(saved);
    }
    if (kind == KTEST_FS_FAT32)
        alias_handles(ktest_ctx, &f, id, in);
    /* Moved away under another name it would be an ordinary folder. */
    ksnprintf(path, sizeof path, "%s/SEARCH~1", in);
    ksnprintf(to, sizeof to, "%s/taken", in);
    struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    int moved = vfs_rename(path, to);
    cred_set_current(saved);
    if (kind == KTEST_FS_FAT32) {
        KCHECK_EQ(moved, -EACCES);
        KCHECK(has_detail(id, "another name for it"));
    } else {
        KCHECK(moved < 0);                  /* not there at all */
        KCHECK(!has_detail(id, "another name for it"));
    }
    /* The person still reaches it by either name. */
    ksnprintf(path, sizeof path, "%s/.search/index", in);
    KCHECK_EQ(open_as(&f, 0, path, FILE_READ), 0);
    if (kind == KTEST_FS_FAT32) {
        ksnprintf(path, sizeof path, "%s/SEARCH~1/index", in);
        KCHECK_EQ(open_as(&f, 0, path, FILE_READ), 0);
    }
    /* Deeper (IN/other/.search), and at the volume's root: a private
     * folder whose parent is the file system's root (review L3). */
    ksnprintf(path, sizeof path, "%s/other/.search", in);
    KCHECK_EQ(vfs_mkdir(path), 0);
    ksnprintf(path, sizeof path, "%s/.search", mount);
    KCHECK_EQ(vfs_mkdir(path), 0);
    static const char *const deeper[] = { "IN/other/.search/index", ".search/index" };
    for (size_t i = 0; i < 2; i++) {
        ksnprintf(path, sizeof path, "%s/%s", mount, deeper[i]);
        struct vfs_file *file;
        int made = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file);
        KCHECK_EQ(made, 0);
        if (made == 0)
            vfs_close(file);
    }
    ksnprintf(grant, sizeof grant, "read %s", mount);
    KCHECK(grant_text(id, grant) > 0);
    ksnprintf(path, sizeof path, "%s/IN/other/index", mount);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), 0);
    long before = detail_count(id, other_name, AGENT_RIGHT_READ);
    ksnprintf(path, sizeof path, "%s/IN/other/SEARCH~1/index", mount);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), want);
    ksnprintf(path, sizeof path, "%s/SEARCH~1/index", mount);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), want);
    if (kind == KTEST_FS_FAT32)
        KCHECK(detail_count(id, other_name, AGENT_RIGHT_READ) >= before + 2);
    /* The private-name cache (K1702) forgets a folder once a name on the
     * volume moves: IN/third read (kept as holding none), then a folder
     * in it renamed to .search - its alias is refused at once. (The
     * mkdir above did the same for IN/other, read before it.) */
    ksnprintf(path, sizeof path, "%s/third", in);
    KCHECK_EQ(vfs_mkdir(path), 0);
    ksnprintf(path, sizeof path, "%s/third/later", in);
    KCHECK_EQ(vfs_mkdir(path), 0);
    static const char *const third[] = { "third/index", "third/later/index" };
    for (size_t i = 0; i < 2; i++) {
        ksnprintf(path, sizeof path, "%s/%s", in, third[i]);
        struct vfs_file *file;
        int made = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file);
        KCHECK_EQ(made, 0);
        if (made == 0)
            vfs_close(file);
    }
    ksnprintf(path, sizeof path, "%s/third/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), 0);
    ksnprintf(path, sizeof path, "%s/third/later/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), 0);
    /* Review r2 L1 (K1705): the person's handle on third/later/index,
     * judged at the path it was opened at - then that folder becomes
     * third/.search: the handle is refused, not judged at the old path. */
    struct vfs_file *handle_moved = NULL;
    saved = cred_set_current(f.owner);
    int opened_moved = vfs_open(path, FILE_READ, &handle_moved);
    cred_set_current(saved);
    KCHECK_EQ(opened_moved, 0);
    if (opened_moved == 0)
        KCHECK_EQ(agent_received_handle_check(id, &handle_moved->object, RIGHT_READ), 0);
    ksnprintf(path, sizeof path, "%s/third/later", in);
    ksnprintf(to, sizeof to, "%s/third/.search", in);
    KCHECK_EQ(vfs_rename(path, to), 0);
    ksnprintf(path, sizeof path, "%s/third/SEARCH~1/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), want);
    if (opened_moved == 0) {
        KCHECK_EQ(agent_received_handle_check(id, &handle_moved->object, RIGHT_READ), -EACCES);
        KCHECK(has_detail(id, "moved or replaced since it was opened"));
        vfs_close(handle_moved);
    }
    /* Review r2 L2: every other call that can bring a private name into
     * a folder the cache knows as holding none - a file created as
     * .search, a file replacing onto a free .search, a folder moved in
     * from another folder. Each folder warmed by the agent first. */
    static const char *const warm[] = { "d4", "d5", "d6", "d7" };
    for (size_t i = 0; i < 4; i++) {
        ksnprintf(path, sizeof path, "%s/%s", in, warm[i]);
        KCHECK_EQ(vfs_mkdir(path), 0);
        ksnprintf(path, sizeof path, "%s/%s/index", in, warm[i]);
        struct vfs_file *file;
        int made = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file);
        KCHECK_EQ(made, 0);
        if (made == 0)
            vfs_close(file);
    }
    /* Warmed right before each change: any other name made since would
     * have made the entry stale by itself. */
    ksnprintf(path, sizeof path, "%s/d4/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), 0);
    ksnprintf(path, sizeof path, "%s/d4/.search", in);          /* made by an open */
    struct vfs_file *made_file;
    int made = vfs_open(path, FILE_WRITE | FILE_CREATE, &made_file);
    KCHECK_EQ(made, 0);
    if (made == 0)
        vfs_close(made_file);
    ksnprintf(path, sizeof path, "%s/d4/SEARCH~1", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), want);
    ksnprintf(path, sizeof path, "%s/d5/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), 0);
    ksnprintf(path, sizeof path, "%s/d6/index", in);            /* replaced onto it */
    ksnprintf(to, sizeof to, "%s/d5/.search", in);
    KCHECK_EQ(vfs_replace(path, to), 0);
    ksnprintf(path, sizeof path, "%s/d5/SEARCH~1", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), want);
    ksnprintf(path, sizeof path, "%s/d7/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), 0);
    ksnprintf(path, sizeof path, "%s/d6/none", in);             /* d6 warmed */
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), -ENOENT);
    ksnprintf(path, sizeof path, "%s/d7", in);                  /* moved in */
    ksnprintf(to, sizeof to, "%s/d6/.search", in);
    KCHECK_EQ(vfs_rename(path, to), 0);
    ksnprintf(path, sizeof path, "%s/d6/SEARCH~1/index", in);
    KCHECK_EQ(open_as(&f, id, path, FILE_READ), want);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    ktest_volume_drop(&v);
    teardown();
}

KTEST(agent_grant_never_covers_the_search_index_by_another_name)
{
    alias_case(ktest_ctx, KTEST_FS_FAT32, "/tmp/ktagfat");
    alias_case(ktest_ctx, KTEST_FS_EXFAT, "/tmp/ktagexf");
}

/* ------------------------------------------------------ from a program -- */

KTEST(agent_program_gets_only_its_lot)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-prog", f.uid, UID_ROOT, &id), 0);
    KCHECK(grant_text(id, "write " IN) > 0);
    /* One of the person's programs, not the agent's. */
    const char *sargv[] = { "spin", "sleep" };
    struct process *person = NULL;
    KCHECK_EQ(process_spawn_as("spin", sargv, 2, NULL, "/", SPAWN_HOLD, &f.owner, &person), 0);
    char pid[24];
    ksnprintf(pid, sizeof pid, "%ld", person != NULL ? (long)process_pid(person) : 1L);
    const char *argv[] = { "agenttest", "check", IN, OUT, pid };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 5, NULL, IN, 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    if (p != NULL)
        KCHECK_EQ(finish(p, 30000), 0);
    if (person != NULL) {
        KCHECK(process_cred(person).agent == 0);
        process_put(person);
        process_kill(person);
        finish(person, 5000);
    }
    KCHECK(has_record(id, AGENT_RECORD_CALL, -EACCES));
    KCHECK(has_record(id, AGENT_RECORD_NET, -EACCES));
    /* K889: its signal to the person's program was refused AND recorded,
     * saying the rule (before: a bare -EPERM, unseen). */
    KCHECK(has_record(id, AGENT_RECORD_CALL, -EPERM));
    KCHECK(has_detail(id, "not a program of the same agent"));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* K1 (docs/TRANSFERS.md section 11): a port message carries the account
 * and agent its sender ran as, filled by the kernel - for an agent's
 * program, for the person's own program, and the kernel's own message. */
KTEST(a_port_message_says_which_account_and_agent_sent_it)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-port", f.uid, UID_ROOT, &id), 0);
    char uid[16];
    ksnprintf(uid, sizeof uid, "%u", f.uid);
    const char *argv[] = { "agenttest", "port", uid };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 3, NULL, "/", 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    if (p != NULL)
        KCHECK_EQ(finish(p, 30000), 0);
    p = NULL;
    KCHECK_EQ(process_spawn_as("agenttest", argv, 3, NULL, "/", 0, &f.owner, &p), 0);
    if (p != NULL)
        KCHECK_EQ(finish(p, 30000), 0);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);

    /* In the kernel: port_send is the kernel's (root, no agent), or
     * marked unknown for a made-up pid; port_send_as keeps what it's given. */
    struct port *port = port_create();
    KCHECK(port != NULL);
    if (port != NULL) {
        char byte = 1;
        KCHECK_EQ(port_send(port, &byte, 1, 0, NULL, 0), 0);
        KCHECK_EQ(port_send(port, &byte, 1, 77, NULL, 0), 0);
        KCHECK_EQ(port_send_as(port, &byte, 1, 78, 1234, 9, NULL, 0), 0);
        struct port_message *m = NULL;
        uint32_t want_uid[3] = { UID_ROOT, PORT_UID_UNKNOWN, 1234 };
        uint32_t want_agent[3] = { 0, 0, 9 };
        for (int i = 0; i < 3; i++) {
            m = NULL;
            KCHECK_EQ(port_receive(port, &m, timer_ticks()), 0);
            if (m == NULL)
                break;
            KCHECK_EQ(m->sender_uid, want_uid[i]);
            KCHECK_EQ(m->sender_agent, want_agent[i]);
            port_message_free(m);
        }
        kobject_put(&port->object);
    }
    teardown();
}

KTEST(agent_revocation_closes_open_files)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-hold", f.uid, UID_ROOT, &id), 0);
    int64_t g = grant_text(id, "read " IN);
    KCHECK(g > 0);
    const char *argv[] = { "agenttest", "hold", IN "/a" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 3, NULL, IN, 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    thread_sleep_ms(500);                       /* it has the file open by now */
    KCHECK_EQ(agent_revoke(id, (uint32_t)g, UID_ROOT), 0);
    if (p != NULL)
        KCHECK_EQ(finish(p, 10000), 0);         /* 0: its handle was taken away */
    KCHECK(has_record(id, AGENT_RECORD_CLOSED, 0));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* Audit 6: a file handle the agent parked in its own port's queue during
 * the revocation (no handle table held it) is refused at the receive. */
KTEST(agent_revocation_reaches_a_handle_parked_in_a_port)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-park", f.uid, UID_ROOT, &id), 0);
    int64_t g = grant_text(id, "read " IN);
    KCHECK(g > 0);
    const char *argv[] = { "agenttest", "park", IN "/a" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 3, NULL, IN, 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    thread_sleep_ms(500);                       /* parked by now */
    KCHECK_EQ(agent_revoke(id, (uint32_t)g, UID_ROOT), 0);
    if (p != NULL)
        KCHECK_EQ(finish(p, 10000), 0);         /* 0: received without the handle */
    KCHECK(has_record(id, AGENT_RECORD_FILE, -EACCES));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* Audit 6: a second name is a way to write a file, so an agent needs a
 * write grant on the file itself - read ~/Documents plus write ~/Scratch
 * once let it link a document into Scratch and change it there. */
KTEST(agent_hard_link_needs_a_write_grant_on_the_file)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-link", f.uid, UID_ROOT, &id), 0);
    KCHECK(grant_text(id, "read " IN) > 0);
    KCHECK(grant_text(id, "write " OUT) > 0);
    struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    KCHECK_EQ(vfs_link(IN "/a", OUT "/hard"), -EACCES);
    cred_set_current(saved);
    KCHECK(grant_text(id, "write " IN) > 0);
    saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    KCHECK_EQ(vfs_link(IN "/a", OUT "/hard"), 0);   /* both writable: allowed */
    KCHECK_EQ(vfs_unlink(OUT "/hard"), 0);
    cred_set_current(saved);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* K430: a file the agent mapped (its handle closed: the mapping alone
 * holds it) stays mapped while a grant left covers it - here when another
 * grant on the same volume is taken back - and is unmapped, with a
 * record, when the one covering it goes. */
KTEST(agent_revocation_ends_mapped_files)
{
    struct fixture f;
    KCHECK(setup(&f));
    struct cred saved = cred_set_current(f.owner);
    struct vfs_file *file = NULL;
    KCHECK_EQ(vfs_open(IN "/m", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file), 0);
    if (file != NULL) {
        KCHECK_EQ(vfs_write(file, "mapped", 6), 6);
        vfs_close(file);
    }
    cred_set_current(saved);
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-map", f.uid, UID_ROOT, &id), 0);
    int64_t in = grant_text(id, "read " IN), out = grant_text(id, "read " OUT);
    KCHECK(in > 0 && out > 0);
    const char *argv[] = { "agenttest", "map", IN "/m" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 3, NULL, IN, 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    thread_sleep_ms(500);                       /* mapped and read by now */
    KCHECK_EQ(agent_revoke(id, (uint32_t)out, UID_ROOT), 0);
    int code = -1;
    /* Still covered by IN's grant: still mapped, still waiting. */
    KCHECK(p != NULL && process_wait(p, &code, false, timer_deadline_ms(300)) != 0);
    KCHECK(!has_record(id, AGENT_RECORD_CLOSED, 0));
    KCHECK_EQ(agent_revoke(id, (uint32_t)in, UID_ROOT), 0);
    if (p != NULL)
        KCHECK_EQ(finish(p, 10000), 0);         /* 0: its mapping was ended */
    KCHECK(has_record(id, AGENT_RECORD_CLOSED, 0));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/*
 * K430 review: a revocation while the agent's program is inside its file
 * map - the handle taken, the mapping not added yet. The test's hook
 * holds the map there; the revocation must wait for it and then end the
 * mapping. Before, the revocation closed the handle, looked at the
 * mappings (none yet) and returned; the map then added a mapping of a
 * file no grant covered, for good.
 */
static int map_hooked;

static void slow_map(struct process *p)
{
    (void)p;
    if (__atomic_exchange_n(&map_hooked, 1, __ATOMIC_ACQ_REL) == 0)
        thread_sleep_ms(400);           /* the revocation comes meanwhile */
}

KTEST(agent_revocation_during_a_file_map_still_ends_the_mapping)
{
    struct fixture f;
    KCHECK(setup(&f));
    struct cred saved = cred_set_current(f.owner);
    struct vfs_file *file = NULL;
    KCHECK_EQ(vfs_open(IN "/m", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file), 0);
    if (file != NULL) {
        KCHECK_EQ(vfs_write(file, "mapped", 6), 6);
        vfs_close(file);
    }
    cred_set_current(saved);
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-maprace", f.uid, UID_ROOT, &id), 0);
    int64_t in = grant_text(id, "read " IN);
    KCHECK(in > 0);
    __atomic_store_n(&map_hooked, 0, __ATOMIC_RELEASE);
    memory_test_agent_map_hook(slow_map);
    const char *argv[] = { "agenttest", "map", IN "/m" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 3, NULL, IN, 0, &f.owner, NULL, NULL, NULL,
                                  id, &p), 0);
    for (int i = 0; i < 500 && __atomic_load_n(&map_hooked, __ATOMIC_ACQUIRE) == 0; i++)
        thread_sleep_ms(10);
    KCHECK_EQ(__atomic_load_n(&map_hooked, __ATOMIC_ACQUIRE), 1);
    KCHECK_EQ(agent_revoke(id, (uint32_t)in, UID_ROOT), 0);     /* inside the map */
    memory_test_agent_map_hook(NULL);
    if (p != NULL) {
        /* The mapping was ended as it was made, so the program's first
         * read of it faults (or, had it read before, the loop sees it
         * end: 0). Not: still mapped after 10 s (-ETIMEDOUT; it would
         * give 1 after 20 s), the map refused (2), or a wrong view (3). */
        int code = finish(p, 10000);
        KCHECK(code != -ETIMEDOUT && code != 1 && code != 2 && code != 3);
    }
    KCHECK(has_record(id, AGENT_RECORD_CLOSED, 0));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

KTEST(agent_timed_grant_ends_by_itself)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-timed", f.uid, UID_ROOT, &id), 0);
    KCHECK(grant_text(id, "read " IN " for 1s") > 0);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), 0);
    thread_sleep_ms(1100);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), -EACCES);   /* the check knows */
    struct agent_info info;
    for (int i = 0; i < 40 && agent_info_get(id, &info) == 0 && info.grants > 0; i++)
        thread_sleep_ms(50);
    KCHECK_EQ(info.grants, 0u);                 /* and the thread took it out */
    KCHECK(has_record(id, AGENT_RECORD_EXPIRED, 0));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* Is the grant-expiry thread waiting (within `ms`) with a deadline
 * (`timed`), or idle without one? */
static bool expiry_waits(bool timed, uint64_t ms)
{
    static struct thread_wait_info w[512];
    uint64_t until = timer_uptime_ms() + ms;
    do {
        size_t n = thread_wait_snapshot(w, 512);
        for (size_t i = 0; i < n; i++)
            if (strcmp(w[i].name, "agent-grants") == 0 && w[i].has_deadline == timed &&
                (timed || w[i].idle))
                return true;
        thread_sleep_ms(10);
    } while (timer_uptime_ms() < until);
    return false;
}

/* K938: a timed grant taken back, or its agent removed, and the expiry
 * thread rests again at once: before, it slept on towards the grant's
 * end (an hour here), a timed wait for a grant that was gone. */
KTEST(agent_timed_grant_taken_back_lets_the_expiry_thread_rest)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-rest", f.uid, UID_ROOT, &id), 0);
    int64_t g = grant_text(id, "read " IN " for 1h");
    bool timed = g > 0 && expiry_waits(true, 2000);
    bool revoked = g > 0 && agent_revoke(id, (uint32_t)g, UID_ROOT) == 0;
    bool rested = expiry_waits(false, 2000);
    g = grant_text(id, "read " IN " for 1h");
    bool timed_again = g > 0 && expiry_waits(true, 2000);
    bool removed = agent_remove(id, UID_ROOT) == 0;
    bool rested_again = expiry_waits(false, 2000);
    teardown();
    KCHECK(timed);
    KCHECK(revoked);
    KCHECK(rested);                     /* taken back: nothing timed is left */
    KCHECK(timed_again);
    KCHECK(removed);
    KCHECK(rested_again);               /* the agent removed with it */
}

/* Review of K938: a timed grant added while the expiry thread is between
 * its look for the next end and its wait is not missed. The hook adds it
 * there, once; before, the thread went to its idle wait with the kick
 * already spent, and the grant's end waited for some later kick. */
static uint32_t gap_agent;
static bool gap_armed;
static volatile int64_t gap_grant;

static void grant_in_the_gap(void)
{
    if (__atomic_exchange_n(&gap_armed, false, __ATOMIC_ACQ_REL))
        gap_grant = grant_text(gap_agent, "read " IN " for 1h");
}

KTEST(agent_timed_grant_added_between_look_and_wait_is_not_missed)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-gap", f.uid, UID_ROOT, &id), 0);
    int64_t first = grant_text(id, "read " IN " for 1h");
    bool timed = first > 0 && expiry_waits(true, 2000);
    gap_agent = id;
    gap_grant = 0;
    __atomic_store_n(&gap_armed, true, __ATOMIC_RELEASE);
    agents_set_expiry_gap_hook_for_tests(grant_in_the_gap);
    /* Taken back: the thread wakes, finds nothing timed, and the hook
     * adds the second grant before it waits. */
    bool revoked = first > 0 && agent_revoke(id, (uint32_t)first, UID_ROOT) == 0;
    uint64_t until = timer_uptime_ms() + 2000;
    while (__atomic_load_n(&gap_armed, __ATOMIC_ACQUIRE) && timer_uptime_ms() < until)
        thread_sleep_ms(5);
    bool hooked = !__atomic_load_n(&gap_armed, __ATOMIC_ACQUIRE);
    agents_set_expiry_gap_hook_for_tests(NULL);
    __atomic_store_n(&gap_armed, false, __ATOMIC_RELEASE);
    bool seen = expiry_waits(true, 2000);       /* it waits for the new grant's end */
    bool removed = agent_remove(id, UID_ROOT) == 0;
    teardown();
    KCHECK(timed);
    KCHECK(revoked);
    KCHECK(removed);
    KCHECK(hooked);
    KCHECK(gap_grant > 0);
    KCHECK(seen);
}

/* ------------------------------------------------------------- network -- */

KTEST(agent_network_needs_a_grant_or_a_rule)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-net", f.uid, UID_ROOT, &id), 0);
    uint32_t local = NET_IPV4(127, 0, 0, 1);
    struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    KCHECK_EQ(netaccess_check("a socket"), -EACCES);           /* no grant: no network */
    cred_set_current(saved);
    KCHECK(grant_text(id, "net tcp to 127.0.0.1 port 7") > 0);
    saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    KCHECK_EQ(netaccess_check("a socket"), 0);
    KCHECK_EQ(firewall_outgoing(FIREWALL_TCP, local, 7, true), 0);
    KCHECK_EQ(firewall_outgoing(FIREWALL_TCP, local, 8, true), -EACCES);
    KCHECK_EQ(firewall_outgoing(FIREWALL_UDP, local, 7, true), -EACCES);
    KCHECK_EQ(firewall_outgoing(FIREWALL_ICMP, local, 0, true), -EACCES);
    cred_set_current(saved);
    /* Root's rules about it: an allow adds, a block wins. */
    struct net_fw_rule2 allow, block;
    KCHECK(net_fw_rule2_parse("allow out tcp 9 to 127.0.0.1 agent ktag-net", &allow));
    KCHECK_EQ(allow.subject_kind, NET_FW_SUBJECT_AGENT);
    char text[NET_FW_RULE2_TEXT_MAX];
    net_fw_rule2_format(&allow, text, sizeof text);
    struct net_fw_rule2 back;
    KCHECK(net_fw_rule2_parse(text, &back));
    KCHECK(net_fw_rule2_same(&allow, &back));
    KCHECK(!net_fw_rule2_parse("allow in tcp 9 agent ktag-net", &back));   /* out only */
    KCHECK(net_fw_rule2_parse("block out tcp 7 to 127.0.0.1 agent ktag-net", &block));
    int64_t allow_id = firewall_rule_add(&allow, false);
    KCHECK(allow_id > 0);
    saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    KCHECK_EQ(firewall_outgoing(FIREWALL_TCP, local, 9, true), 0);
    cred_set_current(saved);
    int64_t block_id = firewall_rule_add(&block, false);
    KCHECK(block_id > 0);
    saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    KCHECK_EQ(firewall_outgoing(FIREWALL_TCP, local, 7, true), -EACCES);
    cred_set_current(saved);
    /* Another program is not that agent: the block isn't about it. */
    KCHECK_EQ(firewall_outgoing(FIREWALL_TCP, local, 7, true), 0);
    if (allow_id > 0)
        KCHECK_EQ(firewall_rule_remove((uint32_t)allow_id), 0);
    if (block_id > 0)
        KCHECK_EQ(firewall_rule_remove((uint32_t)block_id), 0);
    KCHECK(has_record(id, AGENT_RECORD_NET, -EACCES));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

KTEST(agent_calls_outside_its_lot_are_refused)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-calls", f.uid, UID_ROOT, &id), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_FILE_OPEN, 0), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_SPAWN, 0), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_SOCKET, 0), 0);       /* decided at the socket */
    /* Every program's sockets (netstat) are other programs' business,
     * as the connection log is (K410). */
    KCHECK_EQ(agent_syscall_gate(id, SYS_SOCKET, SOCKET_LIST), -EACCES);
    /* SOCKET_LIST's number means nothing to other calls: handle 14, a
     * 14-byte read, exit code 14 (a review found these refused). */
    KCHECK_EQ(agent_syscall_gate(id, SYS_HANDLE_CLOSE, SOCKET_LIST), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_FILE_READ, SOCKET_LIST), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_SLEEP, SOCKET_LIST), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_EXIT, SOCKET_LIST), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_PORT_SEND, SOCKET_LIST), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_HWINFO, SOCKET_LIST), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CLIPBOARD_GET, 0), -EACCES);
    /* the clipboard's history: not even its list (the person's own) */
    KCHECK_EQ(agent_syscall_gate(id, SYS_CLIPBOARD_HISTORY, CLIPBOARD_HISTORY_LIST), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CLIPBOARD_HISTORY, CLIPBOARD_HISTORY_CONFIG_GET),
              -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_DISPLAY_OPEN, 0), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_INPUT_OPEN, 0), -EACCES);
    /* The keys held right now and the pointer (K1072: SYS_INPUT_STATE's
     * root exception in proc/syscall_input.c asks no agent question;
     * this gate, before the call runs, is what keeps an agent out of
     * it - and an agent never has root's uid either, docs/AGENTS.md). */
    KCHECK_EQ(agent_syscall_gate(id, SYS_INPUT_STATE, 0), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_INPUT_READ, 0), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_PORT_LOOKUP, 0), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_SESSION, 0), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_PROCESS_END, 0), -EACCES);
    /* The camera: never, not even its INFO (docs/CAMERA.md). */
    KCHECK_EQ(agent_syscall_gate(id, SYS_CAMERA, CAMERA_INFO), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CAMERA, CAMERA_OPEN), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_SECURITY, SECURITY_ALLOW), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_SECURITY, AGENT_SELF), 0);
    /* The random generator: an agent may read what it is built on, never
     * fold the person's input in (the person's own act, not a loop's). */
    KCHECK_EQ(agent_syscall_gate(id, SYS_HWINFO, HWINFO_RANDOM), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_SECURITY, SECURITY_RANDOM_FOLD), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_NET, NET_DNS), -EACCES);   /* no network grant */
    KCHECK(grant_text(id, "net udp to 10.0.2.3 port 53") > 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_NET, NET_DNS), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_NET, NET_OFF), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_COUNT + 5, 0), -EACCES);
    KCHECK(has_record(id, AGENT_RECORD_CALL, -EACCES));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* Does agent `id` hold a record whose detail contains `words`? */
static bool has_detail(uint32_t id, const char *words)
{
    struct agent_record *r = kmalloc(sizeof *r * AGENT_RECORDS_KEPT);
    if (r == NULL)
        return false;
    long n = agent_records_copy(id, r, AGENT_RECORDS_KEPT, 0);
    bool found = false;
    for (long i = 0; i < n; i++)
        found |= strstr(r[i].detail, words) != NULL;
    kfree(r);
    return found;
}

/* G8b: the console is the person's. An agent may write to it; it may not
 * read what is typed there (only input handed to it: a pipe, a file),
 * change its mode (which would switch Ctrl+C off), or read or type into a
 * terminal window. Each refusal is recorded, saying why. */
KTEST(agent_console_input_and_mode_are_refused)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-console", f.uid, UID_ROOT, &id), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_WRITE, 0), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_INFO, 0), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_READ, 0), -EACCES);
    KCHECK(has_detail(id, "typed input"));
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_MODE, CONSOLE_MODE_GET), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_MODE, CONSOLE_MODE_GET_TERMINAL), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_MODE, CONSOLE_MODE_SET), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_MODE, CONSOLE_MODE_SET_FLUSH), -EACCES);
    KCHECK(has_detail(id, "mode (Ctrl+C"));
    /* Job control (G8d): the keyboard's owner and Ctrl+C are the person's. */
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SET), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_MODE, CONSOLE_INTERRUPTS), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_CONSOLE_MODE, CONSOLE_FOREGROUND_SIGNAL), -EACCES);
    KCHECK(has_detail(id, "which program has the keyboard"));
    KCHECK_EQ(agent_syscall_gate(id, SYS_TERMINAL_READ, 0), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_TERMINAL_WRITE, 0), -EACCES);
    KCHECK(has_detail(id, "terminal window"));
    /* K437: who has the keyboard may be asked (the answer hides every
     * other program); every other input call stays refused. */
    KCHECK_EQ(agent_syscall_gate(id, SYS_INPUT_CONFIG, INPUT_CONFIG_GET_OWNER), 0);
    KCHECK_EQ(agent_syscall_gate(id, SYS_INPUT_CONFIG, INPUT_CONFIG_GET), -EACCES);
    KCHECK_EQ(agent_syscall_gate(id, SYS_INPUT_CONFIG, INPUT_CONFIG_SET), -EACCES);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* ---------------------------------------------------------- the person -- */

KTEST(agent_pause_resume_and_stop)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-life", f.uid, UID_ROOT, &id), 0);
    const char *argv[] = { "spin", "sleep" };
    struct process *one = NULL, *two = NULL;
    KCHECK_EQ(process_spawn_agent("spin", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, NULL, NULL,
                                  NULL, id, &one), 0);
    KCHECK_EQ(agent_set_paused(id, true, UID_ROOT), 0);
    KCHECK_EQ(agent_set_paused(id, true, UID_ROOT), -EALREADY);
    if (one != NULL)
        KCHECK(process_is_suspended(one));
    /* One started while it is paused starts held. */
    KCHECK_EQ(process_spawn_agent("spin", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, NULL, NULL,
                                  NULL, id, &two), 0);
    if (two != NULL)
        KCHECK(process_is_suspended(two));
    struct agent_info info;
    KCHECK_EQ(agent_info_get(id, &info), 0);
    KCHECK_EQ(info.state, AGENT_STATE_PAUSED);
    KCHECK_EQ(info.processes, 2u);
    KCHECK_EQ(agent_set_paused(id, false, UID_ROOT), 0);
    if (one != NULL)
        KCHECK(!process_is_suspended(one));
    if (two != NULL)
        KCHECK(!process_is_suspended(two));
    /* Stop: both end, without asking them; nothing new starts. */
    KCHECK_EQ(agent_stop(id, UID_ROOT), 2);
    if (one != NULL) {
        process_put(one);
        KCHECK_EQ(finish(one, 5000), EXIT_KILLED);
    }
    if (two != NULL) {
        process_put(two);
        KCHECK_EQ(finish(two, 5000), EXIT_KILLED);
    }
    struct process *three = NULL;
    KCHECK_EQ(process_spawn_agent("spin", argv, 2, NULL, "/", 0, &f.owner, NULL, NULL, NULL, id,
                                  &three), -ECANCELED);
    KCHECK(has_record(id, AGENT_RECORD_PAUSED, 0));
    KCHECK(has_record(id, AGENT_RECORD_STOPPED, 0));
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* Audit 8 (K980): the agent's pause is a hold of its own. SCHED_RESUME
 * (process_set_suspended(p, false), which any program of the same agent
 * or account may ask for) cleared it before: two programs of a paused
 * agent resumed each other and kept running while it read PAUSED. Only
 * the agent's resume lifts it. */
KTEST(agent_pause_holds_against_sched_resume)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-hold", f.uid, UID_ROOT, &id), 0);
    const char *argv[] = { "spin" };                    /* burns the CPU */
    struct process *one = NULL;
    KCHECK_EQ(process_spawn_agent("spin", argv, 1, NULL, "/", SPAWN_HOLD, &f.owner, NULL, NULL,
                                  NULL, id, &one), 0);
    bool ok = one != NULL;
    if (ok) {
        KCHECK_EQ(agent_set_paused(id, true, UID_ROOT), 0);
        thread_sleep_ms(50);                            /* held by now */
        /* What SYS_SCHED's SCHED_RESUME does for a sibling. */
        KCHECK_EQ(process_set_suspended(one, false), 0);
        KCHECK(process_is_suspended(one));
        uint64_t before = process_cpu_time_ns(one);
        thread_sleep_ms(300);
        uint64_t used = process_cpu_time_ns(one) - before;
        KCHECK(used < 20ull * 1000 * 1000);             /* it did not run */
        /* A suspend and resume of its own do not lift it either. */
        KCHECK_EQ(process_set_suspended(one, true), 0);
        KCHECK_EQ(process_set_suspended(one, false), 0);
        KCHECK(process_is_suspended(one));
        /* The person's resume does. */
        KCHECK_EQ(agent_set_paused(id, false, UID_ROOT), 0);
        KCHECK(!process_is_suspended(one));
        /* A pause's walk that comes late (the agent stopped and started
         * again meanwhile) holds nothing once it isn't paused. */
        KCHECK_EQ(process_set_agent_held(one, true), -EALREADY);
        KCHECK(!process_is_suspended(one));
        before = process_cpu_time_ns(one);
        thread_sleep_ms(300);
        KCHECK(process_cpu_time_ns(one) - before > 20ull * 1000 * 1000);
    }
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    if (one != NULL) {
        process_put(one);
        KCHECK_EQ(finish(one, 5000), EXIT_KILLED);
    }
    teardown();
}

/* Audit 8 (K982): a program its owner started between agent_remove's
 * stop and its removal (AGENT_SPAWN makes a stopped agent active again)
 * is ended too; before, it ran on under an agent id nobody could see. */
static struct cred      remove_hook_owner;
static struct process  *remove_hook_child;
static int              remove_hook_err;

static void remove_hook(uint32_t id)
{
    const char *argv[] = { "spin", "sleep" };
    agent_may_run_again(id);                    /* AGENT_SPAWN's first step */
    remove_hook_err = process_spawn_agent("spin", argv, 2, NULL, "/", SPAWN_HOLD,
                                          &remove_hook_owner, NULL, NULL, NULL, id,
                                          &remove_hook_child);
}

KTEST(agent_removed_ends_a_program_started_during_its_stop)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-orphan", f.uid, UID_ROOT, &id), 0);
    remove_hook_owner = f.owner;
    remove_hook_child = NULL;
    remove_hook_err = -1;
    agents_test_remove_hook(remove_hook);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    agents_test_remove_hook(NULL);
    KCHECK_EQ(remove_hook_err, 0);
    if (remove_hook_child != NULL) {
        struct process *child = remove_hook_child;
        process_put(child);
        KCHECK_EQ(finish(child, 3000), EXIT_KILLED);
    }
    teardown();
}

/* Audit 8 (K981; the same fix as the review of K938 above, which covers
 * the idle wait): here the thread already waits for an end an hour away,
 * and a 1 s grant added between its look and its wait must still end. */
static uint32_t expiry_hook_agent;
static int64_t  expiry_hook_grant;
static bool     expiry_hook_armed;

static void expiry_hook(void)
{
    if (__atomic_exchange_n(&expiry_hook_armed, false, __ATOMIC_ACQ_REL))
        expiry_hook_grant = grant_text(expiry_hook_agent, "read " IN " for 1s");
}

KTEST(agent_grant_added_while_the_expiry_thread_looks_still_ends)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-kick", f.uid, UID_ROOT, &id), 0);
    expiry_hook_agent = id;
    expiry_hook_grant = 0;
    __atomic_store_n(&expiry_hook_armed, true, __ATOMIC_RELEASE);
    agents_set_expiry_gap_hook_for_tests(expiry_hook);
    int64_t far = grant_text(id, "write " OUT " for 1h");   /* kicks the thread */
    KCHECK(far > 0);
    for (int i = 0; i < 100 && expiry_hook_grant == 0; i++)
        thread_sleep_ms(10);
    agents_set_expiry_gap_hook_for_tests(NULL);
    KCHECK(expiry_hook_grant > 0);
    struct agent_info info;
    for (int i = 0; i < 60 && agent_info_get(id, &info) == 0 && info.grants > 1; i++)
        thread_sleep_ms(50);
    KCHECK_EQ(info.grants, 1u);                 /* the 1 s grant went, the 1 h one stays */
    KCHECK(has_record(id, AGENT_RECORD_EXPIRED, 0));
    if (far > 0)
        KCHECK_EQ(agent_revoke(id, (uint32_t)far, UID_ROOT), 0);
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* Audit 8 (K989): the "lost" notices at the start of a log batch are
 * held to the room given. ksnprintf answers the length it wanted, and the
 * writers checked only for 96 (agents) or 80 (events) bytes of room: with
 * a long agent name the count passed `size`, and the next `size - used`
 * wrapped round. */
KTEST(log_batch_lost_notices_stay_within_their_room)
{
    char out[128];
    const char *longest = "abcdefghijklmnopqrstuvwxyz01234";   /* AGENT_NAME_MAX - 1 */
    memset(out, 'x', sizeof out);
    size_t n = agents_test_lost_notice(out, 97, 123456789, longest);
    KCHECK(n < 97);
    KCHECK_EQ(out[n - 1], '\n');
    KCHECK_EQ(out[127], 'x');
    n = agents_test_lost_notice(out, sizeof out, 3, "a");
    KCHECK(n < sizeof out && out[n - 1] == '\n' && out[0] == '(');
    n = security_events_test_lost_notice(out, 81, 18446744073709551615ull, "report(s)");
    KCHECK(n < 81);
    KCHECK_EQ(out[n - 1], '\n');
}

/* Audit 8 (K990): a standard handle taken for a new program of an agent
 * just before a revocation closed it everywhere else (the closing walked
 * the agent's programs before the child's table had it) is judged again
 * before the child starts: here the grant goes between the take and the
 * install. */
static uint32_t std_hook_agent;
static uint32_t std_hook_grant;
static int      std_hook_result = 1;

static void std_hook(void)
{
    std_hook_result = agent_revoke(std_hook_agent, std_hook_grant, UID_ROOT);
}

KTEST(agent_start_handles_taken_back_by_a_revocation_meanwhile)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-stdrev", f.uid, UID_ROOT, &id), 0);
    int64_t g = grant_text(id, "write " OUT);
    KCHECK(g > 0);
    struct cred saved = cred_set_current((struct cred){ f.uid, f.gid, id });
    struct vfs_file *file = NULL;
    int opened = vfs_open(OUT "/x", FILE_WRITE, &file);
    cred_set_current(saved);
    KCHECK_EQ(opened, 0);
    if (opened == 0 && g > 0) {
        struct spawn_std std;
        memset(&std, 0, sizeof std);
        std.object[STD_OUTPUT] = &file->object;
        std.rights[STD_OUTPUT] = RIGHT_WRITE;
        std.counted = true;
        std.agent = id;
        std.revocations = agent_revocations(id);   /* read before the take */
        std_hook_agent = id;
        std_hook_grant = (uint32_t)g;
        std_hook_result = 1;
        process_test_std_hook(std_hook);
        const char *argv[] = { "spin", "sleep" };
        struct process *child = NULL;
        KCHECK_EQ(process_spawn_agent("spin", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, &std,
                                      NULL, NULL, id, &child), 0);
        process_test_std_hook(NULL);
        KCHECK_EQ(std_hook_result, 0);
        if (child != NULL) {
            struct kobject *o = NULL;
            uint32_t rights = 0;
            int had = handle_get(&child->handles, STD_OUTPUT, KOBJECT_ANY, 0, &o, &rights);
            if (had >= 0)
                kobject_put(o);
            agent_remove(id, UID_ROOT);         /* (ends it whatever is checked) */
            process_put(child);
            finish(child, 5000);
            KCHECK(had < 0);                    /* not handed on */
        }
        vfs_close(file);
    }
    agent_remove(id, UID_ROOT);
    teardown();
}

/* Audit 8 (K991): the pause never waits on a lock the agent can hold.
 * A revocation's closing waits for each agent program's agent_map_lock
 * (held by the agent across a file map or a receive that can fault on a
 * slow disk) with control_mutex held; the pause and the stop key took
 * control_mutex too, so they waited on the agent they were to stop. Here
 * this thread holds the program's agent_map_lock as such an agent would. */
struct stall {
    uint32_t id, grant;
    int      result;
    bool     done;
};

static int stall_revoke(void *argument)
{
    struct stall *s = argument;
    s->result = agent_revoke(s->id, s->grant, UID_ROOT);
    __atomic_store_n(&s->done, true, __ATOMIC_RELEASE);
    return 0;
}

static int stall_pause(void *argument)
{
    struct stall *s = argument;
    s->result = agent_set_paused(s->id, true, UID_ROOT);
    __atomic_store_n(&s->done, true, __ATOMIC_RELEASE);
    return 0;
}

static int stall_stop(void *argument)
{
    struct stall *s = argument;
    s->result = (int)agent_stop(s->id, UID_ROOT);
    __atomic_store_n(&s->done, true, __ATOMIC_RELEASE);
    return 0;
}

static bool done_within(struct stall *s, uint64_t ms)
{
    for (uint64_t i = 0; i < ms / 10 && !__atomic_load_n(&s->done, __ATOMIC_ACQUIRE); i++)
        thread_sleep_ms(10);
    return __atomic_load_n(&s->done, __ATOMIC_ACQUIRE);
}

KTEST(agent_pause_never_waits_on_a_lock_the_agent_holds)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-stall", f.uid, UID_ROOT, &id), 0);
    int64_t g = grant_text(id, "read " IN);
    KCHECK(g > 0);
    const char *argv[] = { "spin", "sleep" };
    struct process *one = NULL;
    KCHECK_EQ(process_spawn_agent("spin", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, NULL, NULL,
                                  NULL, id, &one), 0);
    if (one != NULL && g > 0) {
        struct stall revoke = { id, (uint32_t)g, 1, false }, pause = { id, 0, 1, false };
        struct stall stop = { id, 0, -1, false };
        mutex_lock(&one->agent_map_lock);          /* the agent, in a slow file map */
        struct thread *r = thread_create("kt-stall-revoke", stall_revoke, &revoke);
        struct thread *p = NULL, *s = NULL;
        bool paused = false, held = false, stopped = false;
        if (r != NULL) {
            thread_sleep_ms(200);                   /* the closing waits on the lock */
            p = thread_create("kt-stall-pause", stall_pause, &pause);
            paused = p != NULL && done_within(&pause, 3000);
            held = process_is_suspended(one);
            /* The stop neither (audit 8 review: it took control_mutex). */
            s = thread_create("kt-stall-stop", stall_stop, &stop);
            stopped = s != NULL && done_within(&stop, 3000);
        }
        mutex_unlock(&one->agent_map_lock);
        if (s != NULL)
            thread_join(s);
        if (r != NULL)
            thread_join(r);
        if (p != NULL)
            thread_join(p);
        KCHECK(r != NULL && p != NULL);
        KCHECK(paused);                             /* while the revocation still waited */
        KCHECK_EQ(pause.result, 0);
        KCHECK(held);
        KCHECK(stopped);
        KCHECK_EQ(stop.result, 1);                  /* its one program */
        KCHECK_EQ(revoke.result, 0);
    }
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    if (one != NULL) {
        process_put(one);
        KCHECK_EQ(finish(one, 5000), EXIT_KILLED);
    }
    teardown();
}

/* ------------------------------------------------- asking the person -- */

static int64_t ask_as(const struct fixture *f, uint32_t id, const char *grant, const char *why)
{
    struct agent_ask *a = kmalloc(sizeof *a);
    if (a == NULL)
        return -ENOMEM;
    memset(a, 0, sizeof *a);
    a->version = AGENT_ASK_VERSION;
    int64_t r = -EINVAL;
    if (agent_grant_parse(grant, &a->grant)) {
        strlcpy(a->reason, why, sizeof a->reason);
        struct cred c = { f->uid, f->gid, id };
        r = agent_ask(&c, a);
    }
    kfree(a);
    return r;
}

/* The question `qid` as `c` sees it (false: it can't see it). */
static bool question_as(const struct cred *c, uint32_t qid, struct agent_question *out)
{
    struct agent_question *all = kmalloc(sizeof *all * AGENTS_MAX);
    if (all == NULL)
        return false;
    long n = agent_questions_copy(c, all, AGENTS_MAX);
    bool found = false;
    for (long i = 0; i < n && i < AGENTS_MAX && !found; i++)
        if (all[i].id == qid) {
            *out = all[i];
            found = true;
        }
    kfree(all);
    return found;
}

/* Does agent `id` hold a record of `kind` with approval `approval`? */
static bool has_approval(uint32_t id, uint32_t kind, uint32_t approval)
{
    struct agent_record *r = kmalloc(sizeof *r * AGENT_RECORDS_KEPT);
    if (r == NULL)
        return false;
    long n = agent_records_copy(id, r, AGENT_RECORDS_KEPT, 0);
    bool found = false;
    for (long i = 0; i < n; i++)
        found |= r[i].kind == kind && r[i].approval == approval;
    kfree(r);
    return found;
}

/* The person's answer, as a program of theirs (the folder is resolved
 * as them). */
static int64_t answer_as(struct cred c, uint32_t qid, uint32_t how, uint32_t duration)
{
    struct cred saved = cred_set_current(c);
    int64_t r = agent_answer(&c, qid, how, duration);
    cred_set_current(saved);
    return r;
}

/* TK5b: an agent asks for one right with a reason; only a person (its
 * owner, or root; never an agent, never another person) answers; asking
 * grants nothing; allowing makes the grant, recorded as approved. */
KTEST(agent_asks_and_only_its_person_answers)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0, other = 0;
    KCHECK_EQ(agent_create("ktag-asker", f.uid, UID_ROOT, &id), 0);
    KCHECK_EQ(agent_create("ktag-other", f.uid, UID_ROOT, &other), 0);
    struct cred person = f.owner, stranger = { 64001, 64001, 0 };
    struct cred me = { f.uid, f.gid, id }, them = { f.uid, f.gid, other };

    /* Only an agent asks; a reason is one line of words. */
    KCHECK_EQ(ask_as(&f, 0, "read " IN, "reading the input"), -EPERM);
    KCHECK_EQ(ask_as(&f, id, "read " IN, ""), -EINVAL);
    KCHECK_EQ(ask_as(&f, id, "read " IN, "two\nlines"), -EINVAL);
    KCHECK_EQ(ask_as(&f, id, "read " IN, "fine \xE2\x80\xAE txet"), -EINVAL);  /* U+202E */
    KCHECK_EQ(ask_as(&f, id, "read " IN, "fine \xE2\x81\xA7 too"), -EINVAL);   /* U+2067 */
    /* K988: the folder asked for is shown too - the same rule. */
    KCHECK_EQ(ask_as(&f, id, "read " IN "\xE2\x80\x8B", "reading"), -EINVAL);   /* U+200B */
    KCHECK_EQ(ask_as(&f, id, "read " ROOT_DIR "/\xE2\x80\xAEni", "reading"), -EINVAL);
    KCHECK_EQ(ask_as(&f, id, "read " IN "\xC0\xAF", "reading"), -EINVAL);  /* overlong '/' */
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), -EACCES);

    int64_t qid = ask_as(&f, id, "read " IN, "to sum the numbers in the input");
    KCHECK(qid > 0);
    KCHECK_EQ(ask_as(&f, id, "read " OUT, "another"), -EBUSY);    /* one at a time */
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), -EACCES);       /* asking grants nothing */
    KCHECK(has_approval(id, AGENT_RECORD_ASKED, AGENT_APPROVAL_REQUIRED));

    /* Who sees it: the person, root and the agent itself; not another
     * person or another agent of the same person. */
    struct agent_question q;
    KCHECK(question_as(&person, (uint32_t)qid, &q));
    KCHECK_EQ(q.state, AGENT_QUESTION_WAITING);
    KCHECK_EQ(q.agent, id);
    KCHECK_EQ(q.owner_uid, f.uid);
    KCHECK(strcmp(q.reason, "to sum the numbers in the input") == 0);
    KCHECK(strcmp(q.agent_name, "ktag-asker") == 0);
    struct cred root = { UID_ROOT, 0, 0 };
    KCHECK(question_as(&root, (uint32_t)qid, &q));
    KCHECK(question_as(&me, (uint32_t)qid, &q));
    KCHECK(!question_as(&stranger, (uint32_t)qid, &q));
    KCHECK(!question_as(&them, (uint32_t)qid, &q));

    /* Who answers: never an agent (itself least), never another person. */
    KCHECK_EQ(answer_as(me, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0), -EPERM);
    KCHECK_EQ(answer_as(them, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0), -EPERM);
    KCHECK_EQ(answer_as(stranger, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0), -EPERM);
    KCHECK_EQ(answer_as(person, (uint32_t)qid, 9, 0), -EINVAL);
    KCHECK_EQ(answer_as(person, 0x7fffff00u, AGENT_ANSWER_ALLOW, 0), -ENOENT);
    KCHECK(question_as(&person, (uint32_t)qid, &q));
    KCHECK_EQ(q.state, AGENT_QUESTION_WAITING);

    /* The person allows it: the grant is made, once. */
    int64_t grant = answer_as(person, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0);
    KCHECK(grant > 0);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), 0);
    KCHECK_EQ(open_as(&f, id, OUT "/x", FILE_READ), -EACCES);      /* only what it asked */
    KCHECK(question_as(&me, (uint32_t)qid, &q));
    KCHECK_EQ(q.state, AGENT_QUESTION_GRANTED);
    KCHECK_EQ(q.grant_id, (uint32_t)grant);
    KCHECK_EQ(q.answered_by, f.uid);
    KCHECK_EQ(answer_as(person, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0), -EALREADY);
    KCHECK_EQ(answer_as(person, (uint32_t)qid, AGENT_ANSWER_DENY, 0), -EALREADY);
    KCHECK(has_approval(id, AGENT_RECORD_GRANTED, AGENT_APPROVAL_GRANTED));
    KCHECK(has_approval(id, AGENT_RECORD_ANSWERED, AGENT_APPROVAL_GRANTED));
    struct agent_info info;
    KCHECK_EQ(agent_info_get(id, &info), 0);
    KCHECK_EQ(info.grants, 1u);

    /* A time the person chose: the grant ends by itself. */
    qid = ask_as(&f, id, "read " OUT, "to check the output");
    KCHECK(qid > 0);
    KCHECK(answer_as(person, (uint32_t)qid, AGENT_ANSWER_ALLOW, 1) > 0);
    KCHECK_EQ(open_as(&f, id, OUT "/x", FILE_READ), 0);
    thread_sleep_ms(1100);
    KCHECK_EQ(open_as(&f, id, OUT "/x", FILE_READ), -EACCES);
    KCHECK_EQ(answer_as(person, (uint32_t)qid, AGENT_ANSWER_ALLOW, AGENT_DURATION_MAX + 1),
              -EINVAL);                         /* a time too long, before anything */
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    KCHECK_EQ(agent_remove(other, UID_ROOT), 0);
    teardown();
}

/* TK5b: a denial grants nothing, says who decided (the person, or their
 * setting), and keeps the agent from asking again for a while. */
KTEST(agent_denied_question_keeps_it_quiet)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-denied", f.uid, UID_ROOT, &id), 0);
    uint64_t quiet = agents_ask_quiet_ms;
    agents_ask_quiet_ms = 300;
    int64_t qid = ask_as(&f, id, "write " OUT, "to write the report");
    KCHECK(qid > 0);
    KCHECK_EQ(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_DENY, 0), 0);
    struct agent_question q;
    KCHECK(question_as(&f.owner, (uint32_t)qid, &q));
    KCHECK_EQ(q.state, AGENT_QUESTION_DENIED);
    KCHECK_EQ(q.grant_id, 0u);
    KCHECK(has_record(id, AGENT_RECORD_ANSWERED, -EACCES));
    KCHECK(has_approval(id, AGENT_RECORD_ANSWERED, AGENT_APPROVAL_DENIED));
    KCHECK(has_detail(id, "denied by the person"));
    KCHECK_EQ(open_as(&f, id, OUT "/x", FILE_WRITE), -EACCES);
    KCHECK_EQ(ask_as(&f, id, "write " OUT, "please"), -EAGAIN);    /* the quiet time */
    thread_sleep_ms(400);
    qid = ask_as(&f, id, "write " OUT, "please, it is needed");
    KCHECK(qid > 0);
    /* The person's setting says no (the desktop answers for it). */
    KCHECK_EQ(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_DENY_SETTING, 0), 0);
    KCHECK(has_detail(id, "setting says agents may not ask"));
    /* A second refusal in a row: twice the quiet (600 ms). */
    thread_sleep_ms(400);
    KCHECK_EQ(ask_as(&f, id, "write " OUT, "please"), -EAGAIN);
    thread_sleep_ms(300);
    qid = ask_as(&f, id, "read " OUT, "only to read, then");
    KCHECK(qid > 0);
    /* A grant starts it over: after the next refusal, 300 ms again. */
    KCHECK(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0) > 0);
    qid = ask_as(&f, id, "write " OUT, "and to write");
    KCHECK(qid > 0);                        /* no quiet after a grant */
    KCHECK_EQ(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_DENY, 0), 0);
    thread_sleep_ms(400);
    qid = ask_as(&f, id, "write " OUT, "and to write, please");
    KCHECK(qid > 0);
    KCHECK_EQ(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_DENY, 0), 0);
    KCHECK_EQ(open_as(&f, id, OUT "/x", FILE_WRITE), -EACCES);
    agents_ask_quiet_ms = quiet;
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* TK5b: a question nobody answers ends by itself; stopping the agent
 * withdraws it; neither grants anything, and an answer after is refused. */
KTEST(agent_question_expires_or_is_withdrawn)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-unheard", f.uid, UID_ROOT, &id), 0);
    uint64_t wait = agents_ask_wait_ms, quiet = agents_ask_quiet_ms;
    agents_ask_wait_ms = 200;
    agents_ask_quiet_ms = 300;
    int64_t qid = ask_as(&f, id, "read " IN, "to read the input");
    KCHECK(qid > 0);
    thread_sleep_ms(300);
    struct agent_question q;
    KCHECK(question_as(&f.owner, (uint32_t)qid, &q));
    KCHECK_EQ(q.state, AGENT_QUESTION_EXPIRED);
    KCHECK(has_record(id, AGENT_RECORD_ANSWERED, -ETIMEDOUT));
    KCHECK_EQ(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0), -EALREADY);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), -EACCES);
    agents_ask_wait_ms = wait;

    /* Unanswered keeps it quiet like a denial; a stop withdraws one. */
    KCHECK_EQ(ask_as(&f, id, "read " IN, "to read the input, again"), -EAGAIN);
    thread_sleep_ms(400);
    qid = ask_as(&f, id, "read " IN, "to read the input, again");
    KCHECK(qid > 0);
    KCHECK_EQ(agent_stop(id, UID_ROOT), 0);
    KCHECK(question_as(&f.owner, (uint32_t)qid, &q));
    KCHECK_EQ(q.state, AGENT_QUESTION_WITHDRAWN);
    KCHECK(has_record(id, AGENT_RECORD_ANSWERED, -ECANCELED));
    KCHECK_EQ(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0), -EALREADY);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), -EACCES);
    agents_ask_quiet_ms = quiet;
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* TK5b review: the person sees the path the agent wrote, so that path
 * must BE the folder granted. A link inside a folder, or "..", that
 * leads elsewhere is refused at the answer (-EXDEV) and the question ends
 * denied, saying why; so does a grant that can't be made (no folder). */
KTEST(agent_question_names_the_folder_it_gets)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktag-paths", f.uid, UID_ROOT, &id), 0);
    uint64_t quiet = agents_ask_quiet_ms;
    agents_ask_quiet_ms = 0;
    struct cred saved = cred_set_current(f.owner);
    KCHECK_EQ(vfs_symlink(ROOT_DIR, IN "/up"), 0);      /* "in/up" is the whole tree */
    cred_set_current(saved);
    static const char *const sly[] = { "read " IN "/up", "read " IN "/../out",
                                       "write " IN "/./up" };
    for (size_t i = 0; i < sizeof sly / sizeof sly[0]; i++) {
        int64_t qid = ask_as(&f, id, sly[i], "just this harmless folder");
        KCHECK(qid > 0);
        KCHECK_EQ(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0), -EXDEV);
        struct agent_question q;
        KCHECK(question_as(&f.owner, (uint32_t)qid, &q));
        KCHECK_EQ(q.state, AGENT_QUESTION_DENIED);
        KCHECK_EQ(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0), -EALREADY);
    }
    KCHECK(has_detail(id, "leads elsewhere"));
    KCHECK_EQ(open_as(&f, id, OUT "/x", FILE_READ), -EACCES);
    KCHECK_EQ(open_as(&f, id, ROOT_DIR, FILE_READ | FILE_DIRECTORY), -EACCES);
    struct agent_info info;
    KCHECK_EQ(agent_info_get(id, &info), 0);
    KCHECK_EQ(info.grants, 0u);

    /* A folder that isn't there: denied at once, not left waiting. */
    int64_t qid = ask_as(&f, id, "read " ROOT_DIR "/missing", "to read what isn't there");
    KCHECK(qid > 0);
    KCHECK_EQ(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0), -ENOENT);
    struct agent_question q;
    KCHECK(question_as(&f.owner, (uint32_t)qid, &q));
    KCHECK_EQ(q.state, AGENT_QUESTION_DENIED);
    KCHECK(has_detail(id, "couldn't be given"));

    /* The real path itself is given. */
    qid = ask_as(&f, id, "read " IN, "to read the input");
    KCHECK(qid > 0);
    KCHECK(answer_as(f.owner, (uint32_t)qid, AGENT_ANSWER_ALLOW, 0) > 0);
    KCHECK_EQ(open_as(&f, id, IN "/a", FILE_READ), 0);
    agents_ask_quiet_ms = quiet;
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* G8b: Ctrl+Alt+Pause pauses every agent, from the keyboard, without
 * asking them - with a program grabbing the input or not. */
KTEST(agent_stop_key_pauses_every_agent)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t a = 0, b = 0;
    KCHECK_EQ(agent_create("ktag-stop-a", f.uid, UID_ROOT, &a), 0);
    KCHECK_EQ(agent_create("ktag-stop-b", f.uid, UID_ROOT, &b), 0);
    const char *argv[] = { "spin", "sleep" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("spin", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, NULL, NULL,
                                  NULL, a, &p), 0);
    KCHECK_EQ(agents_stop_key_start(), 0);
    struct input_client *grabber = kzalloc(sizeof *grabber);
    KCHECK(grabber != NULL);
    input_reset_state();
    input_client_init(grabber, "ktest grabber");
    KCHECK_EQ(input_grab(grabber), 0);
    uint64_t presses = agents_stop_key_presses();
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_PAUSE, true);
    input_report_key(KEY_PAUSE, false);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
    input_release(grabber);
    kfree(grabber);
    input_reset_state();
    KCHECK_EQ(agents_stop_key_presses(), presses + 1);
    /* The thread does it: wait for its round (at most 5 s). */
    uint64_t until = timer_uptime_ms() + 5000;
    while (agents_stop_key_rounds() < presses + 1 && timer_uptime_ms() < until)
        thread_sleep_ms(5);
    KCHECK(agents_stop_key_rounds() >= presses + 1);
    struct agent_info info;
    KCHECK_EQ(agent_info_get(a, &info), 0);
    KCHECK_EQ(info.state, AGENT_STATE_PAUSED);
    KCHECK_EQ(agent_info_get(b, &info), 0);
    KCHECK_EQ(info.state, AGENT_STATE_PAUSED);
    if (p != NULL)
        KCHECK(process_is_suspended(p));
    KCHECK(has_record(a, AGENT_RECORD_PAUSED, 0));
    KCHECK(has_detail(a, "Ctrl+Alt+Pause"));
    /* K434: what the desktop reads for its notice - the round, and that
     * it paused (at least) these two; for root and the person logged
     * in, never for an agent. */
    struct agent_stop_key status;
    agents_stop_key_status(&status);
    KCHECK_EQ(status.version, AGENT_STOP_KEY_VERSION);
    KCHECK_EQ(status.size, (uint32_t)sizeof status);
    KCHECK(status.rounds >= presses + 1);
    KCHECK(status.last_ms > 0 && status.last_ms <= timer_uptime_ms());
    KCHECK(status.last_paused >= 2);
    struct cred root = CRED_ROOT;
    KCHECK_EQ(agents_stop_key_may_read(&root), 0);
    struct cred agent = f.owner;
    agent.agent = a;
    KCHECK_EQ(agents_stop_key_may_read(&agent), -EPERM);
    struct cred person;
    if (!session_user(NULL, 0, &person) || person.uid != f.owner.uid)
        KCHECK_EQ(agents_stop_key_may_read(&f.owner), -EPERM);  /* not at the keyboard */
    /* Resuming is the person's choice, agent by agent. */
    KCHECK_EQ(agent_set_paused(a, false, UID_ROOT), 0);
    if (p != NULL)
        KCHECK(!process_is_suspended(p));
    if (p != NULL) {
        process_put(p);
        process_kill(p);
        finish(p, 5000);
    }
    KCHECK_EQ(agent_remove(a, UID_ROOT), 0);
    KCHECK_EQ(agent_remove(b, UID_ROOT), 0);
    teardown();
}

/* ------------------------------------------------------- floods, logs -- */

KTEST(agent_record_flood_stays_its_own)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t a = 0, b = 0;
    KCHECK_EQ(agent_create("ktag-flood", f.uid, UID_ROOT, &a), 0);
    KCHECK_EQ(agent_create("ktag-quiet", f.uid, UID_ROOT, &b), 0);
    int64_t g = grant_text(b, "read " IN);
    KCHECK(g > 0);
    uint64_t mark = security_events_last();
    security_event(SECURITY_EVENT_ACCOUNT, UID_ROOT, 0, "kttest", "before the flood");
    /* Thousands of refusals from A. */
    for (int i = 0; i < 3000; i++)
        open_as(&f, a, OUT "/x", FILE_READ);
    struct agent_info info;
    KCHECK_EQ(agent_info_get(a, &info), 0);
    KCHECK(info.records >= 3000);
    KCHECK(info.refusals >= 3000);
    /* B's records are untouched: its grant's record is still there. */
    KCHECK(has_record(b, AGENT_RECORD_GRANTED, 0));
    KCHECK_EQ(agent_info_get(b, &info), 0);
    KCHECK_EQ(info.records_lost, 0u);
    /* ...and the security log's events too: refusals go to A's own log. */
    struct security_event *events = kmalloc(sizeof *events * 128);
    KCHECK(events != NULL);
    if (events != NULL) {
        size_t n = security_events_copy(events, 128, mark);
        bool found = false;
        for (size_t i = 0; i < n; i++)
            found |= strcmp(events[i].detail, "before the flood") == 0;
        KCHECK(found);
        kfree(events);
    }
    /* What the writer gets for A's file: versioned lines. */
    struct agent_record one;
    KCHECK(agent_records_copy(a, &one, 1, 0) == 1);
    char line[512];
    size_t len = agent_record_format(&one, "ktag-flood", line, sizeof line);
    KCHECK(len > 0 && line[len - 1] == '\n');
    KCHECK(strstr(line, " v2 boot=") != NULL);                 /* K889 */
    KCHECK(strstr(line, " rule=folder-outside ") != NULL);
    KCHECK(strstr(line, "kind=file") != NULL);
    KCHECK(strstr(line, "approval=none") != NULL);
    KCHECK_EQ(agent_remove(a, UID_ROOT), 0);
    KCHECK_EQ(agent_remove(b, UID_ROOT), 0);
    teardown();
}

KTEST(security_reports_have_a_budget_per_account)
{
    /* A fresh second (the limit over all accounts is per second). */
    thread_sleep_ms(1010 - timer_uptime_ms() % 1000);
    const uint32_t flooder = 61001, other = 61002;
    int accepted = 0;
    for (int i = 0; i < 3 * SECURITY_REPORT_BURST; i++)
        accepted += security_events_report(flooder, 0, "kttest", "kt report flood") == 0;
    KCHECK(accepted <= SECURITY_REPORT_BURST);
    KCHECK(accepted > 0);
    thread_sleep_ms(1010 - timer_uptime_ms() % 1000);
    /* Its budget is spent; another account's is not. */
    KCHECK_EQ(security_events_report(flooder, 0, "kttest", "kt report flood"), -EAGAIN);
    KCHECK_EQ(security_events_report(other, 0, "kttest", "kt report other"), 0);
    /* Reports are not events: security.log's lines never hold them. */
    char *text = kmalloc(SECURITY_REQUEST_DATA_MAX + 1);
    KCHECK(text != NULL);
    if (text != NULL) {
        uint64_t last;
        size_t n = security_events_pending_text(text, SECURITY_REQUEST_DATA_MAX, &last);
        text[n] = '\0';
        KCHECK(strstr(text, "kt report") == NULL);
        kfree(text);
    }
}

/*
 * K1433: AGENT_SERVICE_REFUSED is the system's services' only (initk
 * and its services, /bin/transferk). From anyone else - a root program
 * the kernel started (no service), the person's program, an agent's -
 * it is -EPERM, nothing recorded for the agent named, and an agent's try
 * is itself a record (not-an-agents). And the kernel's list of agents'
 * messages a process took: each good for one record, the oldest of 16
 * forgotten first, only for the agent and pid it came from. (initk's own
 * use, and a service's malformed calls: initk_run_test.c.)
 */
static bool has_record_kind_target(uint32_t id, uint32_t kind, uint32_t rule, const char *words)
{
    struct agent_record *r = kmalloc(sizeof *r * AGENT_RECORDS_KEPT);
    if (r == NULL)
        return false;
    long n = agent_records_copy(id, r, AGENT_RECORDS_KEPT, 0);
    bool found = false;
    for (long i = 0; i < n; i++)
        found |= r[i].kind == kind && r[i].rule == rule &&
                 (words == NULL || strstr(r[i].target, words) != NULL);
    kfree(r);
    return found;
}

KTEST(only_the_systems_services_record_refusals_for_agents)
{
    struct fixture f;
    KCHECK(setup(&f));
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktrefuse", f.uid, UID_ROOT, &id), 0);
    const char *argv[] = { "agenttest", "refusecall" };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    /* Root, but no service (the kernel started it, not initk). */
    KCHECK_EQ(process_spawn_as("agenttest", argv, 2, NULL, "/", SPAWN_HOLD, &root, &p), 0);
    if (p != NULL) {
        KCHECK(!process_may_record_service_refusals(p));
        KCHECK_EQ(finish(p, 10000), EPERM);
    }
    /* The person's own program. */
    p = NULL;
    KCHECK_EQ(process_spawn_as("agenttest", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, &p), 0);
    if (p != NULL)
        KCHECK_EQ(finish(p, 10000), EPERM);
    /* The agent's program: refused, and its record says it reached for
     * what only the system may. */
    p = NULL;
    KCHECK_EQ(process_spawn_agent("agenttest", argv, 2, NULL, "/", SPAWN_HOLD, &f.owner, NULL,
                                  NULL, NULL, id, &p), 0);
    if (p != NULL)
        KCHECK_EQ(finish(p, 10000), EPERM);
    KCHECK(has_record_kind_target(id, AGENT_RECORD_CALL, AGENT_RULE_NOT_AN_AGENTS,
                                  "a service's refusal record"));
    KCHECK(!has_record_kind_target(id, AGENT_RECORD_SERVICE, AGENT_RULE_SERVICE, NULL));

    /* The list of taken messages, on a program's process (not current). */
    const char *spin[] = { "spin", "sleep" };
    p = NULL;
    KCHECK_EQ(process_spawn_as("spin", spin, 2, NULL, "/", SPAWN_HOLD, &f.owner, &p), 0);
    if (p != NULL) {
        KCHECK(!process_agent_message_use(p, id, 5));       /* nothing taken */
        process_agent_message_taken(p, id, 5);
        process_agent_message_taken(p, 0, 5);               /* no agent: not kept */
        KCHECK(!process_agent_message_use(p, id, 6));       /* another sender */
        KCHECK(!process_agent_message_use(p, id + 1, 5));   /* another agent */
        KCHECK(!process_agent_message_use(p, 0, 5));
        KCHECK(process_agent_message_use(p, id, 5));
        KCHECK(!process_agent_message_use(p, id, 5));       /* once */
        for (int64_t i = 0; i < PROCESS_AGENT_SENDERS + 1; i++)
            process_agent_message_taken(p, id, 100 + i);
        KCHECK(!process_agent_message_use(p, id, 100));     /* the oldest went */
        KCHECK(process_agent_message_use(p, id, 101));
        KCHECK(process_agent_message_use(p, id, 100 + PROCESS_AGENT_SENDERS));
        process_kill(p);
        finish(p, 10000);
    }
    KCHECK_EQ(agent_remove(id, UID_ROOT), 0);
    teardown();
}

/* The store on a RAM disk, as security_test.c does. */
KTEST(security_logs_rotate_keeping_old_copies)
{
    struct filesystem *saved_fs;
    char *saved_mount = kmalloc(2 * FILE_PATH_MAX);
    KCHECK(saved_mount != NULL);
    if (saved_mount == NULL)
        return;
    char *saved_folder = saved_mount + FILE_PATH_MAX;
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    KCHECK_EQ(vfs_mkdir("/tmp/ktrotate"), 0);
    if (fs == NULL || vfs_mount("/tmp/ktrotate", fs) != 0) {
        kfree(saved_mount);
        return;
    }
    vfs_mkdir("/tmp/ktrotate/Kovalen");
    vfs_mkdir("/tmp/ktrotate/Kovalen/System");
    security_store_attach(fs, "/tmp/ktrotate", "Kovalen/System");
    char *chunk = kmalloc(8192);
    KCHECK(chunk != NULL);
    if (chunk != NULL) {
        memset(chunk, 'x', 8192);
        chunk[8191] = '\n';
        /* Enough for every old copy and one more rotation. */
        size_t rounds = (SECURITY_LOG_KEEP + 2) * (SECURITY_LOG_ROTATE / 8192 + 1);
        for (size_t i = 0; i < rounds; i++)
            KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_APPEND, "ktrot.log", chunk,
                                                  8192), 0);
        kfree(chunk);
    }
    struct file_info info;
    KCHECK_EQ(vfs_stat("/tmp/ktrotate/Kovalen/System/ktrot.log", &info), 0);
    KCHECK_EQ(vfs_stat("/tmp/ktrotate/Kovalen/System/ktrot.log.old", &info), 0);
    KCHECK(info.size >= SECURITY_LOG_ROTATE);
    char name[FILE_PATH_MAX];
    for (unsigned k = 2; k <= SECURITY_LOG_KEEP; k++) {
        ksnprintf(name, sizeof name, "/tmp/ktrotate/Kovalen/System/ktrot.log.old.%u", k);
        KCHECK_EQ(vfs_stat(name, &info), 0);
    }
    ksnprintf(name, sizeof name, "/tmp/ktrotate/Kovalen/System/ktrot.log.old.%u",
              SECURITY_LOG_KEEP + 1);
    KCHECK_EQ(vfs_stat(name, &info), -ENOENT);
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    /* (The service may be finishing a write into the store it had.) */
    int unmounted = vfs_unmount("/tmp/ktrotate");
    for (int i = 0; i < 50 && unmounted == -EBUSY; i++) {
        thread_sleep_ms(100);
        unmounted = vfs_unmount("/tmp/ktrotate");
    }
    KCHECK_EQ(unmounted, 0);
    vfs_rmdir("/tmp/ktrotate");
    kfree(saved_mount);
}
