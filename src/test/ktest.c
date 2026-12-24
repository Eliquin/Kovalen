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
#include "boot/boot_info.h"
#include "lib/string.h"
#include "block/block.h"
#include "sched/thread.h"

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

/*
 * Boot options for chasing a rare failure: "ktest=WORD" runs only the
 * tests whose name contains WORD ("ktest=a,b": a or b), and
 * "ktest.repeat=N" (1-1000) runs them
 * N times over (make test-one KTEST=WORD REPEAT=N). Each pass counts.
 * "ktest.dirs=src/drivers/,src/net/" runs only the tests whose source
 * file starts with one of those (comma-separated) paths: `make test-iommu`
 * runs the tests of the code that reaches devices this way.
 * "ktest.not=WORD" (or "a,b") leaves out the tests whose name contains
 * WORD, even if ktest= names them, and the run says how many it left
 * out: the usual test images carry "ktest.not=csharp" because the C#
 * test programs are on an image of their own (`make test-csharp`,
 * docs/CSHARP.md section 6).
 */
bool ktest_option_value(const char *cmdline, const char *key, char *out, size_t size)
{
    size_t key_len = strlen(key);
    for (const char *p = cmdline; *p != '\0';) {
        while (*p == ' ')
            p++;
        const char *word = p;
        while (*p != '\0' && *p != ' ')
            p++;
        size_t len = (size_t)(p - word);
        if (len > key_len && strncmp(word, key, key_len) == 0 && word[key_len] == '=') {
            size_t n = len - key_len - 1;
            if (n == 0 || n >= size)
                return false;
            memcpy(out, word + key_len + 1, n);
            out[n] = '\0';
            return true;
        }
    }
    return false;
}

/*
 * USB sticks are found a little after boot, one after another, and each
 * one that arrives automounts every disk nobody has mounted yet - a test's
 * RAM disk too, in the middle of the test. So wait until the disks stop
 * changing (no new one for 300 ms; at most 3 s) before the first test.
 */
static void wait_for_disks(void)
{
    struct block_device *devices[64];
    size_t seen = block_get_all(devices, 64);
    uint64_t quiet = 0;
    for (uint64_t waited = 0; quiet < 300 && waited < 3000; waited += 20) {
        thread_sleep_ms(20);
        size_t now = block_get_all(devices, 64);
        quiet = now == seen ? quiet + 20 : 0;
        seen = now;
    }
}

/* Is `file` under one of the comma-separated paths in `dirs` ("" = all)? */
static bool in_dirs(const char *file, const char *dirs)
{
    if (dirs[0] == '\0')
        return true;
    for (const char *p = dirs; *p != '\0';) {
        const char *end = strchr(p, ',');
        size_t n = end != NULL ? (size_t)(end - p) : strlen(p);
        if (n > 0 && strncmp(file, p, n) == 0)
            return true;
        p += n + (end != NULL);
    }
    return false;
}

/* Does `name` contain one of the comma-separated words of `only`? ("":
 * every name does.) */
bool ktest_name_matches(const char *name, const char *only)
{
    if (only[0] == '\0')
        return true;
    for (const char *p = only; *p != '\0';) {
        const char *end = strchr(p, ',');
        size_t n = end != NULL ? (size_t)(end - p) : strlen(p);
        for (const char *h = name; n > 0 && *h != '\0'; h++)
            if (strncmp(h, p, n) == 0)
                return true;
        p += n + (end != NULL);
    }
    return false;
}

bool ktest_run_all(void)
{
    /* The linker symbols are separate objects to C: compute the count from
     * their addresses as integers, not by subtracting the pointers. */
    size_t total = (size_t)((uintptr_t)__kernel_tests_end - (uintptr_t)__kernel_tests_start) /
                   sizeof(__kernel_tests_start[0]);
    size_t passed = 0;
    size_t count = total;

    const char *cmdline = boot_info()->cmdline;
    char only[160] = "", dirs[160] = "", left_out[64] = "", repeat_text[8];
    unsigned repeat = 1;
    ktest_option_value(cmdline, "ktest", only, sizeof only);
    ktest_option_value(cmdline, "ktest.dirs", dirs, sizeof dirs);
    ktest_option_value(cmdline, "ktest.not", left_out, sizeof left_out);
    if (ktest_option_value(cmdline, "ktest.repeat", repeat_text, sizeof repeat_text)) {
        unsigned n = 0;
        for (const char *c = repeat_text; *c >= '0' && *c <= '9' && n < 100000; c++)
            n = n * 10 + (unsigned)(*c - '0');
        repeat = n < 1 ? 1 : n > 1000 ? 1000 : n;
    }
    size_t excluded = 0;
    if (only[0] != '\0' || dirs[0] != '\0' || left_out[0] != '\0') {
        count = 0;
        for (size_t i = 0; i < total; i++) {
            if (!ktest_name_matches(__kernel_tests_start[i]->name, only) ||
                !in_dirs(__kernel_tests_start[i]->file, dirs))
                continue;
            if (left_out[0] != '\0' && ktest_name_matches(__kernel_tests_start[i]->name, left_out))
                excluded++;
            else
                count++;
        }
    }
    total = count * repeat;

    wait_for_disks();
    tests_running = true;
    if (dirs[0] != '\0')
        kprintf("Running %zu kernel tests (those in %s)...\n", total, dirs);
    else if (only[0] != '\0' || repeat > 1)
        kprintf("Running %zu kernel tests (those with '%s' in their name, %u time%s)...\n",
                total, only[0] ? only : "", repeat, repeat == 1 ? "" : "s");
    else
        kprintf("Running %zu kernel tests...\n", total);
    if (excluded > 0)
        kprintf("  (%zu left out by ktest.not=%s: they run on an image of their own)\n",
                excluded, left_out);

    size_t all = (size_t)((uintptr_t)__kernel_tests_end - (uintptr_t)__kernel_tests_start) /
                 sizeof(__kernel_tests_start[0]);
    size_t run_number = 0;
    for (size_t round = 0; round < repeat; round++)
    for (size_t i = 0; i < all; i++) {
        const struct ktest *test = __kernel_tests_start[i];
        if (!ktest_name_matches(test->name, only) ||
            !in_dirs(test->file, dirs) ||
            (left_out[0] != '\0' && ktest_name_matches(test->name, left_out)))
            continue;
        struct ktest_context ctx = { .failed = false };

        kprintf("  [%2zu/%zu] %-45s ", ++run_number, total, test->name);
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
    ktest_exit_qemu(all_passed);
    return all_passed;
}

void ktest_mark_running(bool running)
{
    tests_running = running;
}

bool ktest_is_running(void)
{
    return tests_running;
}

void ktest_exit_qemu(bool success)
{
    outb(QEMU_EXIT_PORT, success ? QEMU_EXIT_SUCCESS : QEMU_EXIT_FAILURE);
}

void ktest_report_panic(void)
{
    if (tests_running)
        outb(QEMU_EXIT_PORT, QEMU_EXIT_FAILURE);
}
