/*
 * startup_apps_test.c - the person's startup apps (user/include/startup.h),
 * end to end: a list in ktuser's own /config, started by the desktop's
 * own code (`desktop --run-startup`, the same function the session's
 * desktop calls after its first frame) as ktuser.
 *
 * What must hold: an enabled entry starts, as the person (uid 1000, never
 * root); a disabled one does not; a missing program, one outside the
 * trusted places (/tmp: the execution control, S3) and one of the
 * system's own programs are each skipped with the reason written back
 * into the list - and none of them stops the others. A session of root
 * starts nothing at all.
 */
#include <stdint.h>
#include "proc/process.h"
#include "session/homes.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "test/ktest.h"

#define LIST    "/config/startup.conf"
#define TMPDIR  "/tmp/ktstartup"

static void put(const char *path, const char *text)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
        vfs_write(f, text, strlen(text));
        vfs_close(f);
    }
}

/* Does the list's text now contain `part`? */
static bool list_says(const char *part)
{
    void *data;
    size_t size;
    if (vfs_read_whole(LIST, 64 * 1024, &data, &size) < 0)
        return false;
    char *text = kmalloc(size + 1);
    bool found = false;
    if (text != NULL) {
        memcpy(text, data, size);
        text[size] = '\0';
        found = strstr(text, part) != NULL;
        kfree(text);
    }
    kfree(data);
    return found;
}

/* `desktop --run-startup` as `who`; its exit code (how many started). */
static int run_startup(struct cred who)
{
    const char *argv[] = { "desktop", "--run-startup" };
    struct process *p;
    if (process_spawn_as("desktop", argv, 2, NULL, "/", 0, &who, &p) < 0)
        return -1;
    int code = -1;
    process_wait(p, &code, false, timer_deadline_ms(10000));
    process_release(p);
    return code;
}

/* End every `spin` started since `since` (uptime ms); how many there
 * were, and whether each ran as `uid`. */
static size_t end_spins(uint64_t since, uint32_t uid, bool *all_as_uid)
{
    static struct process_entry list[PROCESS_LIST_MAX];
    size_t n = process_list(list, PROCESS_LIST_MAX, 0);
    size_t found = 0;
    *all_as_uid = true;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(list[i].name, "spin") != 0 || list[i].start_ms < since ||
            list[i].state != PROCESS_ENTRY_RUNNING)
            continue;
        found++;
        if (list[i].uid != uid)
            *all_as_uid = false;
        struct process *p = process_find(list[i].pid);
        if (p != NULL) {
            process_kill(p);
            process_put(p);
        }
    }
    return found;
}

KTEST(startup_apps_start_as_the_person_and_skip_what_cannot_run)
{
    /* ktuser's session: /config is their own Settings folder. */
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    vfs_mkdir(TMPDIR);
    put(TMPDIR "/tool", "not a program, and not in a trusted place anyway");
    put(LIST,
        "[app.spin]\nname = \"Spin\"\nprogram = \"spin\"\narguments = [\"sleep\"]\n"
        "enabled = true\n"
        "[app.off]\nprogram = \"spin\"\narguments = [\"sleep\"]\nenabled = false\n"
        "[app.gone]\nprogram = \"ktnosuchprogram\"\n"
        "[app.untrusted]\nprogram = \"" TMPDIR "/tool\"\n"
        "[app.system]\nprogram = \"desktop\"\n");
    vfs_chown(LIST, UID_USER, UID_USER);

    uint64_t t0 = timer_uptime_ms();
    int started = run_startup(CRED_USER);
    bool as_user = false;
    size_t spins = end_spins(t0, UID_USER, &as_user);
    bool started_said = list_says("last_result = \"started (process");
    bool gone_said = list_says("not started: there is no /bin/ktnosuchprogram");
    bool untrusted_said = list_says("not started: " TMPDIR "/tool is not in a trusted place");
    bool system_said = list_says("part of the system");
    bool off_left = list_says("[app.off]\nprogram = \"spin\"\narguments = [\"sleep\"]\n"
                              "enabled = false\n[app.gone]");

    /* root: nothing starts, whatever the list says. */
    uint64_t t1 = timer_uptime_ms();
    int root_started = run_startup(CRED_ROOT);
    bool unused;
    size_t root_spins = end_spins(t1, UID_ROOT, &unused);

    vfs_unlink(LIST);
    vfs_unlink(TMPDIR "/tool");
    vfs_rmdir(TMPDIR);
    homes_session_begin("root", UID_ROOT, home);    /* the tests' own session again */

    KCHECK_EQ(started, 1);
    KCHECK_EQ(spins, 1);                /* the enabled one; not the disabled one */
    KCHECK(as_user);                    /* with the person's rights, not root's */
    KCHECK(started_said);
    KCHECK(gone_said);
    KCHECK(untrusted_said);
    KCHECK(system_said);
    KCHECK(off_left);                   /* a disabled entry is not touched */
    KCHECK_EQ(root_started, 0);
    KCHECK_EQ(root_spins, 0);
}
