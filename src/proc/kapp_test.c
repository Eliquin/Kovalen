/*
 * kapp_test.c - installing apps from .kapp files, end to end: the
 * `install`, `uninstall` and `apps` commands (Kondensar's program,
 * user/programs/kondensar/install.c) run as the shell runs them, on the
 * packages tests/make-kapps.py made (the sample app, its update and the
 * hostile ones), which tests/run-tests.sh put on the host-made FAT32 disk
 * (Kovalen/kapp). The apps' folder and the security store are the test's
 * own (a RAM file system laid out as the encrypted homes are), as in
 * security/apps_test.c. Without that disk there is nothing to test.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "security/security.h"
#include "security/apps.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/sha256.h"
#include "test/ktest.h"

#define KAPPS "/disk/Kovalen/kapp"
#define TOP   "/tmp/ktkapp"
#define APPS  TOP "/Kovalen/Apps"

static char *output;

/* The program's output and input files go once it ended (its output is
 * in `output`): /tmp is RAM for every later test, and the runner fails a
 * test that leaves names there (src/test/ktest.c; K654). */
static void forget_std_files(void)
{
    vfs_unlink("/tmp/kapp-test.out");
    vfs_unlink("/tmp/kapp-test.in");
}

static int run_as(struct cred who, const char *const *argv, size_t argc)
{
    kfree(output);
    output = NULL;
    struct vfs_file *log, *in;
    int err = vfs_open("/tmp/kapp-test.out", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
    if (err < 0)
        return err;
    /* An empty input: a question would be answered "no". */
    err = vfs_open("/tmp/kapp-test.in", FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &in);
    if (err < 0) {
        vfs_close(log);
        return err;
    }
    struct spawn_std std = {
        .object = { &in->object, &log->object, &log->object },
        .rights = { RIGHT_READ, RIGHT_WRITE, RIGHT_WRITE },
    };
    struct process *p;
    err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &who, &std, &p);
    vfs_close(log);
    vfs_close(in);
    if (err < 0) {
        forget_std_files();
        return err;
    }
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(120000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, timer_deadline_ms(10000));
        code = -ETIMEDOUT;
    }
    process_release(p);
    void *data;
    size_t size;
    if (vfs_read_whole("/tmp/kapp-test.out", 1 << 20, &data, &size) == 0) {
        output = kmalloc(size + 1);
        if (output != NULL) {
            memcpy(output, data, size);
            output[size] = '\0';
        }
        kfree(data);
    }
    forget_std_files();
    return code;
}

#define RUN(who, ...) ({                                                     \
    const char *argv_[] = { __VA_ARGS__ };                                   \
    run_as(who, argv_, sizeof argv_ / sizeof argv_[0]);                      \
})
#define KCHECK_RUN(code, want) do {                                          \
    int got_ = (code);                                                       \
    if (got_ != (want))                                                      \
        kprintf("it said:\n%s\n", output ? output : "(nothing)");           \
    KCHECK_EQ(got_, want);                                                   \
} while (0)

static bool said(const char *part)
{
    return output != NULL && strstr(output, part) != NULL;
}

/* The app's data folder, as its self-test said ("data: PATH"). */
static void data_folder(char *out)
{
    out[0] = '\0';
    const char *at = output != NULL ? strstr(output, "data: ") : NULL;
    if (at == NULL)
        return;
    at += 6;
    size_t n = 0;
    while (at[n] != '\0' && at[n] != '\n' && n + 1 < FILE_PATH_MAX)
        n++;
    memcpy(out, at, n);
    out[n] = '\0';
}

/* Entries in the apps' folder (hidden ones too): nothing half-installed.
 * The records' folder (apps.c, THE RECORD) is not an app. */
