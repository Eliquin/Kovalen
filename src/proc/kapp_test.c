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
#include "test/ktest.h"

#define KAPPS "/disk/Kovalen/kapp"
#define TOP   "/tmp/ktkapp"
#define APPS  TOP "/Kovalen/Apps"

static char *output;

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
    if (err < 0)
        return err;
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

/* Entries in the apps' folder (hidden ones too): nothing half-installed. */
static int entries(void)
{
    struct vfs_file *dir;
    if (vfs_open(APPS, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return -1;
    struct file_entry e;
    int n = 0;
    while (vfs_readdir(dir, &e) == 1)
        n++;
    vfs_close(dir);
    return n;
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
        "sysname", "twice", "bomb", "crc", "tar",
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
    KCHECK_RUN(RUN(CRED_ROOT, "kondensar", "uninstall", "hello-window", "--delete-data",
                   "--yes"), 0);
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
