/*
 * apps_test.c - installed apps (security/apps.h): the hash rule, the
 * list's parser, installing, updating, uninstalling, a power cut at each
 * step, the refusal without the persistent partition, and who may do what.
 *
 * The tests attach their own apps' folder and security store (a RAM file
 * system at /tmp/ktapps, laid out as the encrypted homes are:
 * Kovalen/System, Kovalen/Apps; for the verdict cache also an ext4 RAM
 * disk there, as the apps really are) and put the real store back
 * afterwards.
 * The app installed is /bin/hello under another name. The whole path
 * through a .kapp file, the `install` command and a restart is
 * kondensar_app_test.c's and tests/gpt-stick-test.sh's.
 */
#include "test/ktest.h"
#include "security/security.h"
#include "security/apps.h"
#include "net/netaccess.h"
#include "net/netlog.h"
#include "net/inet.h"
#include "net/firewall.h"
#include "abi/security.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "fs/storage.h"
#include "fs/ext4.h"
#include "fs/ext4_internal.h"
#include "block/block.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "shell/shell.h"
#include "shell/common.h"
#include "shell/complete.h"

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

/* Leftovers of an install or uninstall (the records' folder is not one). */
static int count_hidden(void)
{
    struct vfs_file *dir;
    if (vfs_open(APPS, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return -1;
    struct file_entry e;
    int n = 0;
    while (vfs_readdir(dir, &e) == 1)
        n += e.name[0] == '.' && strcmp(e.name, APPS_RECORDS) != 0;
    vfs_close(dir);
    return n;
}

struct saved {
    struct filesystem *fs;
    char mount[FILE_PATH_MAX], folder[FILE_PATH_MAX];
};

/* The store to give back at the tear-down. A test that failed before its
 * own tear-down (a KCHECK returns at once) leaves the store on TOP, which
 * the next setup unmounts and frees: saved as it was, the tear-down then
 * attached a freed file system, and the kernel crashed in the next mutex
 * of it (the full test run, 29 December 2026, K937). Such a store is taken
 * off first, and the real one, seen by an earlier setup, given back. */
static struct saved real_store;
static bool real_store_seen;

static void save_store(struct saved *s)
{
    security_store_test_get(&s->fs, s->mount, s->folder);
    size_t top = strlen(TOP);
    bool ours = s->fs != NULL && strncmp(s->mount, TOP, top) == 0 &&
                (s->mount[top] == '\0' || s->mount[top] == '/');
    if (!ours) {
        real_store = *s;
        real_store_seen = true;
        return;
    }
    security_store_detach();
    if (real_store_seen)
        *s = real_store;
    else
        s->fs = NULL;                   /* none known: detached at the end */
}

static struct filesystem *setup(struct saved *s)
{
    save_store(s);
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

/* An earlier test that failed before its tear-down left the store on its
 * RAM file system at TOP: the next setup takes it off and gives back the
 * real store at its tear-down, never the file system it unmounted (K937). */
KTEST(apps_setup_gives_back_the_real_store_after_a_failed_test)
{
    struct saved first;
    KCHECK(setup(&first) != NULL);      /* learns the real store */
    tear_down(&first);
    struct filesystem *real = NULL;
    static char mount[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    security_store_test_get(&real, mount, folder);
    /* What a failed test leaves: its RAM file system mounted, the store on it. */
    struct filesystem *left = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(left != NULL);
    vfs_mkdir(TOP);
    KCHECK_EQ(vfs_mount(TOP, left), 0);
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    security_store_attach(left, TOP, "Kovalen/System");
    struct saved s;
    bool set = setup(&s) != NULL;       /* unmounts `left` */
    bool given_back = s.fs == real && strcmp(s.mount, mount) == 0 &&
                      strcmp(s.folder, folder) == 0;
    if (!given_back)                    /* never attach what was freed */
        s = (struct saved){ .fs = real };
    if (!given_back) {
        strlcpy(s.mount, mount, sizeof s.mount);
        strlcpy(s.folder, folder, sizeof s.folder);
    }
    tear_down(&s);
    struct filesystem *now = NULL;
    static char now_mount[FILE_PATH_MAX], now_folder[FILE_PATH_MAX];
    security_store_test_get(&now, now_mount, now_folder);
    KCHECK(set);
    KCHECK(given_back);
    KCHECK(now == real && strcmp(now_mount, mount) == 0);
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

/* K224: the list held at most 32 apps (the store's write was 8 KiB, then
 * 16 KiB) and the 33rd install was refused. Now 128, every line at its
 * longest (32-byte names, 127-byte programs) saved whole through the
 * store and read back at the next start, the 128th installed by the real
 * install, and the 129th refused with -ENOSPC, nothing left behind. */
enum { MANY_APPS = 128 };

static int install_named(const char *name)
{
    char staging[FILE_PATH_MAX], path[FILE_PATH_MAX], conf[160];
    int err = apps_begin(name, staging);
    if (err < 0)
        return err;
    ksnprintf(path, sizeof path, "%s/%s", staging, name);
    err = copy_program("/bin/hello", path);
    ksnprintf(path, sizeof path, "%s/app.conf", staging);
    ksnprintf(conf, sizeof conf, "name = %s\nversion = 1.0\nprogram = %s\n", name, name);
    if (err == 0)
        err = put_text(path, conf);
    if (err < 0) {
        apps_abort(staging);
        return err;
    }
    return apps_commit(name, staging, name);
}

KTEST(apps_list_holds_128_apps_at_their_longest_and_refuses_the_129th)
{
    static struct app_entry e[MANY_APPS];
    memset(e, 0, sizeof e);
    for (int i = 0; i < MANY_APPS - 1; i++) {
        ksnprintf(e[i].name, sizeof e[i].name, "ktmany-%025d", i);     /* 32 bytes */
        strlcpy(e[i].gen, "0123456789abcdef", sizeof e[i].gen);
        memset(e[i].program, 'p', APPS_PROGRAM_MAX);                  /* 127 bytes */
        e[i].program[APPS_PROGRAM_MAX] = '\0';
        memset(e[i].hash, 0xA5, sizeof e[i].hash);
    }
    KCHECK_EQ(strlen(e[0].name), APPS_NAME_MAX);
    KCHECK(apps_name_ok(e[0].name) && apps_program_ok(e[0].program));
    size_t size = apps_list_size(MANY_APPS);
    KCHECK(size <= SECURITY_REQUEST_DATA_MAX);
    char *text = kmalloc(size);
    KCHECK(text != NULL);
    if (text == NULL)
        return;
    size_t n = apps_list_format(text, size, e, MANY_APPS - 1);
    KCHECK(n > 0);

    struct saved saved;
    struct filesystem *fs = setup(&saved);
    KCHECK(fs != NULL);
    if (fs == NULL) {
        kfree(text);
        return;
    }
    static struct security_app list[MANY_APPS + 1];
    /* 127 longest lines in the store: the next start reads every one. */
    KCHECK_EQ(security_store_replace(APPS_LIST_FILE, text, n), 0);
    apps_load_store();
    KCHECK_EQ(apps_list(list, MANY_APPS + 1), MANY_APPS - 1);
    KCHECK_STR_EQ(list[MANY_APPS - 2].name, e[MANY_APPS - 2].name);
    KCHECK_STR_EQ(list[MANY_APPS - 2].program, e[MANY_APPS - 2].program);
    /* The 128th through the install: the whole list saved again. */
    KCHECK_EQ(install("1.0", NULL, NULL), 0);
    KCHECK_EQ(apps_list(list, MANY_APPS + 1), MANY_APPS);
    KCHECK_EQ(run("kthello"), 0);
    apps_load_store();                                  /* the next start */
    KCHECK_EQ(apps_list(list, MANY_APPS + 1), MANY_APPS);
    KCHECK_EQ(run("kthello"), 0);
    /* The 129th: refused, its folder gone, the list as it was. */
    KCHECK_EQ(install_named("ktone-too-many"), -ENOSPC);
    KCHECK_EQ(count_hidden(), 0);
    KCHECK_EQ(apps_list(list, MANY_APPS + 1), MANY_APPS);
    apps_load_store();
    KCHECK_EQ(apps_list(list, MANY_APPS + 1), MANY_APPS);
    /* An update of one of them still fits (same count). */
    KCHECK_EQ(install("2.0", NULL, NULL), 0);
    KCHECK_EQ(apps_list(list, MANY_APPS + 1), MANY_APPS);
    KCHECK_EQ(apps_remove("kthello"), 0);
    KCHECK_EQ(apps_list(list, MANY_APPS + 1), MANY_APPS - 1);
    tear_down(&saved);
    kfree(text);
}

/* K500: a lone installed-apps.new (a first save cut before its rename)
 * is promoted only when it ends with the end line: a prefix cut between
 * two lines parses (fewer apps) but is kept aside, and no app is listed,
 * as before that save. A list saved before K500 (no end line) is still
 * read when it is `installed-apps` itself. */
KTEST(apps_list_promotes_only_a_whole_first_save)
{
    static struct app_entry e[2];
    memset(e, 0, sizeof e);
    for (int i = 0; i < 2; i++) {
        ksnprintf(e[i].name, sizeof e[i].name, "ktcut%d", i);
        strlcpy(e[i].gen, "0123456789abcdef", sizeof e[i].gen);
        strlcpy(e[i].program, "kthello", sizeof e[i].program);
        memset(e[i].hash, 0x11 * (i + 1), sizeof e[i].hash);
    }
    static char whole[4096];
    size_t n = apps_list_format(whole, sizeof whole, e, 2);
    KCHECK(n > sizeof APPS_LIST_END);
    KCHECK(apps_list_complete(whole, n));
    /* Every shorter prefix lacks it - the one between the two apps too. */
    size_t between = 0;
    for (size_t cut = 0; cut < n; cut++) {
        KCHECK(!apps_list_complete(whole, cut));
        size_t count = 0;
        static struct app_entry parsed[APPS_MAX];
        if (apps_list_parse(whole, cut, parsed, &count) == 0 && count == 1)
            between = cut;
    }
    KCHECK(between > 0);                /* (a prefix that parses exists) */
    size_t old_size = n - (sizeof APPS_LIST_END - 1);   /* a list from before K500 */
    KCHECK_EQ(apps_list_parse(whole, old_size, e, &(size_t){ 0 }), 0);

    struct saved s;
    struct filesystem *fs = setup(&s);
    KCHECK(fs != NULL);
    if (fs == NULL) {
        tear_down(&s);
        return;
    }
    struct security_app list[4];
    #define STORE TOP "/Kovalen/System"
    int wrote_cut = security_store_test_write(STORE "/" APPS_LIST_FILE ".new", whole, between);
    apps_load_store();
    long cut_count = apps_list(list, 4);
    struct file_info info;
    bool cut_aside = vfs_stat(STORE "/" APPS_LIST_FILE ".unfinished-1", &info) == 0 &&
                     info.size == between;
    bool cut_gone = vfs_stat(STORE "/" APPS_LIST_FILE, &info) == -ENOENT &&
                    vfs_stat(STORE "/" APPS_LIST_FILE ".new", &info) == -ENOENT;

    int wrote_whole = security_store_test_write(STORE "/" APPS_LIST_FILE ".new", whole, n);
    apps_load_store();
    long whole_count = apps_list(list, 4);
    bool promoted = vfs_stat(STORE "/" APPS_LIST_FILE, &info) == 0 && info.size == n &&
                    vfs_stat(STORE "/" APPS_LIST_FILE ".new", &info) == -ENOENT;

    int wrote_old = security_store_test_write(STORE "/" APPS_LIST_FILE, whole, old_size);
    apps_load_store();
    long old_count = apps_list(list, 4);
    #undef STORE
    tear_down(&s);
    KCHECK_EQ(wrote_cut, 0);
    KCHECK_EQ(cut_count, 0);
    KCHECK(cut_aside);
    KCHECK(cut_gone);
    KCHECK_EQ(wrote_whole, 0);
    KCHECK_EQ(whole_count, 2);
    KCHECK(promoted);
    KCHECK_EQ(wrote_old, 0);
    KCHECK_EQ(old_count, 2);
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
    /* kosh's built-ins and words are taken too (K655): a typed name
     * means one thing. Other names are not. */
    KCHECK_EQ(apps_begin("cd", staging), -EEXIST);
    KCHECK_EQ(apps_begin("exit", staging), -EEXIST);
    KCHECK_EQ(apps_begin("hw", staging), -EEXIST);
    KCHECK_EQ(apps_begin("install", staging), -EEXIST);
    /* And the kernel shell's commands (security review K721): an app
     * named `run` would take kosh's `run X`. Every one of them. */
    KCHECK_EQ(apps_begin("run", staging), -EEXIST);
    KCHECK_EQ(apps_begin("format", staging), -EEXIST);
    for (size_t i = 0; i < shell_command_count(); i++)
        if (apps_name_ok(shell_command_name(i)))
            KCHECK_EQ(apps_begin(shell_command_name(i), staging), -EEXIST);
    KCHECK_EQ(count_hidden(), 0);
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

/* ------------------------------------ typed by name in a shell (K655) -- */

/* `kosh -c LINE` as an ordinary account, what it and its programs write
 * to `said` (both outputs, to a file). Its exit code or a spawn error. */
static int kosh_line(const char *line, char *said, size_t size)
{
    said[0] = '\0';
    struct vfs_file *out, *in;
    int err = vfs_open("/tmp/ktapps-kosh.out", FILE_READ | FILE_WRITE | FILE_CREATE |
                       FILE_TRUNCATE, &out);
    if (err < 0)
        return err;
    vfs_chmod("/tmp/ktapps-kosh.out", 0666);
    err = vfs_open("/tmp/ktapps-kosh.in", FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE,
                   &in);
    if (err < 0) {
        vfs_close(out);
        return err;
    }
    struct spawn_std std = {
        .object = { &in->object, &out->object, &out->object },
        .rights = { RIGHT_READ, RIGHT_WRITE, RIGHT_WRITE },
    };
    struct cred cred = CRED_USER;
    const char *argv[] = { "kosh", "-c", line };
    struct process *p;
    err = process_spawn_with("kosh", argv, 3, NULL, "/", 0, &cred, &std, &p);
    vfs_close(in);
    if (err < 0) {
        vfs_close(out);
        return err;
    }
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -ETIMEDOUT;
    }
    process_release(p);
    long n = vfs_pread(out, 0, said, size - 1);
    said[n > 0 ? n : 0] = '\0';
    vfs_close(out);
    vfs_unlink("/tmp/ktapps-kosh.out");
    vfs_unlink("/tmp/ktapps-kosh.in");
    return code;
}

/* What the kernel shell says for a typed line (shell_execute). */
static void shell_says(const char *line, char *said, size_t size)
{
    char copy[SHELL_LINE_MAX];
    strlcpy(copy, line, sizeof copy);
    kprintf_capture(said, size);
    shell_execute(copy);
    kprintf_capture(NULL, 0);
}

/*
 * An installed app's command typed by name: in kosh and in the kernel's
 * shell (the Terminal's today) it starts as `run NAME` would, through the
 * same spawn and so the same hash rule; a changed app is refused in both,
 * with the reason. A name that means two things is refused by kosh,
 * naming both; /bin wins over an app of its name, and both shells say
 * which app is not run.
 */
KTEST(apps_command_typed_by_name_runs_with_the_hash_rule)
{
    struct saved saved;
    struct filesystem *fs = setup(&saved);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    KCHECK_EQ(install("1.0", NULL, NULL), 0);
    static char said[4096];

    /* kosh: by name, as an ordinary account, with an argument. */
    KCHECK_EQ(kosh_line("kthello 'two words'", said, sizeof said), 0);
    KCHECK(strstr(said, "with 2 argument(s): \"kthello\" \"two words\"") != NULL);
    KCHECK(strstr(said, "installed app") == NULL);
    KCHECK_EQ(kosh_line("kt-no-such-app", said, sizeof said), 127);
    KCHECK(strstr(said, "there is no program 'kt-no-such-app'") != NULL);
    /* The kernel's shell: quietly, as a command (no "Started" line). */
    shell_says("kthello", said, sizeof said);
    KCHECK(strstr(said, "Unknown command") == NULL && strstr(said, "Started") == NULL);
    shell_says("kt-no-such-app x", said, sizeof said);
    KCHECK_STR_EQ(said, "Unknown command 'kt-no-such-app'. Type 'help' for a list.\n");

    /* Changed on disk: refused by both, saying why. */
    struct file_info info;
    KCHECK_EQ(vfs_stat(PROG, &info), 0);
    KCHECK_EQ(flip_byte(PROG, info.size - 1), 0);
    KCHECK_EQ(kosh_line("kthello", said, sizeof said), 126);
    KCHECK(strstr(said, "the hash rule refused it") != NULL);
    KCHECK(strstr(said, "apps check kthello") != NULL);
    shell_says("kthello", said, sizeof said);
    KCHECK(strncmp(said, "kthello: can't start 'kthello': ", 32) == 0);
    KCHECK(strstr(said, "install it again") != NULL);
    KCHECK_EQ(flip_byte(PROG, info.size - 1), 0);
    KCHECK_EQ(kosh_line("kthello", said, sizeof said), 0);
    /* Not for an account the file doesn't let run it (the same r/x
     * check as `run`): the kernel decides, kosh passes it on. */
    KCHECK_EQ(vfs_chmod(PROG, 0550), 0);
    KCHECK_EQ(kosh_line("kthello", said, sizeof said), 126);
    KCHECK(strstr(said, "can't start 'kthello'") != NULL);
    KCHECK_EQ(vfs_chmod(PROG, 0555), 0);
    KCHECK_EQ(kosh_line("kthello", said, sizeof said), 0);

    /* Tab in the kernel's shell offers the app's name, as a command and
     * after `run`. */
    struct line_completion *c = kzalloc(sizeof *c);
    KCHECK(c != NULL);
    if (c != NULL) {
        static const char *const lines[] = { "kthel", "run kthel", "sudo kthel" };
        for (int i = 0; i < 3; i++) {
            size_t length = strlen(lines[i]), start = length;
            while (start > 0 && lines[i][start - 1] != ' ')
                start--;
            memset(c, 0, sizeof *c);
            c->word_length = length - start;
            memcpy(c->word, lines[i] + start, c->word_length);
            shell_complete(c, lines[i], start, NULL);
            KCHECK_EQ(c->count, 1);
            KCHECK_STR_EQ(c->common, "kthello");
        }
        kfree(c);
    }

    /*
     * Names taken twice, as an app installed before the installer kept
     * them free would be: the list written directly (the hashes don't
     * matter here: none of these is started as the app).
     */
    static struct app_entry e[3];
    memset(e, 0, sizeof e);
    static const char *const names[] = { "hw", "hello", "whoami" };
    for (int i = 0; i < 3; i++) {
        strlcpy(e[i].name, names[i], sizeof e[i].name);
        strlcpy(e[i].gen, "0123456789abcdef", sizeof e[i].gen);
        strlcpy(e[i].program, names[i], sizeof e[i].program);
        memset(e[i].hash, 0x5a, sizeof e[i].hash);
    }
    static char list[2048];
    size_t n = apps_list_format(list, sizeof list, e, 3);
    KCHECK(n > 0);
    KCHECK_EQ(security_store_replace(APPS_LIST_FILE, list, n), 0);
    apps_load_store();
    /* kosh's word `hw` and the app hw: refused, both named, nothing run. */
    KCHECK_EQ(kosh_line("hw cpu", said, sizeof said), 2);
    KCHECK(strstr(said, "'hw' means two things") != NULL);
    KCHECK(strstr(said, "sysmon --print") != NULL);
    KCHECK(strstr(said, "installed app 'hw'") != NULL);
    KCHECK(strstr(said, APPS "/hw/hw") != NULL);
    /* /bin/hello and the app hello: /bin's runs, the app is named. */
    KCHECK_EQ(kosh_line("hello", said, sizeof said), 0);
    KCHECK(strstr(said, "/bin/hello runs; the installed app 'hello'") != NULL);
    shell_says("hello", said, sizeof said);
    KCHECK(strstr(said, "(/bin/hello runs; the installed app 'hello' has the same name") != NULL);
    /* The kernel shell's own command and the app whoami: the shell's
     * runs, the app is named. */
    shell_says("whoami", said, sizeof said);
    KCHECK(strstr(said, "(this is the shell's 'whoami'; the installed app 'whoami'") != NULL);
    /* A plain /bin program is untouched by the apps. */
    KCHECK_EQ(kosh_line("echo plain", said, sizeof said), 0);
    KCHECK(strstr(said, "installed app") == NULL);
    tear_down(&saved);
}

/* ------------------------------------------------ the verdict cache -- */

/* Hashes of a whole app since boot (apps_test_hashes). */
#define HASHES() apps_test_hashes()

/* run(PROG) and how many whole-app hashes it took. */
static int run_counted(const char *program, uint64_t *hashed)
{
    uint64_t before = HASHES();
    int code = run(program);
    *hashed = HASHES() - before;
    return code;
}

KTEST(apps_second_start_of_an_unchanged_app_is_not_hashed)
{
    struct saved saved;
    struct filesystem *fs = setup(&saved);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    KCHECK_EQ(install("1.0", "data.txt", "some data\n"), 0);
    uint64_t hashed;
    /* The first start hashes the app; the next ones don't. */
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 0);
    KCHECK_EQ(run_counted("kthello", &hashed), 0);
    KCHECK_EQ(hashed, 0);

    /* Changed and put back: hashed again (fine), then remembered again. */
    KCHECK_EQ(flip_byte(APP "/data.txt", 2), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), -EUNTRUSTED);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(run_counted(PROG, &hashed), -EUNTRUSTED);
    KCHECK_EQ(hashed, 1);                           /* a "no" is never kept */
    KCHECK_EQ(flip_byte(APP "/data.txt", 2), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 0);

    /* A file of the app open for writing (a mapping could change its
     * bytes before the file): hashed at every start, kept again after. */
    struct vfs_file *writer;
    KCHECK_EQ(vfs_open(APP "/data.txt", FILE_READ | FILE_WRITE, &writer), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    vfs_close(writer);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 0);

    /* Changes that keep every byte: the owner, the mode, a name added
     * and removed again in a folder of the app, a hard link elsewhere. */
    KCHECK_EQ(vfs_chmod(APP "/data.txt", 0666), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), -EUNTRUSTED);
    KCHECK_EQ(vfs_chmod(APP "/data.txt", 0444), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(vfs_chown(APP "/data.txt", UID_USER, GID_USERS), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), -EUNTRUSTED);
    KCHECK_EQ(vfs_chown(APP "/data.txt", UID_ROOT, GID_ROOT), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(vfs_link(APP "/data.txt", TOP "/second-name"), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), -EUNTRUSTED);       /* two names */
    KCHECK_EQ(vfs_unlink(TOP "/second-name"), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);

    /* An update, an uninstall and a new install, a reload of the list:
     * each hashes again. */
    KCHECK_EQ(install("2.0", "data.txt", "some data\n"), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(apps_remove("kthello"), 0);
    KCHECK_EQ(run(PROG), -ENOENT);
    KCHECK_EQ(install("2.0", "data.txt", "some data\n"), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 0);
    apps_load_store();
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    tear_down(&saved);
}

/* On ext4, as the apps really are: a RAM disk formatted ext4, mounted at
 * TOP and laid out like the encrypted homes. */
static struct block_device *apps_disk;

static struct filesystem *attach_ext4(void)
{
    struct filesystem *fs = vfs_mounted_at(TOP);
    if (fs == NULL)
        return NULL;
    apps_attach(fs, APPS);
    security_store_attach(fs, TOP, "Kovalen/System");
    return fs;
}

static struct filesystem *setup_ext4(struct saved *s)
{
    save_store(s);
    exec_policy_test_open(false);
    apps_disk = ramdisk_create("ktapps", (24u << 20) / SECTOR_SIZE);
    if (apps_disk == NULL)
        return NULL;
    apps_disk->ejected = true;          /* mounted by hand only, here */
    if (block_register(apps_disk) < 0 || ext4_format(apps_disk, "KtApps") < 0)
        return NULL;
    vfs_unmount(TOP);                   /* (an earlier run that failed) */
    if (storage_mount(apps_disk, TOP, NULL) < 0)
        return NULL;
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(TOP "/Kovalen/System");
    vfs_mkdir(TOP "/Kovalen/Home");
    vfs_mkdir(APPS);
    vfs_chmod(TOP "/Kovalen/System", 0700);
    return attach_ext4();
}

static void tear_down_ext4(const struct saved *s)
{
    apps_detach();
    if (s->fs != NULL)
        security_store_attach(s->fs, s->mount, s->folder);
    else
        security_store_detach();
    storage_unmount(TOP);
    vfs_rmdir(TOP);
    if (apps_disk != NULL) {
        block_unregister(apps_disk);
        ramdisk_destroy(apps_disk);
        apps_disk = NULL;
    }
}

/* The raw modification time of an ext4 file (seconds and the extra
 * field), read or written back as it was - what a tool that sets file
 * times would do. The file system's lock held, as a driver call. */
struct raw_time {
    uint8_t bytes[8];
};

static int ext4_mtime(const char *relative, struct raw_time *t, bool put_back)
{
    struct filesystem *fs = vfs_mounted_at(TOP);
    if (fs == NULL)
        return -ENOENT;
    mutex_lock(&fs->lock);
    struct volume *v = volume_of(fs);
    struct node *n;
    int err = ext4_walk(v, relative, &n);
    if (err == 0) {
        if (!put_back) {
            memcpy(t->bytes, n->raw + I_MTIME, 4);
            memcpy(t->bytes + 4, n->raw + I_MTIME_EXTRA, 4);
        } else {
            err = ext4_tx_room(v, 8);
            if (err == 0) {
                memcpy(n->raw + I_MTIME, t->bytes, 4);
                memcpy(n->raw + I_MTIME_EXTRA, t->bytes + 4, 4);
                err = ext4_inode_store(v, n);
            }
            if (err == 0)
                err = ext4_node_parse(v, n);
        }
        ext4_node_put(v, n);
    }
    mutex_unlock(&fs->lock);
    return err;
}

static int nothing_to_do(struct filesystem *fs, void *arg)
{
    (void)fs;
    (void)arg;
    return 0;
}

KTEST(apps_verdict_cache_on_ext4_sees_every_change_and_remount)
{
    struct saved saved;
    struct filesystem *fs = setup_ext4(&saved);
    KCHECK(fs != NULL);
    if (fs == NULL) {
        tear_down_ext4(&saved);
        return;
    }
    KCHECK_EQ(install("1.0", "data.txt", "0123456789abcdef\n"), 0);
    uint64_t hashed;
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 0);                           /* remembered */

    /* One byte changed, the size the same, the time put back exactly:
     * still refused - the change count is the file's, not its size's or
     * time's. */
    struct file_info before, after;
    struct raw_time t;
    KCHECK_EQ(vfs_stat(APP "/data.txt", &before), 0);
    KCHECK_EQ(ext4_mtime("Kovalen/Apps/kthello/data.txt", &t, false), 0);
    KCHECK_EQ(flip_byte(APP "/data.txt", 5), 0);
    KCHECK_EQ(ext4_mtime("Kovalen/Apps/kthello/data.txt", &t, true), 0);
    KCHECK_EQ(vfs_stat(APP "/data.txt", &after), 0);
    KCHECK(after.size == before.size && after.modified == before.modified);
    KCHECK_EQ(run_counted(PROG, &hashed), -EUNTRUSTED);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(flip_byte(APP "/data.txt", 5), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 0);

    /* Changed through another path: a symbolic link to the file, and the
     * apps' folder reached under a bind mount. */
    KCHECK_EQ(vfs_symlink(APP "/data.txt", TOP "/ktlink"), 0);
    KCHECK_EQ(flip_byte(TOP "/ktlink", 1), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), -EUNTRUSTED);
    KCHECK_EQ(flip_byte(TOP "/ktlink", 1), 0);
    vfs_unlink(TOP "/ktlink");
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(vfs_mkdir(TOP "/Other"), 0);
    KCHECK_EQ(vfs_bind(TOP "/Other", APPS), 0);
    KCHECK_EQ(flip_byte(TOP "/Other/kthello/kthello", 200), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), -EUNTRUSTED);
    KCHECK_EQ(flip_byte(TOP "/Other/kthello/kthello", 200), 0);
    KCHECK_EQ(vfs_unmount(TOP "/Other"), 0);
    vfs_rmdir(TOP "/Other");
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    /* A file put in and taken out again: the folder changed. */
    KCHECK_EQ(put_text(APP "/added.txt", "x"), 0);
    KCHECK_EQ(vfs_unlink(APP "/added.txt"), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);

    /* A check of the volume (it could change it behind the driver):
     * hashed again. */
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 0);
    KCHECK_EQ(vfs_with_filesystem(TOP, nothing_to_do, NULL), 0);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);

    /* Unmounted and mounted again (the stick out and back in): hashed
     * again, then remembered again. */
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 0);
    apps_detach();
    if (saved.fs != NULL)               /* the real store meanwhile */
        security_store_attach(saved.fs, saved.mount, saved.folder);
    else
        security_store_detach();
    KCHECK_EQ(storage_unmount(TOP), 0);
    KCHECK_EQ(storage_mount(apps_disk, TOP, NULL), 0);
    KCHECK(attach_ext4() != NULL);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 1);
    KCHECK_EQ(run_counted(PROG, &hashed), 0);
    KCHECK_EQ(hashed, 0);
    tear_down_ext4(&saved);
}

