/*
 * ktest.h - a small unit-test framework that runs INSIDE the kernel.
 *
 * WHY TEST INSIDE THE KERNEL?
 * Kernel code talks to real (virtual) hardware: page tables, interrupts,
 * memory maps. You can't test that properly as a normal Windows/Linux
 * program. So the test ISO boots the real kernel in QEMU with "selftest" on
 * the command line, and kmain() runs every test instead of the shell.
 *
 * WRITING A TEST (put it in a file next to the code it tests, *_test.c):
 *
 *     #include "test/ktest.h"
 *
 *     KTEST(strlen_counts_characters)
 *     {
 *         KCHECK_EQ(strlen("abc"), 3);
 *         KCHECK(strlen("") == 0);
 *     }
 *
 * That's all: the test registers itself (see KTEST below). If a check
 * fails, the test prints the file, line and values, and STOPS (returns);
 * the runner then continues with the next test.
 */
#ifndef TEST_KTEST_H
#define TEST_KTEST_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct ktest_context {
    bool failed;
    bool skipped;                       /* KSKIP: it could not run here      */
    char skip_reason[96];
};

struct ktest {
    const char *name;
    const char *file;
    void      (*function)(struct ktest_context *ctx);
};

/*
 * KTEST(name) declares a test function and, in the special linker section
 * ".kernel_tests", a pointer to a description of it. The linker places all
 * those pointers next to each other (see linker.ld), so the runner can walk
 * from __kernel_tests_start to __kernel_tests_end and find every test.
 */
#define KTEST(test_name)                                                     \
    static void test_name(struct ktest_context *ktest_ctx);                  \
    static const struct ktest test_name##_descriptor = {                     \
        .name = #test_name, .file = __FILE__, .function = test_name,         \
    };                                                                       \
    __attribute__((used, section(".kernel_tests")))                          \
    static const struct ktest *const test_name##_pointer =                   \
        &test_name##_descriptor;                                             \
    static void test_name(__attribute__((unused)) struct ktest_context *ktest_ctx)

/* Report a failure (used by the KCHECK macros). */
void ktest_fail(struct ktest_context *ctx, const char *file, int line,
                const char *format, ...) __attribute__((format(printf, 4, 5)));

