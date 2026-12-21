/*
 * calendar_app_test.c - runs the Calendar app's own tests:
 * `calendar --selftest`.
 *
 * The calendar library (user/lib/calendar.c) does the date maths, reads
 * and writes the events file and works out repeats and reminders for both
 * the Calendar app and the desktop's calendar pop-up. The app checks all
 * of it when started with --selftest - known dates, leap years, ISO week
 * numbers, damaged and huge event files, the store on a real file in
 * /tmp (locks, interrupted saves), reminders across midnight - and
 * reports through its exit code: 0 = every check passed, else the number
 * of failed checks (each one is printed).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"
#include "fs/vfs.h"

/* Start a program (from the kernel) and wait for its exit code. Returns
 * the exit code, or the spawn error (which are all > -100). */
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

KTEST(the_calendar_app_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("calendar", &image, &size));
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("calendar", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("calendar", "--selftest"), 0);
}

KTEST(the_calendar_app_refuses_bad_arguments)
{
    /* Usage error (exit code 2), and no window is opened for it. */
    KCHECK_EQ(RUN("calendar", "--no-such-option"), 2);
    KCHECK_EQ(RUN("calendar", "2026-02-30"), 2);
    KCHECK_EQ(RUN("calendar", "2026-12-04", "extra"), 2);
}