/* ------------------------------------------- the network line (FR-05, G7) -- */

/* Install kthello with /bin/sockettest as its program and app.conf's
 * `network` line `line` ("network = no\n"; NULL: none). */
static int install_net(const char *line)
{
    char staging[FILE_PATH_MAX], path[FILE_PATH_MAX], conf[160];
    int err = apps_begin("kthello", staging);
    if (err < 0)
        return err;
    ksnprintf(path, sizeof path, "%s/kthello", staging);
    err = copy_program("/bin/sockettest", path);
    ksnprintf(path, sizeof path, "%s/app.conf", staging);
    ksnprintf(conf, sizeof conf, "name = kthello\nversion = 1.0\nprogram = kthello\n%s",
              line != NULL ? line : "");
    if (err == 0)
        err = put_text(path, conf);
    if (err < 0) {
        apps_abort(staging);
        return err;
    }
    return apps_commit("kthello", staging, "kthello");
}

/* Run `program` with one argument as an ordinary account: its exit code
 * or the spawn error. */
static int run_with(const char *program, const char *argument)
{
    struct cred cred = CRED_USER;
    const char *argv[] = { program, argument };
    struct process *p;
    int err = process_spawn_as(program, argv, 2, NULL, "/", 0, &cred, &p);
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

static bool network_refusal_logged(uint64_t after)
{
    static struct security_event events[128];
    size_t n = security_events_copy(events, 128, after);
    for (size_t i = 0; i < n; i++)
        if (events[i].kind == SECURITY_EVENT_NETWORK_REFUSED &&
            strstr(events[i].detail, "kthello") != NULL)
            return true;
    return false;
}

/* `sockettest net` exits 0 when it got its sockets and ping, 10 when all
 * three were refused with -EACCES (user/programs/sockettest.c). The
 * caller sets up and tears down (a failed check returns at once). */
static void network_line_checks(struct ktest_context *ktest_ctx)
{
    uint64_t refused, undeclared;

    /* No line: allowed for now, logged once per app however often. */
    KCHECK_EQ(install_net(NULL), 0);
    KCHECK_EQ(run_with("kthello", "net"), 0);
    KCHECK_EQ(run_with("kthello", "net"), 0);
    netaccess_counts(&refused, &undeclared);
    KCHECK_EQ(refused, 0u);
    KCHECK_EQ(undeclared, 1u);

    /* `network = yes`: allowed, nothing to say. */
    KCHECK_EQ(install_net("network = yes\n"), 0);
    KCHECK_EQ(run_with("kthello", "net"), 0);
    netaccess_counts(&refused, &undeclared);
    KCHECK_EQ(undeclared, 1u);
    /* ...and from its terminal window's shell too (the other half of the
     * audit 13 check below). */
    KCHECK_EQ(run_with("kthello", "net-terminal"), 0);

    /* The firewall's outgoing rules for the app (G7b, net/firewall.h):
     * none - everywhere; a list - only there; strict and no list -
     * nowhere. The same program started as a system program keeps its
     * way out. The app's name is the one the hash rule checked. */
    KCHECK_EQ(run_with("kthello", "out"), 1);
    struct net_fw_rule2 rule;
    KCHECK(net_fw_rule2_parse("allow out udp 9 to 127.0.0.1 app kthello", &rule));
    int64_t id = firewall_rule_add(&rule, false);
    KCHECK(id > 0);
    KCHECK_EQ(run_with("kthello", "out"), 0);
    KCHECK_EQ(run_with("sockettest", "out"), 1);
    KCHECK_EQ(firewall_rule_remove((uint32_t)id), 0);
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, true, false), 0);
    KCHECK_EQ(run_with("kthello", "out"), 2);
    KCHECK_EQ(run_with("sockettest", "out"), 1);
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, false, false), 0);
    KCHECK_EQ(run_with("kthello", "out"), 1);

    /* `network = no`: refused, in the security log too. */
    uint64_t before = security_events_last();
    KCHECK_EQ(install_net("network = \"no\"\n"), 0);
    KCHECK_EQ(run_with("kthello", "net"), 10);
    netaccess_counts(&refused, &undeclared);
    KCHECK_EQ(refused, 3u);                     /* TCP, UDP, the ping */
    KCHECK(network_refusal_logged(before));
    /* ...and so is a system program it starts (/bin/sockettest). */
    KCHECK_EQ(run_with("kthello", "net-child"), 10);
    /* ...and what it types into a terminal window (audit 13, finding 2:
     * the window's shell was the kernel's, whose programs had no parent
     * and so no app line; now the shell is the app's own child, kosh). */
    KCHECK_EQ(run_with("kthello", "net-terminal"), 10);
    /* The same /bin/sockettest started by anyone else keeps the network. */
    KCHECK_EQ(run_with("sockettest", "net"), 0);

    /* A line the kernel can't read refuses: when in doubt, no network
     * (the installer would have refused it; the kernel doesn't count on
     * that). */
    KCHECK_EQ(install_net("network = maybe\n"), 0);
    KCHECK_EQ(run_with("kthello", "net"), 10);
    KCHECK_EQ(install_net("network = yes\nnetwork = yes\n"), 0);
    KCHECK_EQ(run_with("kthello", "net"), 10);
    KCHECK_EQ(apps_remove("kthello"), 0);
}