static int entries(void)
{
    struct vfs_file *dir;
    if (vfs_open(APPS, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return -1;
    struct file_entry e;
    int n = 0;
    while (vfs_readdir(dir, &e) == 1)
        n += strcmp(e.name, APPS_RECORDS) != 0;
    vfs_close(dir);
    return n;
}

/* The records kept (APPS_RECORDS): one per installed app. */
static int records(void)
{
    struct vfs_file *dir;
    if (vfs_open(APPS "/" APPS_RECORDS, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return 0;
    struct file_entry e;
    int n = 0;
    while (vfs_readdir(dir, &e) == 1)
        n++;
    vfs_close(dir);
    return n;
}

/* A small file made by the kernel, for the tests below. */
static int kt_put(const char *path, const char *text)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n == (long)strlen(text) ? 0 : -EIO;
}

/* --delete-data's race (audit 18 H2): in the middle of the walk, once the
 * first of sub's two files is gone - between the lookup of the second and
 * its removal - sub is swapped for a link to the victim folder, which
 * holds files of the same names. */
#define KT_HOME2 "/home/ktdata2/AppData/hello-window"
static struct { int done; int err; } data_race;

static void data_race_hook(void *arg)
{
    (void)arg;
    struct file_info info;
    if (data_race.done || vfs_lstat(KT_HOME2 "/sub", &info) < 0 || info.type != FILE_TYPE_DIR)
        return;
    bool a = vfs_lstat(KT_HOME2 "/sub/a.txt", &info) == 0;
    bool b = vfs_lstat(KT_HOME2 "/sub/b.txt", &info) == 0;
    if (a == b)
        return;                             /* not yet, or both gone */
    data_race.done = 1;
    data_race.err = vfs_rename(KT_HOME2 "/sub", "/home/ktdata2/sub_real");
    if (data_race.err == 0)
        data_race.err = vfs_symlink("/tmp/ktvictim/hello-window", KT_HOME2 "/sub");
}

/*
 * `uninstall --delete-data` runs as root in trees each account owns and
 * can change meanwhile (audit 18 H2, K1871). Root must never delete
 * outside them: one account's AppData is a link to another folder (the
 * old walk, by full paths, followed it and emptied the victim), and
 * another account swaps a folder of its tree for a link in the middle of
 * the walk. The victim's files all stay; the real data (`data`, the test
 * account's) is deleted; the exit code and the words say what was kept.
 */
static void delete_data_never_leaves_the_homes(struct ktest_context *ktest_ctx, const char *data)
{
    struct file_info info;
    vfs_mkdir("/tmp/ktvictim");
    vfs_mkdir("/tmp/ktvictim/hello-window");
    KCHECK_EQ(kt_put("/tmp/ktvictim/hello-window/keep.txt", "someone else's"), 0);
    KCHECK_EQ(kt_put("/tmp/ktvictim/hello-window/a.txt", "victim a"), 0);
    KCHECK_EQ(kt_put("/tmp/ktvictim/hello-window/b.txt", "victim b"), 0);
    KCHECK_EQ(vfs_mkdir("/home/ktdata1"), 0);
    KCHECK_EQ(vfs_symlink("/tmp/ktvictim", "/home/ktdata1/AppData"), 0);
    KCHECK_EQ(vfs_mkdir("/home/ktdata2"), 0);
    KCHECK_EQ(vfs_mkdir("/home/ktdata2/AppData"), 0);
    KCHECK_EQ(vfs_mkdir(KT_HOME2), 0);
    KCHECK_EQ(vfs_mkdir(KT_HOME2 "/sub"), 0);
    KCHECK_EQ(kt_put(KT_HOME2 "/sub/a.txt", "mine a"), 0);
    KCHECK_EQ(kt_put(KT_HOME2 "/sub/b.txt", "mine b"), 0);

    data_race.done = 0;
    data_race.err = 0;
    vfs_beneath_set_test_hook(data_race_hook, NULL);
    int code = RUN(CRED_ROOT, "kondensar", "uninstall", "hello-window", "--delete-data", "--yes");
    vfs_beneath_set_test_hook(NULL, NULL);
    if (code != 9)
        kprintf("uninstall --delete-data: exit %d:\n%s\n", code, output ? output : "");
    KCHECK_EQ(code, 9);                     /* uninstalled; some data kept */
    KCHECK_EQ(data_race.done, 1);
    KCHECK_EQ(data_race.err, 0);
    /* Nothing outside the homes' own trees went. */
    KCHECK_EQ(vfs_stat("/tmp/ktvictim/hello-window/keep.txt", &info), 0);
    KCHECK_EQ(vfs_stat("/tmp/ktvictim/hello-window/a.txt", &info), 0);
    KCHECK_EQ(vfs_stat("/tmp/ktvictim/hello-window/b.txt", &info), 0);
    /* Said, not hidden: the link on the way, and the tree not all gone. */
    KCHECK(said("Skipped /home/ktdata1/AppData/hello-window: a link is on the way"));
    KCHECK(said("Not all of " KT_HOME2 " was deleted"));
    KCHECK(said("still hold data of hello-window"));
    /* The real data went. */
    KCHECK_EQ(vfs_stat(data, &info), -ENOENT);

    /* Put back: the fake homes and the victim. */
    vfs_unlink(KT_HOME2 "/sub");
    vfs_unlink("/home/ktdata2/sub_real/a.txt");
    vfs_unlink("/home/ktdata2/sub_real/b.txt");
    vfs_rmdir("/home/ktdata2/sub_real");
    vfs_rmdir(KT_HOME2);
    vfs_rmdir("/home/ktdata2/AppData");
    vfs_rmdir("/home/ktdata2");
    vfs_unlink("/home/ktdata1/AppData");
    vfs_rmdir("/home/ktdata1");
    vfs_unlink("/tmp/ktvictim/hello-window/keep.txt");
    vfs_unlink("/tmp/ktvictim/hello-window/a.txt");
    vfs_unlink("/tmp/ktvictim/hello-window/b.txt");
    vfs_rmdir("/tmp/ktvictim/hello-window");
    vfs_rmdir("/tmp/ktvictim");
}

KTEST(apps_kapp_install_update_uninstall_end_to_end)
{
    struct file_info info;
    if (vfs_stat(KAPPS "/names.txt", &info) < 0) {
        kprintf("(no packages on a host-made disk: nothing to test)\n");
        return;
    }
    struct filesystem *saved_fs;
    static char saved_mount[FILE_PATH_MAX], saved_folder[FILE_PATH_MAX];
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    exec_policy_test_open(false);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    vfs_unmount(TOP);
    vfs_mkdir(TOP);
    KCHECK_EQ(vfs_mount(TOP, fs), 0);
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_chmod(TOP "/Kovalen/System", 0700);
    vfs_mkdir(APPS);

    /* Without the persistent partition: refused, pointing at the setup. */
    apps_detach();
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window.kapp", "--yes"), 4);
    KCHECK(said("Keep your files on this stick"));
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "apps"), 0);
    KCHECK(said("not kept on this stick"));

    apps_attach(fs, APPS);
    security_store_attach(fs, TOP, "Kovalen/System");

    /* Only root installs. */
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "install", KAPPS "/hello-window.kapp", "--yes"), 3);
    KCHECK(said("only root"));
    KCHECK_EQ(entries(), 0);
    /* Asked, and not answered yes: nothing. */
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window.kapp"), 1);
    KCHECK(said("Version: 1.0") && said("Hello Window") && said("Not installed"));
    KCHECK(said("Network: never"));             /* its `network = no` (G7) */
    KCHECK_EQ(entries(), 0);

    /* Installed: it runs - by its name, as anyone - reads its own file
     * and keeps its data in the home. */
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window.kapp", "--yes"), 0);
    KCHECK(said("installed"));
    KCHECK_EQ(entries(), 1);
    KCHECK_RUN(RUN(CRED_USER, "hello-window", "--selftest"), 0);
    KCHECK(said("Hello from an installed app! (start 1)"));
    static char data[FILE_PATH_MAX], starts[FILE_PATH_MAX];
    data_folder(data);
    ksnprintf(starts, sizeof starts, "%s/starts.txt", data);
    KCHECK(strncmp(data, "/home/", 6) == 0);
    KCHECK_EQ(vfs_stat(starts, &info), 0);
    KCHECK_EQ(vfs_stat(APPS "/hello-window/hello-window", &info), 0);
    KCHECK(info.uid == UID_ROOT && (info.mode & 0777) == 0555);
    KCHECK_EQ(vfs_stat(APPS "/hello-window/data/message.txt", &info), 0);
    KCHECK(info.uid == UID_ROOT && (info.mode & 0777) == 0444);
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps"), 0);
    KCHECK(said("hello-window") && said("1.0") && !said("changed"));

    /* Every hostile package is refused, and writes nothing. */
    static const char *const bad[] = {
        "slip", "absolute", "backslash", "link", "noconf", "conf", "noprogram", "badname",
        "sysname", "terminal", "terminalname", "twice", "bomb", "crc", "tar",
        "requiresnew", "requireszero", "nomark", "marknewer", "minornewer", "minorsecond",
        "selftest",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char path[FILE_PATH_MAX];
        ksnprintf(path, sizeof path, KAPPS "/bad-%s.kapp", bad[i]);
        int code = RUN(CRED_ROOT, "kondensar", "install", path, "--yes");
        if (code != 5)
            kprintf("bad-%s.kapp: exit %d:\n%s\n", bad[i], code, output ? output : "");
        KCHECK_EQ(code, 5);
        KCHECK_EQ(entries(), 1);
    }
    KCHECK_RUN(RUN(CRED_USER, "hello-window", "--selftest"), 0);

    /* The same app again is an update; the data stays. */
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window-2.kapp", "--yes"), 0);
    KCHECK(said("replaces version 1.0") && said("updated"));
    KCHECK_EQ(entries(), 1);
    KCHECK_RUN(RUN(CRED_USER, "hello-window", "--selftest"), 0);
    KCHECK(said("(start 3)"));         /* one more start after the bad packages */
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps"), 0);
    KCHECK(said("2.0"));

    /* Changed on the disk behind the system's back: refused, and `apps`
     * says to install it again. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(APPS "/hello-window/message.txt", FILE_WRITE, &f), 0);
    if (f != NULL) {
        vfs_write(f, "J", 1);
        vfs_close(f);
    }
    KCHECK_EQ(RUN(CRED_USER, "hello-window", "--selftest"), -EUNTRUSTED);
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps"), 0);
    KCHECK(said("install it again"));
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window-2.kapp", "--yes"), 0);
    KCHECK_RUN(RUN(CRED_USER, "hello-window", "--selftest"), 0);

    /* Uninstalled: only root; the app goes, the data stays unless asked. */
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "uninstall", "hello-window", "--yes"), 3);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "hello-window", "--yes"), 0);
    KCHECK_EQ(entries(), 0);
    KCHECK_EQ(vfs_stat(starts, &info), 0);
    KCHECK_EQ(RUN(CRED_USER, "hello-window", "--selftest"), -ENOENT);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "hello-window", "--yes"), 7);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window.kapp", "--yes"), 0);
    delete_data_never_leaves_the_homes(ktest_ctx, data);
    KCHECK_EQ(vfs_stat(data, &info), -ENOENT);

    kfree(output);
    output = NULL;
    apps_detach();
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    vfs_unmount(TOP);
    vfs_rmdir(TOP);
}

