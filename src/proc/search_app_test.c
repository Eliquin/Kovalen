/*
 * search_app_test.c - the Search app (user/programs/search) passes its
 * own self-test: the search rules and typing on (narrowing), an index of
 * a small tree in /tmp (hidden files, folders left out, the path order),
 * the saved index - its file format, a round trip, cut, flipped and
 * crafted files refused, saving and loading on disk, atomically and
 * private - the refresh schedule, the settings and the start-in-the-tray
 * entry, the column widths, the tray menu, and the Ctrl+Space rules the
 * desktop follows (user/include/search_prefs.h).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "fs/vfs.h"
#include "test/ktest.h"

static int run(const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(argv[0], argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

KTEST(the_search_app_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("search", &image, &size));
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL) {
        const char *selftest[] = { "search", "--selftest", "--golden-out", "/disk/Kovalen Golden" };
        KCHECK_EQ(run(selftest, 4), 0);
    } else {
        const char *selftest[] = { "search", "--selftest" };
        KCHECK_EQ(run(selftest, 2), 0);
    }
    const char *bad[] = { "search", "--no-such-option" };
    KCHECK_EQ(run(bad, 2), 2);
}

/* The numbers PLAN.md quotes: `search --bench` (bench.c) prints them to
 * the log; here it only has to finish. */
KTEST(the_search_app_benchmark_runs)
{
    const char *bench[] = { "search", "--bench", "100000" };
    KCHECK_EQ(run(bench, 3), 0);
}