/* Check that a condition is true. */
#define KCHECK(condition)                                                    \
    do {                                                                     \
        if (!(condition)) {                                                  \
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s", #condition);     \
            return;                                                          \
        }                                                                    \
    } while (0)

/* Check that two integers are equal, printing both values if not. */
#define KCHECK_EQ(actual, expected)                                          \
    do {                                                                     \
        uint64_t ktest_a = (uint64_t)(actual);                               \
        uint64_t ktest_e = (uint64_t)(expected);                             \
        if (ktest_a != ktest_e) {                                            \
            ktest_fail(ktest_ctx, __FILE__, __LINE__,                        \
                       "%s == %s\n      got 0x%lx (%ld), expected 0x%lx (%ld)", \
                       #actual, #expected, ktest_a, (int64_t)ktest_a,        \
                       ktest_e, (int64_t)ktest_e);                           \
            return;                                                          \
        }                                                                    \
    } while (0)

/* Check that two strings are equal. A NULL on either side is a failed
 * check, printed as (null) - never a kernel crash that ends the run
 * (audit 13). */
#define KCHECK_STR_EQ(actual, expected)                                      \
    do {                                                                     \
        const char *ktest_a = (actual);                                      \
        const char *ktest_e = (expected);                                    \
        if (!ktest_strings_equal(ktest_a, ktest_e)) {                        \
            ktest_fail(ktest_ctx, __FILE__, __LINE__,                        \
                       "%s == %s\n      got \"%s\", expected \"%s\"",        \
                       #actual, #expected, ktest_a ? ktest_a : "(null)",     \
                       ktest_e ? ktest_e : "(null)");                        \
            return;                                                          \
        }                                                                    \
    } while (0)
/* Both non-NULL and equal (KCHECK_STR_EQ). */
bool ktest_strings_equal(const char *a, const char *b);

/*
 * KSKIP("why", ...): the test can't run on this machine (no screen, no
 * network card, a package its repository did not give) - it stops, and
 * the runner prints "SKIP (why)" and lists it in the summary instead of
 * counting it as a pass in silence (audit 13). A skip doesn't fail the
 * run, unless the boot option ktest.no_skip=1 says every test must run
 * (KTEST_CMDLINE=ktest.no_skip=1). A test that failed before it skipped
 * stays failed.
 */
void ktest_skip(struct ktest_context *ctx, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
#define KSKIP(...)                                                           \
    do {                                                                     \
        ktest_skip(ktest_ctx, __VA_ARGS__);                                  \
        return;                                                              \
    } while (0)

/*
 * CLEAN-UP THAT A FAILED CHECK CAN'T SKIP (K1141). A failed KCHECK
 * returns from the test at once, before its own tear-down (K937). What
 * must not outlive the test - a pretend controller's thread working on
 * the test's memory, a device registered from it - is handed to the
 * runner instead: ktest_at_end(fn, arg) has fn(arg) run right after the
 * test function returns, pass or fail, the last registered first. A
 * test (or helper) that tears down itself first takes it back with
 * ktest_at_end_cancel. arg must outlive the test function (static or
 * heap memory, never the test's own stack frame: that is gone when fn
 * runs). At most KTEST_AT_END_MAX at once; false when full (the caller
 * then cleans up itself). Outside a test both say false and do nothing.
 */
/* The test account "ktuser" (uid 1000), made at the start of a test run
 * (kernel.c): its password, which meets the rule for new passwords
 * (K1435: at least 8 characters, not a most common one). User-space test
 * programs (runastest) spell it out. */
#define KTUSER_PASSWORD "ktuser password"

#define KTEST_AT_END_MAX 8
bool ktest_at_end(void (*fn)(void *arg), void *arg);
void ktest_at_end_cancel(void (*fn)(void *arg), void *arg);
/* Tests of that: body(ctx) run as a test of its own inside the running
 * one - what it hands to ktest_at_end runs when it returns. True if it
 * failed (its CHECK FAILED lines are printed as for any test). */
bool ktest_run_inner(void (*body)(struct ktest_context *ctx));
/* The same, the inner test's whole context into *out (failed, skipped
 * and why). */
void ktest_run_inner_into(void (*body)(struct ktest_context *ctx), struct ktest_context *out);

/*
 * Run every registered test, print a summary, then (in QEMU) exit with the
 * result. Returns true if all passed (when not running under QEMU).
 */
bool ktest_run_all(void);

/* Shared with the benchmark runner (kbench.c). The value of `key=VALUE`
 * on the command line into out[size] (false if absent, empty or too
 * long); whether `name` contains one of the comma-separated words of
 * `only` ("" matches every name); and the exit through QEMU's
 * isa-debug-exit device (nothing on real hardware). */
bool ktest_option_value(const char *cmdline, const char *key, char *out, size_t size);
/* The same, saying which: absent, found, empty (`key=`) or too long for
 * out[size] (out stays ""). */
enum ktest_option_result {
    KTEST_OPTION_ABSENT, KTEST_OPTION_FOUND, KTEST_OPTION_EMPTY, KTEST_OPTION_TOO_LONG,
};
enum ktest_option_result ktest_option(const char *cmdline, const char *key, char *out,
                                      size_t size);
bool ktest_name_matches(const char *name, const char *only);
void ktest_exit_qemu(bool success);
/* A panic from now on (until false) ends QEMU with a failure. */
void ktest_mark_running(bool running);
/* Are the kernel tests or benchmarks running now (between
 * ktest_mark_running(true) and false, or inside ktest_run_all)? For the
 * few things only tests may do: dma.c's pretend hardware (no device). */
bool ktest_is_running(void);

/* Called by panic(): if tests are running, report failure to QEMU. */
void ktest_report_panic(void);

/*
 * WHICH TESTS RUN (the boot options at ktest_run_all in ktest.c). A test
 * is picked when its name contains a word of `only` ("" = every name),
 * its file starts with one of `dirs` ("" = every file) and its name
 * contains no word of `left_out`; `until` ends the run after the first
 * picked test whose name contains it. Tests named ktest_selfcheck_...
 * check the runner itself (one hangs on purpose) and are picked only
 * with `selfcheck` (ktest.selfcheck=1). ktest_count_selected says how
 * many of tests[n] one round runs, and how many ktest.not left out.
 */
struct ktest_selection {
    char only[160], dirs[160], left_out[64], until[64];
    bool selfcheck;
};
bool   ktest_selected(const struct ktest *test, const struct ktest_selection *sel);
size_t ktest_count_selected(const struct ktest *const *tests, size_t n,
                            const struct ktest_selection *sel, size_t *excluded);
#define KTEST_SELFCHECK_PREFIX "ktest_selfcheck_"

/* A whole number boot option, strictly: digits only, min..max. False for
 * anything else (the caller stops the run rather than use a default). */
bool ktest_parse_number(const char *text, uint64_t min, uint64_t max, uint64_t *out);

/*
 * THE WATCHDOG (audit 13). One test (or benchmark suite) that never ends
 * used to stop the whole run until the host's guard (2100 s) said only
 * "hang". ktest_watch_start starts a thread that looks four times a
 * second: when the piece named by ktest_watch_begin runs longer than its
 * budget, it prints which one, the runner's state and stack, and every
 * blocked thread with what it waits for - then ends the run as failed
 * (QEMU exits). A hung test can't be stopped safely from outside (it may
 * hold locks), so the run doesn't go on past it. budget_ms 0: not
 * watched. ktest_watch_stop ends the thread (true if it never fired).
 */
#define KTEST_TIMEOUT_DEFAULT_S 600     /* the slowest test: about 110 s  */
bool ktest_watch_start(void);
void ktest_watch_begin(const char *kind, const char *name, const char *file,
                       uint64_t budget_ms);
void ktest_watch_end(void);
void ktest_watch_stop(void);

/*
 * What a test or benchmark must not leave behind, checked and put back
 * after each one (ktest.c): the other CPUs paused, interrupts off, the
 * thread acting as another account, a fault-injection switch or test hook
 * still armed (ktest_knobs.c), programs it started still running (killed
 * after a grace period), the security store or the place for apps moved
 * onto a test's own file system under /tmp (put back as they were, K1311:
 * the next test removes that folder). Spinlocks still held can't be put
 * back: a panic.
 * ktest_leftovers_before records what runs before; ktest_leftovers_check
 * puts things back and writes what it found into what[size] (one line
 * per kind); the count of kinds found is returned (0: clean).
 */
struct filesystem;
struct ktest_leftovers {
    int64_t  max_pid;                   /* the newest program before it    */
    uint64_t max_thread_id;             /* the newest kernel thread        */
    struct filesystem *store_fs;        /* the security store before it    */
    char     store_mount[256];          /* FILE_PATH_MAX                   */
    char     store_folder[256];
    struct filesystem *apps_fs;         /* the place for apps before it    */
    char     apps_dir[256];
};
void   ktest_leftovers_before(struct ktest_leftovers *before);
size_t ktest_leftovers_check(const struct ktest_leftovers *before, char *what, size_t size,
                             char *note, size_t note_size);
/* note[note_size] gets what is only worth a line, not a failure: kernel
 * threads the test started that still run (some start for good on first
 * use, so they can't fail a test; the line helps when one is stuck). */

/* Every fault-injection switch and test hook the registry knows
 * (ktest_knobs.c) switched off; the names of those that were on go into
 * names[size] (comma-separated); returns how many were on. */
size_t ktest_knobs_disarm(char *names, size_t size);

/* Wait until the disks stop changing (no new one for 300 ms, at most
 * 3 s), as the runner does before the first test; takes no lasting
 * reference on any disk (audit 13). */
void ktest_wait_for_disks(void);

#endif
