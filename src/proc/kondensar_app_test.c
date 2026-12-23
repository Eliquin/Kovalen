/*
 * kondensar_app_test.c - the Kondensar window (user/programs/kondensar-app)
 * checked without a screen: `kondensar-app --selftest` runs the parts
 * that never draw - the command line Files starts it with, the tree built
 * from an archive's entries, the dry run's summary - and the jobs on the
 * worker thread for real in /tmp (create, open, dry run, extract, the
 * "already there" question, cancel, test). Here we start it, expect exit
 * code 0, and check it left nothing behind; and that a wrong command
 * line ends with exit code 2 before any window is opened.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "test/ktest.h"

static int run(const char *program, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(program, argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_[0], run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);    \
})

static bool tmp_has_prefix(const char *prefix)
{
    struct vfs_file *dir;
    if (vfs_open("/tmp", FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return false;
    struct file_entry entry;
    bool found = false;
    while (!found && vfs_readdir(dir, &entry) == 1)
        found = strncmp(entry.name, prefix, strlen(prefix)) == 0;
    vfs_close(dir);
    return found;
}

KTEST(kondensar_app_is_installed)
{
    const void *image;
    size_t size;
    KCHECK(program_find("kondensar-app", &image, &size));
    KCHECK(size > 64 && memcmp(image, "\x7f" "ELF", 4) == 0);
}

KTEST(kondensar_app_selftest_passes)
{
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("kondensar-app", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("kondensar-app", "--selftest"), 0);
    KCHECK(!tmp_has_prefix("kondensar-app-selftest-"));
}

KTEST(kondensar_app_rejects_bad_arguments)
{
    KCHECK_EQ(RUN("kondensar-app", "--no-such-option"), 2);
    KCHECK_EQ(RUN("kondensar-app", "a.zip", "b.zip"), 2);
    KCHECK_EQ(RUN("kondensar-app", "--compress"), 2);
    KCHECK_EQ(RUN("kondensar-app", "--extract-here"), 2);
    KCHECK_EQ(RUN("kondensar-app", "--extract-to", "a.zip", "b.zip"), 2);
    /* A list file that isn't there: nothing to compress. */
    KCHECK_EQ(RUN("kondensar-app", "--compress-list", "/tmp/kondensar-list-none.txt"), 2);
}
