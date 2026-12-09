/*
 * apps_test.c - installed apps (security/apps.h): the hash rule, the
 * list's parser, installing, updating, uninstalling, a power cut at each
 * step, the refusal without the persistent partition, and who may do what.
 *
 * The tests attach their own apps' folder and security store (a RAM file
 * system at /tmp/ktapps, laid out as the encrypted homes are:
 * Kovalen/System, Kovalen/Apps) and put the real store back afterwards.
 * The app installed is /bin/hello under another name. The whole path
 * through a .kapp file, the `install` command and a restart is
 * kondensar_app_test.c's and tests/gpt-stick-test.sh's.
 */
#include "test/ktest.h"
#include "security/security.h"
#include "security/apps.h"
#include "abi/security.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"

#define TOP   "/tmp/ktapps"
#define APPS  TOP "/Kovalen/Apps"
#define APP   APPS "/kthello"
#define PROG  APP "/kthello"

static int put(const char *path, const void *data, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, data, size);
    vfs_close(f);
    return n < 0 ? (int)n : (size_t)n == size ? 0 : -EIO;
}

static int put_text(const char *path, const char *text)
{
    return put(path, text, strlen(text));
}

static int copy_program(const char *from, const char *to)
{
    void *image;
    size_t size;
    int err = vfs_read_whole(from, 4u << 20, &image, &size);
    if (err < 0)
        return err;
    err = put(to, image, size);
    kfree(image);
    return err;
}

/* Run `program` as an ordinary account: its exit code or the spawn error. */
static int run(const char *program)
{
    struct cred cred = CRED_USER;
    const char *argv[] = { program };
    struct process *p;
    int err = process_spawn_as(program, argv, 1, NULL, "/", 0, &cred, &p);
    if (err < 0)
        return err;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(20000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
    }
    process_release(p);
    return code;
}

/* Install kthello: /bin/hello as its program, plus `extra` (a name and
 * its text, or NULL) and an app.conf saying `version`. 0 or the error. */
static int install(const char *version, const char *extra, const char *extra_text)
{
    char staging[FILE_PATH_MAX], path[FILE_PATH_MAX], conf[160];
    int err = apps_begin("kthello", staging);
    if (err < 0)
        return err;
    ksnprintf(path, sizeof path, "%s/kthello", staging);
    err = copy_program("/bin/hello", path);
    ksnprintf(path, sizeof path, "%s/app.conf", staging);
    ksnprintf(conf, sizeof conf, "name = kthello\nversion = %s\nprogram = kthello\n", version);
    if (err == 0)
        err = put_text(path, conf);
    if (err == 0 && extra != NULL) {
        ksnprintf(path, sizeof path, "%s/%s", staging, extra);
        err = put_text(path, extra_text);
    }
    if (err < 0) {
        apps_abort(staging);
        return err;
    }
    return apps_commit("kthello", staging, "kthello");
}

static bool conf_says(const char *version)
{
    void *data;
    size_t size;
    if (vfs_read_whole(APP "/app.conf", 4096, &data, &size) < 0)
        return false;
    char want[64];
    ksnprintf(want, sizeof want, "version = %s\n", version);
    bool yes = false;
    for (size_t i = 0; i + strlen(want) <= size && !yes; i++)
        yes = memcmp((char *)data + i, want, strlen(want)) == 0;
    kfree(data);
    return yes;
}

/* Change one byte of `path` (as root) and put it back. */
static int flip_byte(const char *path, uint64_t at)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_READ | FILE_WRITE, &f);
    if (err < 0)
        return err;
    uint8_t b;
    if (vfs_pread(f, at, &b, 1) != 1) {
        vfs_close(f);
        return -EIO;
    }
    b ^= 0x20;
    if (vfs_seek(f, (int64_t)at, SEEK_SET) < 0 || vfs_write(f, &b, 1) != 1)
        err = -EIO;
    vfs_close(f);
    return err;
}

