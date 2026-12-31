/*
 * release_without_tests.c - what a RELEASE kernel has in place of the
 * test runner (audit 13, security finding 11).
 *
 * A release kernel is linked without its test code: the kernel tests
 * (*_test.c), the benchmarks (*_bench.c) and the harness in src/test (the
 * runner, the power-cut disk that writes around the write gates, the test
 * app installer) are left out (GNUmakefile, RELEASE_OBJECTS). The rest of
 * the kernel still calls a few of the runner's functions: whether tests
 * are running (never, here), the panic's report to QEMU (nothing to
 * report), and the runners themselves, which kernel.c never reaches on a
 * release kernel - it refuses `selftest` (boot_policy_built() ==
 * BOOT_POLICY_RELEASE). Should that ever change, they say so and run
 * nothing, rather than run tests that make an account with a known
 * password.
 *
 * Only the release build compiles this file with KOVALEN_RELEASE=1 (into
 * build/obj-release); in the development kernel it is empty, and the real
 * runner (src/test/ktest.c, kbench.c) provides these.
 */
#ifdef KOVALEN_RELEASE
#include "test/ktest.h"
#include "test/kbench.h"
#include "lib/klog.h"

bool ktest_is_running(void)
{
    return false;
}

void ktest_mark_running(bool running)
{
    (void)running;
}

void ktest_report_panic(void)
{
}

bool ktest_run_all(void)
{
    klog_fail("Tests: a release kernel holds no kernel tests");
    return false;
}

bool kbench_run_all(void)
{
    klog_fail("Benchmarks: a release kernel holds no benchmarks");
    return false;
}
#else
/* The development kernel: nothing here (ISO C wants a declaration). */
typedef int release_without_tests_is_empty;
#endif