KTEST(apps_network_line_decides_who_gets_sockets)
{
    struct saved saved;
    struct filesystem *fs = setup(&saved);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    netaccess_test_reset();
    network_line_checks(ktest_ctx);
    tear_down(&saved);
    netaccess_test_reset();
}

/* ------------------------------- each app's network use and cap (G7b) -- */

/* Run argv as `cred`: its exit code or the spawn error. */
static int run_as(const char *const *argv, size_t argc, struct cred cred)
{
    struct process *p;
    int err = process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &cred, &p);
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

/* kthello (sockettest) sends `count` datagrams of 1000 bytes to the test
 * network (ip.c's tap takes them), and one byte over loopback. */
static int app_sends(int count)
{
    char address[16], n[8];
    ksnprintf(address, sizeof address, "%u", TEST_NET_B);
    ksnprintf(n, sizeof n, "%d", count);
    const char *argv[] = { "kthello", "udp-send", address, "9", n, "1000" };
    return run_as(argv, 6, CRED_USER);
}

static const struct net_app_usage *app_usage(struct net_app_usage *list, const char *app)
{
    size_t n = netlog_app_usage(list, NETLOG_APPS + 2);
    for (size_t i = 0; i < n && i < NETLOG_APPS + 2; i++)
        if (strcmp(list[i].app, app) == 0)
            return &list[i];
    return NULL;
}

