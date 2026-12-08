/*
 * console_apps_test.c - the programs behind the shell's `startup`,
 * `volume`, `firewall` and `security` commands (user/programs/), run as
 * the shell would start them: the person's startup list edited from the
 * console; the per-program volume; and the firewall and execution
 * control refusing changes from an account that isn't root.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "net/firewall.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "test/ktest.h"

#define LIST "/config/startup.conf"

static int run_as(struct cred who, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &who, &p);
    if (err < 0)
        return err;
    int code = -1;
    process_wait(p, &code, false, timer_deadline_ms(20000));
    process_release(p);
    return code;
}

#define RUN_AS(who, ...) ({                                                  \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run_as(who, run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);          \
})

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

KTEST(the_startup_command_edits_the_startup_list)
{
    vfs_unlink(LIST);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup"), 0);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "apps"), 0);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "add", "notepad", "/tmp/a b.txt"), 0);
    KCHECK(list_says("[app.notepad]"));
    KCHECK(list_says("\"/tmp/a b.txt\""));
    KCHECK(list_says("enabled = true"));
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "disable", "notepad"), 0);
    KCHECK(list_says("enabled = false"));
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "enable", "notepad"), 0);
    KCHECK(list_says("enabled = true"));
    /* A second one gets its own id. */
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "add", "notepad"), 0);
    KCHECK(list_says("[app.notepad-2]"));
    /* Refused, with a reason: the session's own programs, a missing one,
     * one outside the trusted places; an unknown id. */
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "add", "desktop"), 1);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "add", "nosuchprogram"), 1);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "add", "/tmp/x"), 1);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "remove", "nope"), 1);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "frobnicate"), 1);
    KCHECK(!list_says("desktop"));
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "remove", "notepad"), 0);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "startup", "remove", "notepad-2"), 0);
    KCHECK(!list_says("program"));
    vfs_unlink(LIST);
}

KTEST(the_volume_command_lists_and_sets_programs)
{
    /* No sound device is a fine answer (2); otherwise the list works and
     * a program that isn't playing is said to be so. */
    int code = RUN_AS(CRED_ROOT, "volume", "apps");
    KCHECK(code == 0 || code == 2);
    if (code == 0)
        KCHECK_EQ(RUN_AS(CRED_ROOT, "volume", "app", "nosuchprogram", "40"), 1);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "volume", "app", "x"), 1);
}

KTEST(firewall_and_security_changes_are_for_root)
{
    struct net_fw_status before, after;
    firewall_get_status(&before);
    KCHECK_EQ(RUN_AS(CRED_USER, "firewall"), 0);
    KCHECK(RUN_AS(CRED_USER, "firewall", "off") != 0);
    KCHECK(RUN_AS(CRED_USER, "firewall", "allow", "tcp", "4444") != 0);
    firewall_get_status(&after);
    KCHECK_EQ(after.flags, before.flags);
    KCHECK_EQ(after.generation, before.generation);
    KCHECK(RUN_AS(CRED_USER, "security", "allow", "/tmp") != 0);
    KCHECK(RUN_AS(CRED_USER, "security", "log") != 0);
}

KTEST(the_search_command_prints_what_the_search_app_finds)
{
    /* The Search app's own index and rules, walked to the end: found (0),
     * nothing found (1), a wrong argument (2). */
    KCHECK_EQ(RUN_AS(CRED_ROOT, "search", "--print", "--in", "/res", "*.bmp"), 0);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "search", "--print", "--in", "/res", "--sort", "size",
                     "ext:bmp;png", "file:"), 0);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "search", "--print", "--in", "/res", "nosuchname12345"), 1);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "search", "--print", "--in", "/nosuchfolder", "x"), 2);
    KCHECK_EQ(RUN_AS(CRED_ROOT, "search", "--print", "--sort", "colour", "x"), 2);
    /* Another account finds only what it may read: no error for the
     * folders it can't open. */
    KCHECK(RUN_AS(CRED_USER, "search", "--print", "--in", "/res", "wallpaper") == 0);
}
