/*
 * ktest.c - the test runner.
 */
#include <stdarg.h>
#include <stdbool.h>
#include "test/ktest.h"
#include "proc/cred.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "sched/preempt.h"
#include "lib/panic.h"
#include "fs/storage.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "arch/x86_64/io.h"

/* The list of test pointers, collected by the linker (see linker.ld). */
extern const struct ktest *const __kernel_tests_start[];
extern const struct ktest *const __kernel_tests_end[];

/*
 * QEMU's "isa-debug-exit" device (enabled by tests/run-tests.sh) listens on
 * this port. Writing value V makes QEMU exit with status (V << 1) | 1.
 * On VMware or real hardware nothing is there and the write is ignored.
 */
#define QEMU_EXIT_PORT    0xF4
#define QEMU_EXIT_SUCCESS 0x10      /* QEMU exit status 33 */
#define QEMU_EXIT_FAILURE 0x11      /* QEMU exit status 35 */

static volatile bool tests_running;

void ktest_fail(struct ktest_context *ctx, const char *file, int line,
                const char *format, ...)
{
    ctx->failed = true;

    char message[256];
    va_list args;
    va_start(args, format);
    kvsnprintf(message, sizeof message, format, args);
    va_end(args);

    screen_set_color(COLOR_RED);
    kprintf("\n    CHECK FAILED at %s:%d\n      %s\n", file, line, message);
    screen_set_color(COLOR_GRAY);
}

/*
 * A failed KCHECK returns from the test at once - possibly in the middle
 * of a stretch with interrupts off, or with the other CPUs paused. Left
 * like that, every following test would fail for no reason of its own
 * (or the machine would hang). So after each test, put things back and
 * count it as this test's failure.
 */
static void check_left_clean(struct ktest_context *ctx)
{
    if (smp_others_paused()) {
        smp_resume_others();
        ktest_fail(ctx, __FILE__, __LINE__, "the test left the other CPUs paused");
    }
    if (this_cpu_preempt_count() != 0)
        panic("test left %u spinlock(s) held (preempt_count): later tests can't run",
              this_cpu_preempt_count());
    if (!interrupts_enabled()) {
        interrupts_enable();
        ktest_fail(ctx, __FILE__, __LINE__, "the test left interrupts disabled");
    }
    /* Tests run as root; one that acts as `user` (perm_test.c) and stops
     * half-way must not make every later test a test of `user`. */
    struct cred now = cred_current();
    if (!cred_is_root(&now)) {
        cred_set_current(CRED_ROOT);
        ktest_fail(ctx, __FILE__, __LINE__, "the test left the thread acting as uid %u",
                   now.uid);
    }
}

bool ktest_run_all(void)
{
    /* The linker symbols are separate objects to C: compute the count from
     * their addresses as integers, not by subtracting the pointers. */
    size_t total = (size_t)((uintptr_t)__kernel_tests_end - (uintptr_t)__kernel_tests_start) /
                   sizeof(__kernel_tests_start[0]);
    size_t passed = 0;

    tests_running = true;
    kprintf("Running %zu kernel tests...\n", total);

    for (size_t i = 0; i < total; i++) {
        const struct ktest *test = __kernel_tests_start[i];
        struct ktest_context ctx = { .failed = false };

        kprintf("  [%2zu/%zu] %-45s ", i + 1, total, test->name);
        uint64_t start = timer_ticks();
        test->function(&ctx);
        uint64_t elapsed_ms = timer_ticks_to_ms(timer_ticks() - start);
        check_left_clean(&ctx);

        if (ctx.failed) {
            screen_set_color(COLOR_RED);
            kprintf("    FAIL (%s)\n", test->file);
        } else {
            screen_set_color(COLOR_GREEN);
            kprintf("ok");
            screen_set_color(COLOR_GRAY);
            kprintf(" (%lu ms)\n", elapsed_ms);
            passed++;
        }
        screen_set_color(COLOR_GRAY);
    }

    /* Shut the disks down properly, like `shutdown` does: the host checks
     * the volumes afterwards. A volume still in use here means a test
     * leaked an open file - that is a failure too. */
    int busy = storage_shutdown();
    if (busy > 0) {
        screen_set_color(COLOR_RED);
        kprintf("\n%d volume(s) could not be unmounted: a test left files open\n", busy);
        total++;
    }

    /* After everything ran (programs, files, crashes, out-of-memory
     * tests), the allocators' own data must still be consistent: a damaged
     * bitmap or free list that no single test noticed fails the run. */
    char problem[192];
    if (!pmm_check_consistency(problem, sizeof problem)) {
        screen_set_color(COLOR_RED);
        kprintf("\nPage allocator inconsistent after the tests: %s\n", problem);
        total++;
    } else if (!kheap_check_consistency(problem, sizeof problem)) {
        screen_set_color(COLOR_RED);
        kprintf("\nKernel heap inconsistent after the tests: %s\n", problem);
        total++;
    } else {
        kprintf("\nPage allocator and kernel heap: consistent after all tests\n");
    }

    bool all_passed = passed == total;
    screen_set_color(all_passed ? COLOR_GREEN : COLOR_RED);
    kprintf("\n%zu of %zu tests passed. %s\n", passed, total,
            all_passed ? "ALL TESTS PASSED" : "SOME TESTS FAILED");
    screen_set_color(COLOR_GRAY);

    tests_running = false;
    outb(QEMU_EXIT_PORT, all_passed ? QEMU_EXIT_SUCCESS : QEMU_EXIT_FAILURE);
    return all_passed;
}

void ktest_report_panic(void)
{
    if (tests_running)
        outb(QEMU_EXIT_PORT, QEMU_EXIT_FAILURE);
}