static void tap_drop(const uint8_t *ip, size_t length)
{
    (void)ip;
    (void)length;
}

static void app_bytes_checks(struct ktest_context *ktest_ctx, struct net_app_usage *list)
{
    KCHECK_EQ(install_net("network = yes\n"), 0);
    /* Two processes of the app: one record, both counted. */
    KCHECK_EQ(app_sends(3), 0);
    KCHECK_EQ(app_sends(2), 0);
    const struct net_app_usage *u = app_usage(list, "kthello");
    KCHECK(u != NULL);
    KCHECK_EQ(u->bytes_out, 5000u);
    KCHECK_EQ(u->local_out, 2u);                    /* loopback, apart */
    KCHECK_EQ(u->flags, 0u);
    /* The cap, through the system call (`net cap`): root's only. */
    const char *cap[] = { "ifconfig", "cap", "kthello", "6000" };
    KCHECK_EQ(run_as(cap, 4, CRED_USER), 1);
    KCHECK_EQ(run_as(cap, 4, CRED_ROOT), 0);
    /* 6000 bytes this hour: six sends, the seventh fails with -EDQUOT
     * (exit 40) - the loopback byte after it still goes. A new process
     * of the same app is over the same cap. */
    KCHECK_EQ(app_sends(10), 40);
    KCHECK_EQ(app_sends(1), 40);
    u = app_usage(list, "kthello");
    KCHECK(u != NULL);
    KCHECK_EQ(u->bytes_out, 11000u);
    KCHECK_EQ(u->local_out, 4u);
    KCHECK_EQ(u->cap_bytes, 6000u);
    KCHECK_EQ(u->hour_used, 6000u);
    KCHECK_EQ(u->sends_refused, 2u);
    KCHECK_EQ(u->flags, NET_APP_CAPPED | NET_APP_OVER_CAP);
    /* Another program (the system's sockettest) is not this app. */
    const char *system[] = { "sockettest", "udp-send", "3221225986", "9", "1", "1000" };
    KCHECK_EQ(run_as(system, 6, CRED_USER), 0);
    /* Each app's use is root's and the logged-in person's to see. */
    const char *apps[] = { "ifconfig", "apps" };
    KCHECK_EQ(run_as(apps, 2, CRED_ROOT), 0);
    const char *off[] = { "ifconfig", "cap", "kthello", "off" };
    KCHECK_EQ(run_as(off, 4, CRED_ROOT), 0);
    KCHECK_EQ(app_sends(1), 0);
    KCHECK_EQ(apps_remove("kthello"), 0);
}

