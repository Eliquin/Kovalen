/*
 * search_app_test.c - the Search app (user/programs/search) passes its
 * own self-test: the search rules, and an index of a small tree in /tmp.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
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
    const char *selftest[] = { "search", "--selftest" };
    KCHECK_EQ(run(selftest, 2), 0);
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