/*
 * `apps check NAME` (debt K226): an installed app changed behind the
 * system's back - one file changed, one deleted, one added - is refused,
 * the refusal points at `apps check`, and that lists all three (the
 * kernel's SECURITY_APP_CHECK lines and Kondensar's words for them), not
 * just the first difference. A record that is not the installed manifest
 * any more is not believed: then only "changed, can't tell which". Each
 * install keeps one record; an uninstall takes it away.
 */
KTEST(apps_check_lists_every_changed_missing_and_added_file)
{
    struct file_info info;
    if (vfs_stat(KAPPS "/names.txt", &info) < 0) {
        kprintf("(no packages on a host-made disk: nothing to test)\n");
        return;
    }
    struct filesystem *saved_fs;
    static char saved_mount[FILE_PATH_MAX], saved_folder[FILE_PATH_MAX];
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    exec_policy_test_open(false);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    vfs_unmount(TOP);
    vfs_mkdir(TOP);
    KCHECK_EQ(vfs_mount(TOP, fs), 0);
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_chmod(TOP "/Kovalen/System", 0700);
    vfs_mkdir(APPS);
    apps_attach(fs, APPS);
    security_store_attach(fs, TOP, "Kovalen/System");
    static char lines[4096];

    /* Nothing installed: said so. */
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps", "check", "hello-window"), 7);
    KCHECK(said("no app called 'hello-window'"));
    KCHECK_EQ(apps_check_files("hello-window", lines, sizeof lines), -ENOENT);

    /* Installed: its record is kept, and it is exactly as installed. */
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window.kapp", "--yes"), 0);
    KCHECK_EQ(records(), 1);
    KCHECK_EQ(vfs_stat(APPS "/" APPS_RECORDS "/hello-window", &info), 0);
    KCHECK(info.uid == UID_ROOT && (info.mode & 0777) == 0444);
    KCHECK_EQ(apps_check_files("hello-window", lines, sizeof lines), 0);
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps", "check", "hello-window"), 0);
    KCHECK(said("exactly as it was installed"));

    /* One file changed, one deleted, one added - behind its back. */
    struct vfs_file *f = NULL;
    KCHECK_EQ(vfs_open(APPS "/hello-window/message.txt", FILE_WRITE, &f), 0);
    if (f != NULL) {
        vfs_write(f, "J", 1);
        vfs_close(f);
    }
    KCHECK_EQ(vfs_unlink(APPS "/hello-window/data/message.txt"), 0);
    f = NULL;
    KCHECK_EQ(vfs_open(APPS "/hello-window/extra.txt", FILE_WRITE | FILE_CREATE, &f), 0);
    if (f != NULL) {
        vfs_write(f, "x", 1);
        vfs_close(f);
    }
    vfs_chmod(APPS "/hello-window/extra.txt", 0444);

    /* Refused, and the refusal says where to look. */
    KCHECK_EQ(RUN(CRED_USER, "hello-window", "--selftest"), -EUNTRUSTED);
    static char why[288];
    KCHECK(apps_refusal("hello-window", why, sizeof why));
    KCHECK(strstr(why, "install it again") != NULL);
    KCHECK(strstr(why, "'apps check hello-window'") != NULL);

    /* The kernel's answer: all three, in path order. */
    KCHECK_EQ(apps_check_files("hello-window", lines, sizeof lines), 3);
    KCHECK(strcmp(lines, "missing\tdata/message.txt\nadded\textra.txt\n"
                         "changed\tmessage.txt\n") == 0);
    if (strcmp(lines, "missing\tdata/message.txt\nadded\textra.txt\nchanged\tmessage.txt\n"))
        kprintf("apps_check_files said:\n%s\n", lines);
    /* Counted even when they don't fit; only whole lines kept. */
    static char small[30];
    KCHECK_EQ(apps_check_files("hello-window", small, sizeof small), 3);
    KCHECK(strcmp(small, "missing\tdata/message.txt\n") == 0);

    /* Kondensar's words, as anyone. */
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps", "check", "hello-window"), 8);
    KCHECK(said("3 differences"));
    KCHECK(said("changed: message.txt") && said("missing: data/message.txt") &&
           said("added:   extra.txt"));
    KCHECK(said("install it again") && said("install FILE.kapp"));
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps"), 0);
    KCHECK(said("[changed: install it again]") && said("apps check hello-window"));
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps", "check"), 2);

    /* A record that is not the installed manifest is not believed. */
    f = NULL;
    KCHECK_EQ(vfs_open(APPS "/" APPS_RECORDS "/hello-window", FILE_WRITE | FILE_APPEND, &f), 0);
    if (f != NULL) {
        vfs_write(f, "d\tzzz\n", 6);
        vfs_close(f);
    }
    KCHECK_EQ(apps_check_files("hello-window", lines, sizeof lines), 1);
    KCHECK(strcmp(lines, "unknown\t.\n") == 0);
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps", "check", "hello-window"), 8);
    KCHECK(said("which file can't be told"));

    /* Installed again: as installed, with a new record; then gone. */
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window.kapp", "--yes"), 0);
    KCHECK_EQ(apps_check_files("hello-window", lines, sizeof lines), 0);
    KCHECK_RUN(RUN(CRED_USER, "hello-window", "--selftest"), 0);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "hello-window", "--delete-data",
                   "--yes"), 0);   /* its start count too: tests that follow count from 1 */
    KCHECK_EQ(records(), 0);
    KCHECK_EQ(entries(), 0);

    kfree(output);
    output = NULL;
    apps_detach();
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    vfs_unmount(TOP);
    vfs_rmdir(TOP);
}

