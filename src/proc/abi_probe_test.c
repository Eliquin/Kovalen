/*
 * abi_probe_test.c - programs built for the app interface's version 1
 * still get what it promised (user/programs/abiprobe.c; G4, G4b). The
 * probe checks behaviour - results and errors - that v1.lock can't: the
 * lock freezes numbers and layouts, this freezes what the calls do.
 *
 *   abi_v1_programs_still_work          every v1 call family: results,
 *                                       main errors (abiprobe)
 *   abi_v1_reserved_fields_and_unused_arguments_are_refused
 *                                       the reserved rule (APPS-SDK.md
 *                                       section 1), row by row
 *                                       (abiprobe reserved), as root so
 *                                       no permission check answers first
 *   abi_v1_old_binaries_still_run       programs built from pinned v1
 *                                       sources (tests/abi-v1/)
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"

/* Run abiprobe with `mode` (NULL: the default checks) as `cred` (NULL: the kernel's own, root); its exit
 * code (the number of failed checks), or -1 if it didn't start or hung. */
static int run_probe(const char *mode, const struct cred *cred)
{
    const char *argv[] = { "abiprobe", mode };
    struct process *p = NULL;
    int err = process_spawn_as("abiprobe", argv, mode != NULL ? 2 : 1, NULL, "/", 0, cred, &p);
    if (err != 0) {
        kprintf("(abiprobe didn't start: %d) ", err);
        return -1;
    }
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(60000)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

KTEST(abi_v1_programs_still_work)
{
    KCHECK_EQ(run_probe(NULL, NULL), 0);        /* failed checks, if any */
}

KTEST(abi_v1_reserved_fields_and_unused_arguments_are_refused)
{
    struct cred root = CRED_ROOT;
    KCHECK_EQ(run_probe("reserved", &root), 0);
}

/*
 * The old-binary check: two programs built from tests/abi-v1/'s pinned
 * sources, which include nothing of today's tree - the numbers, layouts,
 * start code and linker script are version 1's, written out by hand - so
 * they behave like apps built when version 1 was new. Each one's exit
 * code is its number of failed checks.
 */
KTEST(abi_v1_old_binaries_still_run)
{
    static const char *const programs[] = { "abiv1basic", "abiv1threads" };
    struct cred user = CRED_USER;
    for (size_t i = 0; i < sizeof programs / sizeof programs[0]; i++) {
        const char *argv[] = { programs[i] };
        struct process *p = NULL;
        int err = process_spawn_as(programs[i], argv, 1, NULL, "/", 0, &user, &p);
        KCHECK_EQ(err, 0);
        if (err != 0)
            continue;
        int code = -1;
        if (process_wait(p, &code, false, timer_deadline_ms(60000)) != 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -1;
        }
        process_release(p);
        KCHECK_EQ(code, 0);
    }
}
