/*
 * files_test.c - runs the file explorer's own self-test as a kernel test.
 *
 * The explorer (user/programs/files) has a core that never draws: paths,
 * reading and sorting folders, copying / moving / deleting whole trees,
 * and the checks that refuse a bad paste. `files --selftest` exercises
 * all of it for real in /tmp (and across the / and /tmp volumes, and
 * against read-only /res and /bin), prints every check that fails, and
 * exits with 0 only if all passed. This test starts it like any other
 * program and checks that exit code - the same pattern as syscalltest
 * and malloctest in proc_test.c.
 *
 * It also checks the self-test cleaned up after itself (nothing left in
 * /tmp or /) and that it leaked no kernel memory. The self-test hashes
 * the window's reference pictures too; with the host disk there, the
 * first run saves them for a person to see (user/include/golden.h;
 * tests/run-tests.sh).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "fs/vfs.h"
#include "test/ktest.h"

/* Start a program (from the kernel) and wait for its exit code. Returns
 * the exit code, or the spawn error. */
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

/* Does folder `path` hold an entry whose name starts with `prefix`? */
static bool folder_has_prefix(const char *path, const char *prefix)
{
    struct vfs_file *dir;
    if (vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return false;
    struct file_entry entry;
    bool found = false;
    while (!found && vfs_readdir(dir, &entry) == 1)
        found = strncmp(entry.name, prefix, strlen(prefix)) == 0;
    vfs_close(dir);
    return found;
}

static uint64_t live_allocations(void)
{
    struct kheap_stats s;
    kheap_get_stats(&s);
    return s.live_allocations;
}

KTEST(the_file_explorer_is_installed)
{
    const void *image;
    size_t size;
    KCHECK(program_find("files", &image, &size));
    KCHECK(size > 64 && memcmp(image, "\x7f" "ELF", 4) == 0);
}

KTEST(the_file_explorer_selftest_passes)
{
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("files", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("files", "--selftest"), 0);
    /* It removes everything it made, even on failure. */
    KCHECK(!folder_has_prefix("/tmp", "files-selftest-"));
    KCHECK(!folder_has_prefix("/", "files-selftest-"));

    /* A second run leaks nothing: every file, folder, handle and the
     * process itself are freed again. (The first run warmed up the
     * kernel heap's caches; a dying thread needs a moment to go.) */
    thread_sleep_ms(20);
    uint64_t before = live_allocations();
    KCHECK_EQ(RUN("files", "--selftest"), 0);
    thread_sleep_ms(20);
    KCHECK_EQ(live_allocations(), before);
}

KTEST(the_file_explorer_rejects_bad_arguments)
{
    /* Unknown option and too many arguments: usage, exit code 2, no
     * window opened (the test kernel has no desktop or display grab). */
    KCHECK_EQ(RUN("files", "--no-such-option"), 2);
    KCHECK_EQ(RUN("files", "/a", "/b"), 2);
    /* The JSON listing for agents: help, a wrong call, a folder that
     * isn't there (said, exit 1); none of them opens a window. */
    KCHECK_EQ(RUN("files", "--help"), 0);
    KCHECK_EQ(RUN("files", "--json", "/a", "/b"), 2);
    KCHECK_EQ(RUN("files", "--json", "/no-such-folder"), 1);
    KCHECK_EQ(RUN("files", "--json", "/tmp"), 0);
}