/*
 * Settings > Apps (user/programs/settings/page_apps.c) uninstalls the way
 * its Uninstall button does: `settings --uninstall-app NAME` builds the
 * page's command, types it into a hidden shell of its own (a terminal,
 * SYS_TERMINAL_OPEN, as the page does) and reads the answer with the
 * page's own code, printing the message the page would show. Without a
 * window there is nobody to ask root's password, so it runs as root (the
 * page's sudo and password path is the Users page's, and reading its
 * answers is checked by `settings --selftest`). Also: an app removed
 * while its program is open - the open image keeps working, the app
 * can't be started again, and the leftovers go at the next start.
 */
KTEST(apps_uninstall_as_settings_apps_page_does)
{
    struct file_info info;
    if (vfs_stat(KAPPS "/names.txt", &info) < 0) {
        kprintf("(no packages on a host-made disk: nothing to test)\n");
        return;
    }
    struct filesystem *saved_fs;
    static char saved_mount[FILE_PATH_MAX], saved_folder[FILE_PATH_MAX];
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    exec_policy_test_open(false);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    vfs_unmount(TOP);
    vfs_mkdir(TOP);
    KCHECK_EQ(vfs_mount(TOP, fs), 0);
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_chmod(TOP "/Kovalen/System", 0700);
    vfs_mkdir(APPS);

    /* No place for apps: said in words. */
    apps_detach();
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--uninstall-app", "hello-window"), 4);
    KCHECK(said("No apps here"));

    apps_attach(fs, APPS);
    security_store_attach(fs, TOP, "Kovalen/System");
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window.kapp", "--yes"), 0);
    KCHECK_RUN(RUN(CRED_USER, "hello-window", "--selftest"), 0);
    static char data[FILE_PATH_MAX], starts[FILE_PATH_MAX];
    data_folder(data);
    ksnprintf(starts, sizeof starts, "%s/starts.txt", data);
    KCHECK_EQ(vfs_stat(starts, &info), 0);

    /* Not root, and no window to ask root's password in: refused. */
    KCHECK_RUN(RUN(CRED_USER, "settings", "--uninstall-app", "hello-window"), 3);
    KCHECK_EQ(entries(), 1);
    /* Only an app's name is ever typed into the shell. */
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--uninstall-app", "x;reboot"), 1);
    KCHECK(said("not an app's name"));
    KCHECK_EQ(entries(), 1);
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--uninstall-app"), 2);

    /* The app is "running": its program held open as the loader holds
     * it (exec_policy_open_image: checked, and nobody may write it). */
    struct vfs_file *image = NULL;
    uint64_t image_size = 0;
    KCHECK_EQ(exec_policy_open_image(APPS "/hello-window/hello-window", 64u << 20, &image,
                                     &image_size), 0);
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--uninstall-app", "hello-window"), 0);
    KCHECK(said("Hello Window was uninstalled") && said("~/AppData/hello-window"));
    struct security_app *list = kmalloc(sizeof *list * 4);
    KCHECK(list != NULL);
    if (list != NULL)
        KCHECK_EQ(apps_list(list, 4), 0);
    kfree(list);
    KCHECK_EQ(vfs_stat(APPS "/hello-window", &info), -ENOENT);
    if (image != NULL) {
        /* The running program's bytes are still there for it. */
        char head[4] = { 0 };
        KCHECK_EQ(vfs_read(image, head, 4), 4);
        KCHECK(head[0] == 0x7F && head[1] == 'E' && head[2] == 'L' && head[3] == 'F');
        exec_policy_close_image(image);
    }
    /* It can't be started again; the data stays (not asked). */
    KCHECK_EQ(RUN(CRED_USER, "hello-window", "--selftest"), -ENOENT);
    KCHECK_EQ(vfs_stat(starts, &info), 0);
    /* What couldn't be deleted while open goes at the next start. */
    security_store_attach(fs, TOP, "Kovalen/System");
    KCHECK_EQ(entries(), 0);

    /* Gone already: said so. */
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--uninstall-app", "hello-window"), 7);
    KCHECK(said("No app of that name"));

    /* With everyone's data. */
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/hello-window.kapp", "--yes"), 0);
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--uninstall-app", "hello-window", "--delete-data"),
               0);
    KCHECK(said("Hello Window was uninstalled, and its data in ") && said("deleted"));
    KCHECK_EQ(vfs_stat(data, &info), -ENOENT);
    KCHECK_EQ(entries(), 0);

    kfree(output);
    output = NULL;
    apps_detach();
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    vfs_unmount(TOP);
    vfs_rmdir(TOP);
}

/* Copy a package to `to` (any name). */
static bool copy_package(const char *from, const char *to)
{
    void *data;
    size_t size;
    if (vfs_read_whole(from, 64u << 20, &data, &size) < 0)
        return false;
    struct vfs_file *f = NULL;
    bool ok = vfs_open(to, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0 &&
              vfs_write(f, data, size) == (long)size;
    if (f != NULL)
        vfs_close(f);
    kfree(data);
    return ok;
}

/* Files left in /tmp by the install window (its path files). */
/* "--sha256=" and the SHA-256 of `path`'s bytes as 64 hex digits (K487:
 * what the root dialog puts in its request); false if it can't be read. */
static bool sha_option(const char *path, char out[9 + 64 + 1])
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(path, 64u << 20, &data, &size) != 0 || data == NULL) {
        kfree(data);
        return false;
    }
    uint8_t h[SHA256_SIZE];
    sha256(data, size, h);
    kfree(data);
    static const char digits[] = "0123456789abcdef";
    memcpy(out, "--sha256=", 9);
    for (int i = 0; i < SHA256_SIZE; i++) {
        out[9 + 2 * i] = digits[h[i] >> 4];
        out[9 + 2 * i + 1] = digits[h[i] & 15];
    }
    out[9 + 64] = '\0';
    return true;
}

