/*
 * initk_app_test.c - initk (user/programs/initk), the service manager to
 * be process 1, passes its own self-test: the service file rules, the
 * dependency graph and the restart policy (docs/SERVICES.md sections 4
 * and 5). And the service files the boot image carries in /res/services
 * pass its check, so a broken one can't reach a release.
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

KTEST(the_initk_program_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("initk", &image, &size));
    const char *selftest[] = { "initk", "--selftest" };
    KCHECK_EQ(run(selftest, 2), 0);
    const char *bad[] = { "initk", "--no-such-option" };
    KCHECK_EQ(run(bad, 2), 2);
}

KTEST(the_initk_service_files_pass_its_check)
{
    const char *check[] = { "initk", "--check", "/res/services" };
    KCHECK_EQ(run(check, 3), 0);
}
