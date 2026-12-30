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

/* Check that two strings are equal. */
#define KCHECK_STR_EQ(actual, expected)                                      \
    do {                                                                     \
        const char *ktest_a = (actual);                                      \
        const char *ktest_e = (expected);                                    \
        if (strcmp(ktest_a, ktest_e) != 0) {                                 \
            ktest_fail(ktest_ctx, __FILE__, __LINE__,                        \
                       "%s == %s\n      got \"%s\", expected \"%s\"",        \
                       #actual, #expected, ktest_a, ktest_e);                \
            return;                                                          \
        }                                                                    \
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
#define KTEST_AT_END_MAX 8
bool ktest_at_end(void (*fn)(void *arg), void *arg);
void ktest_at_end_cancel(void (*fn)(void *arg), void *arg);
/* Tests of that: body(ctx) run as a test of its own inside the running
 * one - what it hands to ktest_at_end runs when it returns. True if it
 * failed (its CHECK FAILED lines are printed as for any test). */
bool ktest_run_inner(void (*body)(struct ktest_context *ctx));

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

#endif