static int path_files_left(void)
{
    struct vfs_file *dir;
    if (vfs_open("/tmp", FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return -1;
    struct file_entry e;
    int n = 0;
    while (vfs_readdir(dir, &e) == 1)
        n += strncmp(e.name, "settings-install-", 17) == 0;
    vfs_close(dir);
    return n;
}

/*
 * The install window (debt K228; `settings --install-app FILE`, which
 * Files' Install opens): a package whose path holds a double quote, a
 * semicolon, a tab, a newline and a control character installs - the
 * path goes to the installer in a file, never through the shell line
 * (Terminal's `sudo install "FILE"` could not take it). Without a window
 * (--no-window, as root: nobody to ask a password of) it does what the
 * window does - the same path file, hidden shell, `install --path-file
 * --expect --progress` and reading of the answer - and prints the
 * window's message. Also: a package the installer refuses (a bad CRC,
 * found only when it is tested) and one the window refuses itself, an
 * update, not root, and no path file left behind.
 */
KTEST(apps_install_window_takes_any_file_name)
{
    struct file_info info;
    if (vfs_stat(KAPPS "/names.txt", &info) < 0) {
        kprintf("(no packages on a host-made disk: nothing to test)\n");
        return;
    }
    struct filesystem *saved_fs;
    static char saved_mount[FILE_PATH_MAX], saved_folder[FILE_PATH_MAX];
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    exec_policy_test_open(false);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    vfs_unmount(TOP);
    vfs_mkdir(TOP);
    KCHECK_EQ(vfs_mount(TOP, fs), 0);
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_chmod(TOP "/Kovalen/System", 0700);
    vfs_mkdir(APPS);
    vfs_mkdir(TOP "/in");
    static const char odd[] = TOP "/in/he said \"hi\"; reboot $x\t\n\x01.kapp";
    static const char odd2[] = TOP "/in/\"v2\".kapp";
    static const char crc[] = TOP "/in/bad \"crc\".kapp";
    static const char noconf[] = TOP "/in/no\"conf.kapp";
    KCHECK(copy_package(KAPPS "/hello-window.kapp", odd));
    KCHECK(copy_package(KAPPS "/hello-window-2.kapp", odd2));
    KCHECK(copy_package(KAPPS "/bad-crc.kapp", crc));
    KCHECK(copy_package(KAPPS "/bad-noconf.kapp", noconf));
    int left = path_files_left();

    /* No place for apps: said, before anything is asked. */
    apps_detach();
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app", odd, "--no-window"), 4);
    KCHECK(said("not kept on this stick"));
    apps_attach(fs, APPS);
    security_store_attach(fs, TOP, "Kovalen/System");

    /* Not root, and no window to ask root's password in: refused. */
    KCHECK_RUN(RUN(CRED_USER, "settings", "--install-app", odd, "--no-window"), 3);
    KCHECK_EQ(entries(), 0);
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app"), 2);

    /* The odd name installs; what the window says, and the list agrees. */
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app", odd, "--no-window"), 0);
    KCHECK(said("Hello Window 1.0 (hello-window)") && said("replaces: nothing"));
    KCHECK(said("Hello Window 1.0 was installed"));
    KCHECK_EQ(entries(), 1);
    KCHECK_EQ(path_files_left(), left);
    KCHECK_RUN(RUN(CRED_USER, "hello-window", "--selftest"), 0);

    /* K487: as the root dialog's job, with the name and the SHA-256 of
     * the bytes it showed. Other bytes (here: another package's hash) or
     * another name are refused before anything is installed; malformed
     * ones are no request; the right ones install. */
    static char sha_odd[9 + 64 + 1], sha_odd2[9 + 64 + 1];
    KCHECK(sha_option(odd, sha_odd) && sha_option(odd2, sha_odd2));
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app", odd, "--no-window",
                   "--expect=hello-window", sha_odd2), 5);
    KCHECK(said("not the one that was shown"));
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app", odd, "--no-window", "--expect=other",
                   sha_odd), 5);
    KCHECK(said("not the one that was shown"));
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app", odd, "--no-window",
                   "--expect=hello-window", "--sha256=00ff"), 2);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "apps"), 0);
    KCHECK(said("1.0"));
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app", odd, "--no-window",
                   "--expect=hello-window", sha_odd), 0);
    KCHECK(said("Hello Window 1.0 was updated"));
    KCHECK_EQ(entries(), 1);
    KCHECK_EQ(path_files_left(), left);

    /* An update, from another quoted name. */
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app", odd2, "--no-window"), 0);
    KCHECK(said("replaces: 1.0") && said("Hello Window 2.0 was updated"));
    KCHECK_RUN(RUN(CRED_USER, "kondensar", "apps"), 0);
    KCHECK(said("2.0"));

    /* A damaged program (its CRC): refused when the package is judged,
     * before it is handed to the installer (audit 14 L13; it used to
     * come back from the installer as "The package was refused"). */
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app", crc, "--no-window"), 5);
    KCHECK(said("the package is damaged"));
    /* Refused by the window itself: never handed over. */
    KCHECK_RUN(RUN(CRED_ROOT, "settings", "--install-app", noconf, "--no-window"), 5);
    KCHECK(said("can't be installed") && said("app.conf"));
    KCHECK_EQ(entries(), 1);
    KCHECK_EQ(path_files_left(), left);
    KCHECK_RUN(RUN(CRED_USER, "hello-window", "--selftest"), 0);

    /* The installer's own --path-file: a file others may write is not
     * believed, and an app other than --expect's is refused. */
    struct vfs_file *f = NULL;
    KCHECK_EQ(vfs_open("/tmp/ktkapp.path", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f), 0);
    if (f != NULL) {
        vfs_write(f, odd, sizeof odd - 1);
        vfs_close(f);
    }
    vfs_chmod("/tmp/ktkapp.path", 0666);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", "--path-file", "/tmp/ktkapp.path",
                   "--yes"), 2);
    KCHECK(said("only its owner can write"));
    vfs_chmod("/tmp/ktkapp.path", 0600);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", "--path-file", "/tmp/ktkapp.path",
                   "--expect", "other", "--yes"), 5);
    KCHECK(said("it is the app hello-window now, not other"));
    /* K487: the installer's own check of the bytes it read as root. */
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", "--path-file", "/tmp/ktkapp.path",
                   "--expect", "hello-window", "--sha256", sha_odd2 + 9, "--yes"), 5);
    KCHECK(said("not the package that was shown"));
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", "--path-file", "/tmp/ktkapp.path",
                   "--sha256", "XYZ", "--yes"), 2);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", "--path-file", "/tmp/ktkapp.path",
                   "--progress", "--yes"), 0);
    KCHECK(said("Progress: checking") && said("Progress: unpacking 100%") &&
           said("Progress: installing") && said("Hello Window 1.0 updated"));
    /* The name is printed without its control characters. */
    KCHECK(!said("\x01"));
    vfs_unlink("/tmp/ktkapp.path");

    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "hello-window", "--delete-data",
                   "--yes"), 0);   /* its start count too */
    vfs_unlink(odd);
    vfs_unlink(odd2);
    vfs_unlink(crc);
    vfs_unlink(noconf);
    kfree(output);
    output = NULL;
    apps_detach();
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    vfs_rmdir(TOP "/in");
    vfs_unmount(TOP);
    vfs_rmdir(TOP);
}

