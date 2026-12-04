/*
 * permtest - checks file permissions from a program, through the system
 * calls (the kernel test perm_test.c starts it as `user`).
 *
 *     run permtest        all the checks (exit code = failures)
 *
 * Run as `user` it expects what a user's program must get: its own files
 * in /tmp are its own, root's files can be read but not changed, the
 * system's folders refuse new files, and chown is root's alone. Run as
 * root, it checks what root may do instead. Everything it makes is in
 * /tmp/permtest-* and removed again.
 */
#include "learnos.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("permtest: FAILED line %d: %s = %ld, expected %ld\n",       \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define MINE  "/tmp/permtest-mine"
#define DIR   "/tmp/permtest-dir"

/* Open and close; 0 or the error. */
static int try_open(const char *path, unsigned flags)
{
    int h = file_open(path, flags);
    if (h < 0)
        return h;
    handle_close(h);
    return 0;
}

static uint32_t mode_of(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0 ? info.mode : 0xffffffffu;
}

static void test_identity(struct account_entry *me)
{
    EXPECT(identity(me), 0);
    struct account_entry list[ACCOUNT_LIST_MAX];
    long n = account_list(list, ACCOUNT_LIST_MAX);
    EXPECT(n >= 2, 1);
    int found = 0;
    for (long i = 0; i < n; i++)
        if (list[i].uid == me->uid && strcmp(list[i].name, me->name) == 0)
            found = 1;
    EXPECT(found, 1);
    EXPECT(account_list(list, 1), 1);                   /* `max` is kept to */
    EXPECT(account_list((void *)0xffffffff80000000ull, 2), -EFAULT);
    EXPECT(identity((void *)0x1000), -EFAULT);

    /* Only the login screen the system started may try passwords. */
    EXPECT(login_try("root", "toor"), -EPERM);
    EXPECT(login_try("root", "wrong"), -EPERM);
    /* A user sees only themselves and root in the account list. */
    if (me->uid != 0)
        for (long i = 0; i < n; i++)
            EXPECT(list[i].uid == me->uid || list[i].uid == 0, 1);

    /* The process list shows our account. */
    static struct process_entry procs[PROCESS_LIST_MAX];
    long count = process_list(procs, PROCESS_LIST_MAX);
    int listed = 0;
    for (long i = 0; i < count; i++)
        if (procs[i].pid == getpid())
            listed = procs[i].uid == me->uid;
    EXPECT(listed, 1);
}

static void test_as_user(void)
{
    /* The system's files: readable, not changeable (the boot files are a
     * read-only file system: EROFS; / is root's: EACCES). */
    EXPECT(try_open("/bin/hello", FILE_READ), 0);
    EXPECT(try_open("/bin/hello", FILE_WRITE), -EROFS);
    EXPECT(try_open("/new-in-root", FILE_WRITE | FILE_CREATE), -EACCES);
    EXPECT(dir_create("/new-dir-in-root"), -EACCES);
    EXPECT(file_chmod("/bin/hello", 0777), -EROFS);
    EXPECT(file_chmod("/tmp", 0777), -EPERM);
    EXPECT(file_chown("/tmp", 1000, 100), -EPERM);

    /* Its own files in /tmp. */
    int h = file_open(MINE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    EXPECT(h >= 0, 1);
    if (h >= 0) {
        EXPECT(file_write(h, "abc", 3), 3);
        struct file_info info;
        EXPECT(file_fstat(h, &info), 0);
        EXPECT(info.uid, 1000);
        EXPECT(info.gid, 1000);             /* its own group */
        EXPECT(info.mode, 0644);
        handle_close(h);
    }
    EXPECT(file_chmod(MINE, 0400), 0);
    EXPECT(mode_of(MINE), 0400);
    EXPECT(try_open(MINE, FILE_WRITE), -EACCES);
    EXPECT(try_open(MINE, FILE_READ), 0);
    EXPECT(file_chmod(MINE, 0640), 0);
    EXPECT(try_open(MINE, FILE_WRITE), 0);
    EXPECT(file_chmod(MINE, 01000000), -EINVAL);        /* bits that don't exist */
    EXPECT(file_chmod(MINE, 0xffffffffu), -EINVAL);
    EXPECT(file_chown(MINE, 0, 0), -EPERM);
    EXPECT(file_chmod("/tmp/permtest-none", 0644), -ENOENT);
    EXPECT(file_chmod((const char *)0x1000, 0644), -EFAULT);

    /* A folder without x can't be entered; without w nothing goes in. */
    EXPECT(dir_create(DIR), 0);
    EXPECT(file_chmod(DIR, 0600), 0);
    EXPECT(chdir(DIR), -EACCES);
    EXPECT(file_chmod(DIR, 0500), 0);
    EXPECT(chdir(DIR), 0);
    EXPECT(chdir("/"), 0);
    EXPECT(try_open(DIR "/f", FILE_WRITE | FILE_CREATE), -EACCES);
    EXPECT(file_chmod(DIR, 0700), 0);
    EXPECT(try_open(DIR "/f", FILE_WRITE | FILE_CREATE), 0);
    EXPECT(file_delete(DIR "/f"), 0);
    EXPECT(dir_delete(DIR), 0);

    /* The listing carries the owners too. */
    h = file_open("/tmp", FILE_READ | FILE_DIRECTORY);
    EXPECT(h >= 0, 1);
    if (h >= 0) {
        struct file_entry e;
        int seen = 0;
        while (dir_read(h, &e) == 1)
            if (strcmp(e.name, "permtest-mine") == 0)
                seen = e.uid == 1000 && e.mode == 0640;
        EXPECT(seen, 1);
        handle_close(h);
    }
    EXPECT(file_delete(MINE), 0);

    /* A program it can't run. */
    h = file_open(MINE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h >= 0)
        handle_close(h);
    EXPECT(file_chmod(MINE, 0644), 0);
    const char *argv[] = { MINE };
    EXPECT(spawn(MINE, argv, 1), -EACCES);
    EXPECT(file_delete(MINE), 0);
}

static void test_as_root(void)
{
    EXPECT(try_open("/bin/hello", FILE_READ), 0);
    int h = file_open(MINE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    EXPECT(h >= 0, 1);
    if (h >= 0)
        handle_close(h);
    EXPECT(file_chmod(MINE, 0000), 0);
    EXPECT(try_open(MINE, FILE_READ | FILE_WRITE), 0);  /* root: anyway */
    EXPECT(file_chown(MINE, 1000, 1000), 0);
    struct file_info info;
    EXPECT(file_stat(MINE, &info), 0);
    EXPECT(info.uid, 1000);
    EXPECT(file_chown(MINE, 4242, 1000), -EINVAL);
    EXPECT(file_chown(MINE, 0x100000000ull >> 1, 1000), -EINVAL);
    EXPECT(file_delete(MINE), 0);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    file_delete(MINE);
    file_delete(DIR "/f");
    dir_delete(DIR);

    struct account_entry me;
    test_identity(&me);
    if (me.uid == 0)
        test_as_root();
    else
        test_as_user();

    if (failures == 0)
        printf("permtest: all passed (as %s)\n", me.name);
    return failures;
}