static int count_hidden(void)
{
    struct vfs_file *dir;
    if (vfs_open(APPS, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return -1;
    struct file_entry e;
    int n = 0;
    while (vfs_readdir(dir, &e) == 1)
        n += e.name[0] == '.';
    vfs_close(dir);
    return n;
}

struct saved {
    struct filesystem *fs;
    char mount[FILE_PATH_MAX], folder[FILE_PATH_MAX];
};

static struct filesystem *setup(struct saved *s)
{
    security_store_test_get(&s->fs, s->mount, s->folder);
    exec_policy_test_open(false);
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    if (fs == NULL)
        return NULL;
    vfs_unmount(TOP);                   /* (an earlier run that failed) */
    vfs_mkdir(TOP);
    if (vfs_mount(TOP, fs) < 0)
        return NULL;
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_mkdir(TOP "/Kovalen/Home");
    vfs_mkdir(APPS);
    vfs_chmod(TOP "/Kovalen/System", 0700);
    apps_attach(fs, APPS);
    security_store_attach(fs, TOP, "Kovalen/System");   /* reads the list */
    return fs;
}

static void tear_down(const struct saved *s)
{
    apps_detach();
    apps_test_cut(0);
    if (s->fs != NULL)
        security_store_attach(s->fs, s->mount, s->folder);
    else
        security_store_detach();
    /* The RAM file system goes with everything in it. */
    vfs_unmount(TOP);
    vfs_rmdir(TOP);
}

KTEST(apps_list_is_parsed_strictly)
{
    static struct app_entry e[APPS_MAX + 1];
    size_t count = 99;
    char hash[129];
    for (int i = 0; i < 128; i++)
        hash[i] = "0123456789abcdef"[i % 16];
    hash[128] = '\0';
    char good[512], text[1024];
    ksnprintf(good, sizeof good, "app\tkthello\t0123456789abcdef\tbin/kthello\t%s\n", hash);
    ksnprintf(text, sizeof text, "# c\n" APPS_LIST_HEADER "\n%s", good);
    KCHECK_EQ(apps_list_parse(text, strlen(text), e, &count), 0);
    KCHECK_EQ(count, 1);
    KCHECK_STR_EQ(e[0].name, "kthello");
    KCHECK_STR_EQ(e[0].program, "bin/kthello");
    KCHECK_EQ(e[0].hash[0], 0x01);
    /* Formatted, it reads back the same. */
    static char out[8192];
    size_t n = apps_list_format(out, sizeof out, e, 1);
    KCHECK(n > 0);
    count = 0;
    KCHECK_EQ(apps_list_parse(out, n, e + 1, &count), 0);
    KCHECK(count == 1 && memcmp(&e[0], &e[1], sizeof e[0]) == 0);
    /* An empty list is a header alone; no header is no list. */
    KCHECK_EQ(apps_list_parse(APPS_LIST_HEADER "\n", sizeof APPS_LIST_HEADER, e, &count), 0);
    KCHECK_EQ(count, 0);
    KCHECK_EQ(apps_list_parse("", 0, e, &count), -EINVAL);
    KCHECK_EQ(apps_list_parse(good, strlen(good), e, &count), -EINVAL);
    /* One wrong byte: the whole file is refused. */
    static const char *const bad[] = {
        "kovalen-installed-apps 2\n",
        APPS_LIST_HEADER "\r\n",
        APPS_LIST_HEADER,                                   /* no last newline */
        APPS_LIST_HEADER "\n\n",
        APPS_LIST_HEADER "\napp\tkthello\t0123456789abcdef\tkthello\tAB\n",
        APPS_LIST_HEADER "\napp kthello 0123456789abcdef kthello x\n",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        KCHECK_EQ(apps_list_parse(bad[i], strlen(bad[i]), e, &count), -EINVAL);
    char variant[1024];
    static const char *const swaps[][2] = {
        { "kthello", "KtHello" }, { "kthello", "-kthello" }, { "kthello", "kt/hello" },
        { "0123456789abcdef", "0123456789ABCDEF" }, { "0123456789abcdef", "0123" },
        { "bin/kthello", "../kthello" }, { "bin/kthello", "/kthello" },
        { "bin/kthello", "bin/.kthello" }, { "bin/kthello", "a/b/c/d/e" },
    };
    for (size_t i = 0; i < sizeof swaps / sizeof swaps[0]; i++) {
        const char *at = NULL;
        for (const char *p = good; *p && at == NULL; p++)
            if (strncmp(p, swaps[i][0], strlen(swaps[i][0])) == 0)
                at = p;
        KCHECK(at != NULL);
        if (at == NULL)
            continue;
        ksnprintf(variant, sizeof variant, APPS_LIST_HEADER "\n%.*s%s%s", (int)(at - good), good,
                  swaps[i][1], at + strlen(swaps[i][0]));
        KCHECK_EQ(apps_list_parse(variant, strlen(variant), e, &count), -EINVAL);
    }
    /* The same name twice; one app too many. */
    ksnprintf(text, sizeof text, APPS_LIST_HEADER "\n%s%s", good, good);
    KCHECK_EQ(apps_list_parse(text, strlen(text), e, &count), -EINVAL);
    static char many[64 * 1024];
    size_t at = (size_t)ksnprintf(many, sizeof many, APPS_LIST_HEADER "\n");
    for (int i = 0; i <= APPS_MAX; i++)
        at += (size_t)ksnprintf(many + at, sizeof many - at,
                                "app\tapp%d\t0123456789abcdef\tp\t%s\n", i, hash);
    KCHECK_EQ(apps_list_parse(many, at, e, &count), -EINVAL);
    /* The names. */
    KCHECK(apps_name_ok("a") && apps_name_ok("my-app_2"));
    KCHECK(!apps_name_ok("") && !apps_name_ok(".x") && !apps_name_ok("A") &&
           !apps_name_ok("_x") && !apps_name_ok("123456789012345678901234567890123"));
    KCHECK(apps_program_ok("Hello.app") && apps_program_ok("bin/x"));
    KCHECK(!apps_program_ok("x/") && !apps_program_ok("x//y") && !apps_program_ok(".."));
    KCHECK(apps_part_ok("a b", 3) && !apps_part_ok("a\nb", 3) && !apps_part_ok("..", 2) &&
           !apps_part_ok("a\tb", 3));
}

KTEST(apps_run_only_as_installed_hash_rule)
{
    struct saved saved;
    struct filesystem *fs = setup(&saved);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    KCHECK_EQ(install("1.0", NULL, NULL), 0);

    /* Installed: it runs, by its path and by its name; root's, read-only. */
    KCHECK_EQ(run(PROG), 0);
    KCHECK_EQ(run("kthello"), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(PROG, &info), 0);
    KCHECK(info.uid == UID_ROOT && (info.mode & 0777) == 0555);
    KCHECK_EQ(vfs_stat(APP "/app.conf", &info), 0);
    KCHECK(info.uid == UID_ROOT && (info.mode & 0777) == 0444);
    KCHECK_EQ(vfs_stat(APP, &info), 0);
    KCHECK(info.uid == UID_ROOT && (info.mode & 0777) == 0755);
    struct cred old = cred_set_current(CRED_USER);
    struct vfs_file *f = NULL;
    KCHECK_EQ(vfs_open(APP "/app.conf", FILE_WRITE, &f), -EACCES);
    KCHECK_EQ(vfs_open(APP "/new.txt", FILE_WRITE | FILE_CREATE, &f), -EACCES);
    KCHECK_EQ(vfs_unlink(PROG), -EACCES);
    cred_set_current(old);
    KCHECK_EQ(count_hidden(), 0);

    /* One changed byte - in a data file, in the program - refuses it,
     * until it is as installed again. */
    KCHECK_EQ(flip_byte(APP "/app.conf", 3), 0);
    KCHECK_EQ(run(PROG), -EUNTRUSTED);
    char why[160] = "";
    KCHECK(apps_refusal("kthello", why, sizeof why));
    KCHECK(strstr(why, "install it again") != NULL);
    KCHECK_EQ(flip_byte(APP "/app.conf", 3), 0);
    KCHECK_EQ(run(PROG), 0);
    KCHECK_EQ(vfs_stat(PROG, &info), 0);
    KCHECK_EQ(flip_byte(PROG, info.size - 1), 0);
    KCHECK_EQ(run("kthello"), -EUNTRUSTED);
    KCHECK_EQ(flip_byte(PROG, info.size - 1), 0);
    KCHECK_EQ(run("kthello"), 0);

    /* An added file, even root's and read-only; an added folder. */
    KCHECK_EQ(put_text(APP "/added.txt", "x"), 0);
    vfs_chmod(APP "/added.txt", 0444);
    KCHECK_EQ(run(PROG), -EUNTRUSTED);
    KCHECK_EQ(vfs_unlink(APP "/added.txt"), 0);
    KCHECK_EQ(vfs_mkdir(APP "/sub"), 0);
    KCHECK_EQ(run(PROG), -EUNTRUSTED);
    KCHECK_EQ(vfs_rmdir(APP "/sub"), 0);
    /* A link in the folder. */
    KCHECK_EQ(vfs_symlink("/bin/hello", APP "/link"), 0);
    KCHECK_EQ(run(PROG), -EUNTRUSTED);
    KCHECK_EQ(vfs_unlink(APP "/link"), 0);
    KCHECK_EQ(run(PROG), 0);
    /* A file another account could write. */
    KCHECK_EQ(vfs_chmod(APP "/app.conf", 0666), 0);
    KCHECK_EQ(run(PROG), -EUNTRUSTED);
    KCHECK_EQ(vfs_chmod(APP "/app.conf", 0444), 0);
    /* The program replaced by another one. */
    KCHECK_EQ(vfs_unlink(PROG), 0);
    KCHECK_EQ(copy_program("/bin/greet", PROG), 0);
    vfs_chmod(PROG, 0555);
    KCHECK_EQ(run(PROG), -EUNTRUSTED);
    KCHECK_EQ(install("1.0", NULL, NULL), 0);           /* installed again: fine */
    KCHECK_EQ(run(PROG), 0);

    /* A folder in the apps' folder that is not on the list. */
    KCHECK_EQ(vfs_mkdir(APPS "/ktother"), 0);
    KCHECK_EQ(copy_program("/bin/hello", APPS "/ktother/ktother"), 0);
    vfs_chmod(APPS "/ktother/ktother", 0555);
    KCHECK_EQ(run(APPS "/ktother/ktother"), -EUNTRUSTED);
    KCHECK_EQ(run("ktother"), -ENOENT);
    vfs_unlink(APPS "/ktother/ktother");
    vfs_rmdir(APPS "/ktother");
    /* Another file of an app is not its program. */
    KCHECK_EQ(install("1.0", "helper", "not a program"), 0);
    KCHECK_EQ(vfs_chmod(APP "/helper", 0555), 0);
    KCHECK_EQ(run(APP "/helper"), -EUNTRUSTED);
    KCHECK_EQ(vfs_chmod(APP "/helper", 0444), 0);
    /* A link elsewhere to the program runs the app (judged where it
     * really is); the same program copied elsewhere on that disk does not;
     * nor do homes. */
    KCHECK_EQ(vfs_symlink(PROG, TOP "/ktlink"), 0);
    KCHECK_EQ(run(TOP "/ktlink"), 0);
    vfs_unlink(TOP "/ktlink");
    KCHECK_EQ(copy_program("/bin/hello", TOP "/Kovalen/Home/kthello"), 0);
    vfs_chmod(TOP "/Kovalen/Home/kthello", 0555);
    KCHECK_EQ(run(TOP "/Kovalen/Home/kthello"), -EUNTRUSTED);
    vfs_unlink(TOP "/Kovalen/Home/kthello");
    /* The apps' folder reached under another path (no bind here: the
     * mount's own path is the only spelling that counts). */
    KCHECK_EQ(vfs_symlink(APPS, TOP "/Other"), 0);
    KCHECK_EQ(run(TOP "/Other/kthello/kthello"), 0);     /* a link: really APPS */
    vfs_unlink(TOP "/Other");

    /* A damaged list: nothing installed runs (the system's programs do);
     * installing again writes a good one. */
    KCHECK_EQ(security_store_replace(APPS_LIST_FILE, "garbage\n", 8), 0);
    apps_load_store();
    KCHECK_EQ(run(PROG), -EUNTRUSTED);
    KCHECK_EQ(run("hello"), 0);
    KCHECK_EQ(install("1.0", NULL, NULL), 0);
    KCHECK_EQ(run(PROG), 0);
    tear_down(&saved);
}

KTEST(apps_install_update_uninstall_and_power_cuts)
{
    struct saved saved;
    struct filesystem *fs = setup(&saved);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    struct security_app list[4];
    KCHECK_EQ(install("1.0", NULL, NULL), 0);
    KCHECK(conf_says("1.0"));
    KCHECK_EQ(apps_list(list, 4), 1);
    char first_gen[24];
    strlcpy(first_gen, list[0].gen, sizeof first_gen);
    KCHECK_STR_EQ(list[0].program, "kthello");
    KCHECK_STR_EQ(list[0].path, APP);

    /* The same app again is an update. */
    KCHECK_EQ(install("2.0", NULL, NULL), 0);
    KCHECK(conf_says("2.0"));
    KCHECK_EQ(apps_list(list, 4), 1);
    KCHECK(strcmp(list[0].gen, first_gen) != 0);
    KCHECK_EQ(run("kthello"), 0);
    KCHECK_EQ(count_hidden(), 0);
    /* The list survives a restart (read again from the store). */
    apps_load_store();
    KCHECK_EQ(apps_list(list, 4), 1);
    KCHECK_EQ(run("kthello"), 0);

    /* A power cut after unpacking, before the list: the old app. */
    apps_test_cut(1);
    KCHECK_EQ(install("3.0", NULL, NULL), -EINTR);
    apps_test_cut(0);
    KCHECK_EQ(count_hidden(), 1);
    apps_load_store();                                  /* the next start */
    KCHECK_EQ(count_hidden(), 0);
    KCHECK(conf_says("2.0"));
    KCHECK_EQ(run("kthello"), 0);
    /* After the list, before the renames: the new app, finished at the
     * next start. */
    apps_test_cut(2);
    KCHECK_EQ(install("3.0", NULL, NULL), -EINTR);
    apps_test_cut(0);
    KCHECK(conf_says("2.0"));
    KCHECK_EQ(run("kthello"), -EUNTRUSTED);             /* until it is finished */
    apps_load_store();
    KCHECK_EQ(count_hidden(), 0);
    KCHECK(conf_says("3.0"));
    KCHECK_EQ(run("kthello"), 0);
    /* Cut between the two renames: the old folder aside, the new one not
     * in place yet - finished the same way. */
    char staging[FILE_PATH_MAX], path[FILE_PATH_MAX];
    apps_test_cut(2);
    KCHECK_EQ(install("4.0", NULL, NULL), -EINTR);
    apps_test_cut(0);
    KCHECK_EQ(apps_list(list, 4), 1);
    ksnprintf(path, sizeof path, APPS "/.old-kthello-%s", list[0].gen);
    KCHECK_EQ(vfs_rename(APP, path), 0);
    apps_load_store();
    KCHECK_EQ(count_hidden(), 0);
    KCHECK(conf_says("4.0"));
    KCHECK_EQ(run("kthello"), 0);
    /* An uninstall cut before its list: still installed. */
    ksnprintf(path, sizeof path, APPS "/.remove-kthello-%s", list[0].gen);
    KCHECK_EQ(vfs_rename(APP, path), 0);
    apps_load_store();
    KCHECK_EQ(count_hidden(), 0);
    KCHECK_EQ(run("kthello"), 0);

    /* What a package can't be: a link in it, no program, a bad name, a
     * system program's name, a folder apps_begin didn't make. */
    KCHECK_EQ(apps_begin("kthello", staging), 0);
    ksnprintf(path, sizeof path, "%s/kthello", staging);
    KCHECK_EQ(copy_program("/bin/hello", path), 0);
    ksnprintf(path, sizeof path, "%s/link", staging);
    KCHECK_EQ(vfs_symlink("/bin/hello", path), 0);
    KCHECK_EQ(apps_commit("kthello", staging, "kthello"), -EINVAL);
    struct file_info info;
    KCHECK_EQ(vfs_stat(staging, &info), -ENOENT);        /* gone */
    KCHECK_EQ(apps_begin("kthello", staging), 0);
    KCHECK_EQ(apps_commit("kthello", staging, "kthello"), -ENOENT);
    KCHECK_EQ(apps_begin("kthello", staging), 0);
    KCHECK_EQ(apps_commit("ktother", staging, "kthello"), -EINVAL);
    KCHECK_EQ(apps_abort(staging), 0);
    KCHECK_EQ(apps_begin("Bad Name", staging), -EINVAL);
    KCHECK_EQ(apps_begin("hello", staging), -EEXIST);
    KCHECK_EQ(vfs_mkdir(TOP "/Kovalen/Home/keep"), 0);
    KCHECK_EQ(apps_commit("kthello", TOP "/Kovalen/Home/keep", "kthello"), -EINVAL);
    KCHECK_EQ(apps_abort(TOP "/Kovalen/Home/keep"), -EINVAL);
    KCHECK_EQ(apps_commit("kthello", APP, "kthello"), -EINVAL);
    KCHECK_EQ(vfs_stat(TOP "/Kovalen/Home/keep", &info), 0);     /* untouched */
    KCHECK_EQ(run("kthello"), 0);                                  /* and the app */
    KCHECK_EQ(count_hidden(), 0);

    /* Only root installs: the system call says no to anyone else. */
    struct cred old = cred_set_current(CRED_USER);
    KCHECK_EQ(security_syscall(SECURITY_APP_BEGIN, (uint64_t)"kthello", (uint64_t)staging, 0, 0),
              -EPERM);
    KCHECK_EQ(security_syscall(SECURITY_APP_REMOVE, (uint64_t)"kthello", 0, 0, 0), -EPERM);
    KCHECK_EQ(security_syscall(SECURITY_APP_COMMIT, (uint64_t)"kthello", (uint64_t)APP,
                               (uint64_t)"kthello", 0), -EPERM);
    cred_set_current(old);

    /* Uninstalling: the app and its line go. */
    KCHECK_EQ(apps_remove("kthello"), 0);
    KCHECK_EQ(vfs_stat(APP, &info), -ENOENT);
    KCHECK_EQ(apps_list(list, 4), 0);
    KCHECK_EQ(run("kthello"), -ENOENT);
    KCHECK_EQ(apps_remove("kthello"), -ENOENT);
    apps_load_store();
    KCHECK_EQ(apps_list(list, 4), 0);

    /* Without the persistent partition: nothing to install into. */
    apps_detach();
    KCHECK_EQ(apps_begin("kthello", staging), -ENODEV);
    KCHECK_EQ(apps_list(list, 4), -ENODEV);
    KCHECK(!apps_available());
    /* Nor with the store on another disk than the apps. */
    struct filesystem *other = vfs_mounted_at("/tmp");
    KCHECK(other != NULL && other != fs);
    apps_attach(other, APPS);
    KCHECK_EQ(apps_begin("kthello", staging), -ENODEV);
    apps_detach();
    tear_down(&saved);
}