/*
 * TinyCC on Kovalen (docs/MUSL.md section 8): tcc.kapp - the compiler,
 * musl's headers and libc.a, TinyCC's runtime, an app of Kovalen-apps
 * (tcc/ there) - installs as an app, and
 * then Kovalen compiles C itself. What it makes is an ordinary program
 * file, so execution control decides where it may run, as for any other:
 *   - anyone may compile (two files, libm, malloc, qsort, printf);
 *   - a program a user compiled into /tmp is THEIRS and is refused;
 *   - root compiles into a place root allowed, and there it runs;
 *   - `tcc -run` (compile into memory and jump there) can't work: no
 *     memory is ever writable and executable (W^X), so it fails cleanly;
 *   - a syntax error is an error message and exit 1, not a crash.
 * It runs when the host-made disk holds tcc.kapp: Kovalen-apps' `make
 * test-tcc` puts it in Kovalen/extapps (TEST_KAPPS); a plain `make test`
 * has none and says so.
 */
#define TCC_KAPP "/disk/Kovalen/extapps/tcc.kapp"
static const char tcc_main_c[] =
    "#include <stdio.h>\n"
    "#include <stdlib.h>\n"
    "#include <string.h>\n"
    "#include <math.h>\n"
    "int answer(void);\n"
    "static int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }\n"
    "int main(int argc, char **argv)\n"
    "{\n"
    "    int v[] = { 5, 3, 9, 1, 7 };\n"
    "    qsort(v, 5, sizeof v[0], cmp);\n"
    "    char *s = malloc(64);\n"
    "    if (s == NULL) return 2;\n"
    "    snprintf(s, 64, \"%d%d%d%d%d\", v[0], v[1], v[2], v[3], v[4]);\n"
    "    if (strcmp(s, \"13579\") != 0) return 3;\n"
    "    if (answer() != 42) return 4;\n"
    "    if (fabs(sqrt(2.0) - 1.41421356) > 1e-6) return 5;\n"
    "    printf(\"tcc on Kovalen: %s %d %.3f argc=%d\\n\", s, answer(), sqrt(2.0), argc);\n"
    "    free(s);\n"
    "    return 0;\n"
    "}\n";
static const char tcc_util_c[] =
    "int answer(void) { long long x = 6; return (int)(x * 7); }\n";
static const char tcc_bad_c[] =
    "int main(void) { return 0 }\n";

static bool put_file(const char *path, const char *text, size_t size)
{
    struct vfs_file *f = NULL;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return false;
    bool ok = vfs_write(f, text, size) == (long)size;
    vfs_close(f);
    return ok;
}

KTEST(tcc_installed_as_an_app_compiles_c_on_kovalen)
{
    struct file_info info;
    if (vfs_stat(TCC_KAPP, &info) < 0) {
        kprintf("(no tcc.kapp on the host-made disk: Kovalen-apps' make test-tcc brings it)\n");
        return;
    }
    struct filesystem *saved_fs;
    static char saved_mount[FILE_PATH_MAX], saved_folder[FILE_PATH_MAX];
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    exec_policy_test_open(false);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    vfs_unmount(TOP);
    vfs_mkdir(TOP);
    KCHECK_EQ(vfs_mount(TOP, fs), 0);
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_chmod(TOP "/Kovalen/System", 0700);
    vfs_mkdir(APPS);
    vfs_mkdir(TOP "/bin");
    /* As on a real stick (session/homes.c): the apps' folder seen at
     * /InstalledApps, where tcc was built to find its files. */
    bool made_mount = vfs_stat(APPS_PATH, &info) < 0;
    if (made_mount)
        vfs_mkdir(APPS_PATH);
    KCHECK_EQ(vfs_bind(APPS_PATH, APPS), 0);
    apps_attach(fs, APPS_PATH);
    security_store_attach(fs, TOP, "Kovalen/System");

    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", TCC_KAPP, "--yes"), 0);
    KCHECK(said("installed"));
    KCHECK_EQ(vfs_stat(APPS "/tcc/include/stdio.h", &info), 0);
    KCHECK_EQ(vfs_stat(APPS "/tcc/lib/libc.a", &info), 0);
    /* Its notices go with it (PLAN.md K259): TinyCC's LGPL 2.1, where its
     * source is, and musl's for the libc.a and crt files it carries. The
     * licence index names the first (Settings > About opens it). */
    KCHECK_EQ(vfs_stat(APPS "/tcc/licenses/COPYING.txt", &info), 0);
    KCHECK_EQ(vfs_stat(APPS "/tcc/licenses/SOURCE.txt", &info), 0);
    KCHECK_EQ(vfs_stat(APPS "/tcc/licenses/musl-COPYRIGHT.txt", &info), 0);
    /* Its app.conf says it is a command-line app (terminal = tcc -v, which
     * install checked): menus open it as `terminal --app=tcc`. A name
     * that is no such app opens nothing. */
    KCHECK_RUN(RUN(CRED_USER, "terminal", "--app=nosuch"), 2);
    KCHECK(said("not an installed command-line app"));
    KCHECK_RUN(RUN(CRED_USER, "terminal", "--app=../tcc"), 2);

    KCHECK(put_file("/tmp/kttcc-main.c", tcc_main_c, sizeof tcc_main_c - 1));
    KCHECK(put_file("/tmp/kttcc-util.c", tcc_util_c, sizeof tcc_util_c - 1));
    KCHECK(put_file("/tmp/kttcc-bad.c", tcc_bad_c, sizeof tcc_bad_c - 1));

    /* Anyone compiles; what a user made in /tmp is theirs: refused. */
    KCHECK_RUN(RUN(CRED_USER, "tcc", "-o", "/tmp/kttcc-mine", "/tmp/kttcc-main.c",
                   "/tmp/kttcc-util.c", "-lm"), 0);
    KCHECK_EQ(vfs_stat("/tmp/kttcc-mine", &info), 0);
    KCHECK(info.uid == UID_USER && info.size > 4096);
    KCHECK_EQ(RUN(CRED_USER, "/tmp/kttcc-mine"), -EUNTRUSTED);

    /* Root compiles into a place root allowed: it runs, for anyone. */
    KCHECK_RUN(RUN(CRED_ROOT, "tcc", "-o", TOP "/bin/kttcc-hello", "/tmp/kttcc-main.c",
                   "/tmp/kttcc-util.c", "-lm"), 0);
    KCHECK_EQ(vfs_stat(TOP "/bin/kttcc-hello", &info), 0);
    KCHECK(info.uid == UID_ROOT && (info.mode & 022) == 0);
    KCHECK_EQ(exec_policy_allow(TOP "/bin", 0), 0);
    KCHECK_RUN(RUN(CRED_USER, TOP "/bin/kttcc-hello", "x"), 0);
    KCHECK(said("tcc on Kovalen: 13579 42 1.414 argc=2"));

    /* Compiling into memory and running it there: refused by W^X. */
    int code = RUN(CRED_USER, "tcc", "-run", "/tmp/kttcc-util.c");
    if (code == 0)
        kprintf("tcc -run said:\n%s\n", output ? output : "(nothing)");
    KCHECK(code != 0);

    /* A mistake in the program: tcc's message and exit 1. */
    KCHECK_RUN(RUN(CRED_USER, "tcc", "-o", "/tmp/kttcc-bad", "/tmp/kttcc-bad.c"), 1);
    KCHECK(said("error"));
    KCHECK_EQ(vfs_stat("/tmp/kttcc-bad", &info), -ENOENT);

    exec_policy_disallow(TOP "/bin");
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "tcc", "--yes"), 0);
    KCHECK_EQ(RUN(CRED_USER, "tcc", "-v"), -ENOENT);
    vfs_unlink("/tmp/kttcc-main.c");
    vfs_unlink("/tmp/kttcc-util.c");
    vfs_unlink("/tmp/kttcc-bad.c");
    vfs_unlink("/tmp/kttcc-mine");
    vfs_unlink(TOP "/bin/kttcc-hello");

    kfree(output);
    output = NULL;
    apps_detach();
    vfs_unmount(APPS_PATH);
    if (made_mount)
        vfs_rmdir(APPS_PATH);
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    vfs_unmount(TOP);
    vfs_rmdir(TOP);
}