KTEST(apps_network_bytes_are_counted_per_app_and_capped_across_processes)
{
    _Static_assert(TEST_NET_B == 3221225986u, "the address the test passes as text");
    struct saved saved;
    struct filesystem *fs = setup(&saved);
    KCHECK(fs != NULL);
    if (fs == NULL)
        return;
    struct net_app_usage *list = kcalloc(NETLOG_APPS + 2, sizeof *list);
    netlog_test_apps_reset();
    ip_set_test_tap(tap_drop, 1500);
    if (list != NULL)
        app_bytes_checks(ktest_ctx, list);
    netlog_app_cap("kthello", 0);
    ip_set_test_tap(NULL, 0);
    netlog_test_apps_reset();
    kfree(list);
    tear_down(&saved);
    KCHECK(list != NULL);
}

KTEST(apps_conf_network_reads_only_well_formed_lines)
{
    static const struct { const char *text; int want; } cases[] = {
        { "name = a\nversion = 1\nprogram = a\n", APPS_NETWORK_UNDECLARED },
        { "network = yes\n", APPS_NETWORK_YES },
        { "  network\t=\tno  \n", APPS_NETWORK_NO },
        { "network = \"yes\"", APPS_NETWORK_YES },            /* no last newline */
        { "# network = no\nname = a\n", APPS_NETWORK_UNDECLARED },
        { "network = Yes\n", -EINVAL },
        { "network = yes no\n", -EINVAL },
        { "network = \"yes\n", -EINVAL },
        { "network =\n", -EINVAL },
        { "network = yes\nnetwork = no\n", -EINVAL },
        { "network = yes\r\n", -EINVAL },
        { "just words\nnetwork = yes\n", -EINVAL },
        { "network yes\n", -EINVAL },
        { "networks = no\n", APPS_NETWORK_UNDECLARED },        /* another key */
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        KCHECK_EQ(apps_conf_network(cases[i].text, strlen(cases[i].text)), cases[i].want);
    static char big[APPS_CONF_MAX + 2];
    memset(big, '#', sizeof big);
    KCHECK_EQ(apps_conf_network(big, APPS_CONF_MAX + 1), -EINVAL);
    KCHECK_EQ(apps_conf_network(big, APPS_CONF_MAX), APPS_NETWORK_UNDECLARED);
}