/*
 * Apps written in Lua (TK6; docs/APPS-SDK.md "Apps in Lua"): the samples'
 * packages carry the runner, kui-lua, as each app's own program next to
 * main.lua. Installed, each runs its self-test (the window drawn headless,
 * its golden picture, undo, an agent's step) as an ordinary app. The
 * script is part of the app's identity: changed behind the system's back,
 * the app is refused like any other. The app's program takes no script
 * of the caller's. /bin/kui-lua, the developer's runner, runs a script
 * given to it as a program of its own.
 */
static const char lua_dev_script[] =
    "local app = { title = 'KTEST' }\n"
    "function app.init() return { n = 0 } end\n"
    "function app.view(ui, s)\n"
    "  ui:column({ key = 'top' }, function()\n"
    "    ui:button('Add', { key = 'add', msg = 'add' })\n"
    "    ui:text('n=' .. s.n, { key = 'n' })\n"
    "  end)\n"
    "end\n"
    "function app.update(s, msg) if msg.name == 'add' then s.n = s.n + 1 end end\n"
    "function app.selftest(t)\n"
    "  t:press('top/add'); t:press('top/add')\n"
    "  t:check(t:state().n == 2, 'two presses')\n"
    "  t:check(t:meaning():find('n=2') ~= nil, 'the meaning tree')\n"
    "end\n"
    "return app\n";

KTEST(lua_apps_install_from_kapp_and_pass_their_selftests)
{
    struct file_info info;
    if (vfs_stat(KAPPS "/names.txt", &info) < 0) {
        kprintf("(no packages on a host-made disk: nothing to test)\n");
        return;
    }
    /* the GNUmakefile makes them with the rest: missing is a failure */
    KCHECK_EQ(vfs_stat(KAPPS "/lua-counter.kapp", &info), 0);
    KCHECK_EQ(vfs_stat(KAPPS "/lua-todo.kapp", &info), 0);
    KCHECK_EQ(vfs_stat(KAPPS "/lua-template.kapp", &info), 0);
    struct filesystem *saved_fs;
    static char saved_mount[FILE_PATH_MAX], saved_folder[FILE_PATH_MAX];
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    exec_policy_test_open(false);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    vfs_unmount(TOP);
    vfs_mkdir(TOP);
    KCHECK_EQ(vfs_mount(TOP, fs), 0);
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_chmod(TOP "/Kovalen/System", 0700);
    vfs_mkdir(APPS);
    apps_attach(fs, APPS);
    security_store_attach(fs, TOP, "Kovalen/System");

    /* installed, each passes its own self-test as an app */
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/lua-counter.kapp", "--yes"), 0);
    KCHECK(said("installed"));
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/lua-todo.kapp", "--yes"), 0);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/lua-template.kapp", "--yes"), 0);
    KCHECK_EQ(entries(), 3);
    /* the runner as the program, and the notices of what it is built from */
    KCHECK_EQ(vfs_stat(APPS "/lua-counter/lua-counter", &info), 0);
    KCHECK_EQ(vfs_stat(APPS "/lua-counter/main.lua", &info), 0);
    KCHECK_EQ(vfs_stat(APPS "/lua-counter/licenses/lua.txt", &info), 0);
    KCHECK_EQ(vfs_stat(APPS "/lua-counter/licenses/musl.txt", &info), 0);
    KCHECK_RUN(RUN(CRED_USER, "lua-counter", "--selftest"), 0);
    KCHECK(said("kui-lua selftest:") && said(", 0 failed"));
    KCHECK_RUN(RUN(CRED_USER, "lua-todo", "--selftest"), 0);
    KCHECK(said("kui-lua selftest:") && said(", 0 failed"));
    /* the template's self-test opens "main.lua" by its plain name: the
     * runner starts an app in its own folder, not the caller's */
    KCHECK_RUN(RUN(CRED_USER, "lua-template", "--selftest"), 0);
    KCHECK(said("kui-lua selftest:") && said(", 0 failed"));

    /* the app's program runs its own main.lua and nothing else */
    KCHECK(put_file("/tmp/ktlua-dev.lua", lua_dev_script, sizeof lua_dev_script - 1));
    KCHECK_RUN(RUN(CRED_USER, "lua-counter", "/tmp/ktlua-dev.lua", "--selftest"), 2);
    KCHECK(said("usage"));

    /* its script is part of what was installed: changed, refused */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(APPS "/lua-todo/main.lua", FILE_WRITE, &f), 0);
    if (f != NULL) {
        vfs_write(f, "x=", 2);                      /* main.lua starts "--": now not */
        vfs_close(f);
    }
    KCHECK_EQ(RUN(CRED_USER, "lua-todo", "--selftest"), -EUNTRUSTED);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/lua-todo.kapp", "--yes"), 0);
    KCHECK_RUN(RUN(CRED_USER, "lua-todo", "--selftest"), 0);

    /* the developer's runner: any script, as itself */
    KCHECK_RUN(RUN(CRED_USER, "kui-lua", "/tmp/ktlua-dev.lua", "--selftest"), 0);
    KCHECK(said(", 0 failed"));
    KCHECK_RUN(RUN(CRED_USER, "kui-lua", "/tmp/ktlua-nosuch.lua", "--selftest"), 2);
    KCHECK(said("can't read"));
    KCHECK_RUN(RUN(CRED_USER, "kui-lua"), 2);
    KCHECK(said("usage"));

    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "lua-counter", "--delete-data", "--yes"),
               0);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "lua-todo", "--delete-data", "--yes"), 0);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "lua-template", "--delete-data", "--yes"),
               0);
    KCHECK_EQ(entries(), 0);
    vfs_unlink("/tmp/ktlua-dev.lua");

    kfree(output);
    output = NULL;
    apps_detach();
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    vfs_unmount(TOP);
    vfs_rmdir(TOP);
}

/*
 * TK8b: Kovalen UI's apps in C, each built by its own Makefile with only
 * the app SDK. Installed from their packages, they pass their own
 * self-tests as ordinary apps. Contacts (apps/contacts): its file read
 * and saved by kui tasks on real threads, the dialog, the keyboard, an
 * agent's actions and refusals, a broken file left alone, and its
 * pictures in both themes - the same hashes the build machine's test
 * checks. The C template (apps/c-template): presses, its meaning tree,
 * its picture, its shortcut.
 */
KTEST(the_c_samples_install_from_kapp_and_pass_their_selftests)
{
    struct file_info info;
    if (vfs_stat(KAPPS "/names.txt", &info) < 0) {
        kprintf("(no packages on a host-made disk: nothing to test)\n");
        return;
    }
    KCHECK_EQ(vfs_stat(KAPPS "/contacts.kapp", &info), 0);
    KCHECK_EQ(vfs_stat(KAPPS "/c-template.kapp", &info), 0);
    struct filesystem *saved_fs;
    static char saved_mount[FILE_PATH_MAX], saved_folder[FILE_PATH_MAX];
    security_store_test_get(&saved_fs, saved_mount, saved_folder);
    exec_policy_test_open(false);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    vfs_unmount(TOP);
    vfs_mkdir(TOP);
    KCHECK_EQ(vfs_mount(TOP, fs), 0);
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_chmod(TOP "/Kovalen/System", 0700);
    vfs_mkdir(APPS);
    apps_attach(fs, APPS);
    security_store_attach(fs, TOP, "Kovalen/System");

    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/contacts.kapp", "--yes"), 0);
    KCHECK(said("installed"));
    KCHECK_EQ(vfs_stat(APPS "/contacts/contacts", &info), 0);
    KCHECK_EQ(vfs_stat(APPS "/contacts/licenses/musl.txt", &info), 0);
    KCHECK_RUN(RUN(CRED_USER, "contacts", "--selftest"), 0);
    KCHECK(said("contacts selftest:") && said(", 0 failed"));
    /* its own words for a wrong command line */
    KCHECK_RUN(RUN(CRED_USER, "contacts", "--nonsense"), 2);
    KCHECK(said("usage"));
    /* the self-test's file is its own, and gone afterwards */
    KCHECK(vfs_stat("/tmp/contacts-selftest.list", &info) < 0);

    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "install", KAPPS "/c-template.kapp", "--yes"), 0);
    KCHECK_RUN(RUN(CRED_USER, "c-template", "--selftest"), 0);
    KCHECK(said("c-template selftest: 0 failed"));

    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "contacts", "--delete-data", "--yes"), 0);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "c-template", "--delete-data", "--yes"),
               0);
    KCHECK_EQ(entries(), 0);

    kfree(output);
    output = NULL;
    apps_detach();
    if (saved_fs != NULL)
        security_store_attach(saved_fs, saved_mount, saved_folder);
    else
        security_store_detach();
    vfs_unmount(TOP);
    vfs_rmdir(TOP);
}

/*
 * `kondensar pack FOLDER` packs everything at FOLDER's top (audit 18 L5,
 * K1877): it took only the first 256 entries, silently, and a package
 * already in the folder - the very one being written, on a second run -
 * went into the new one. Now 300 files all go, the package never packs
 * itself, and a listing of it shows app.conf and the 300, nothing more.
 */
#define KT_PACK "/tmp/ktpack"
KTEST(kondensar_pack_packs_every_file_and_never_itself)
{
    enum { FILES = 300 };
    vfs_mkdir(KT_PACK);
    KCHECK_EQ(kt_put(KT_PACK "/app.conf",
                       "name = kt-pack\nversion = 1.0\nprogram = kt-pack\n"
                       "title = Pack test\nrequires = 1\n"), 0);
    char path[FILE_PATH_MAX];
    for (int i = 0; i < FILES; i++) {
        ksnprintf(path, sizeof path, KT_PACK "/f%03d.txt", i);
        KCHECK_EQ(kt_put(path, "x"), 0);
    }
    for (int round = 0; round < 2; round++)     /* the second: kt.kapp is there */
        KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "pack", KT_PACK, KT_PACK "/kt.kapp"), 0);
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "list", "-q", KT_PACK "/kt.kapp"), 0);
    size_t lines = 0;
    for (const char *p = output; p != NULL && *p != '\0'; p++)
        lines += *p == '\n';
    KCHECK_EQ(lines, (size_t)FILES + 1);
    KCHECK(said("f299.txt") && said("app.conf"));
    KCHECK(!said("kt.kapp"));

    vfs_unlink(KT_PACK "/kt.kapp");
    vfs_unlink(KT_PACK "/app.conf");
    for (int i = 0; i < FILES; i++) {
        ksnprintf(path, sizeof path, KT_PACK "/f%03d.txt", i);
        vfs_unlink(path);
    }
    vfs_rmdir(KT_PACK);
}
