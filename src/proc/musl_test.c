/*
 * musl_test.c - programs built with Kovalen's musl (docs/MUSL.md) run.
 *
 * The checks themselves run inside the programs (user/musl/tests/): musl
 * is the C library of ported programs, and its translation layer turns
 * Linux system calls into Kovalen's in user space, so the place to see it
 * work is a real program. The kernel's part, checked here: such a program
 * - marked as Kovalen's by musl's crt1.o (abi/program.h) - loads, gets
 * the System V start (arguments and the auxiliary vector), and exits 0,
 * both on the console and with its standard output redirected to a file.
 *
 * Phase 2's programs check the rest of the translation layer the same way:
 * muslthreads (pthreads on THREAD_CREATE_EX and the futex calls, with a
 * stress round), muslsignals (handlers, masks, waits, timers) and
 * muslfiles (files and folders, pipes, poll and select, TCP and UDP over
 * loopback, posix_spawn with an environment, the console's size).
 * And libctest: musl's own test suite, libc-test (tools/fetch_libc_test.sh,
 * tools/build_libc_test.sh), each test in a process of its own, against
 * the list of failures Kovalen expects (user/musl/libc-test/).
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "proc/terminal.h"
#include "drivers/screen.h"
#include "abi/syscall.h"
#include "boot/boot_info.h"

#define OUT "/tmp/musl-test.out"

/* Run argv as `who` (standard output to OUT if to_file), for at most
 * `seconds`; its exit code. */
static int run_for(const char *const *argv, size_t argc, struct cred who,
                   bool to_file, uint32_t seconds)
{
    struct vfs_file *log = NULL;
    struct spawn_std std = { 0 };
    if (to_file) {
        int err = vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
        if (err < 0)
            return err;
        std.object[1] = &log->object;
        std.object[2] = &log->object;
        std.rights[1] = RIGHT_WRITE;
        std.rights[2] = RIGHT_WRITE;
    }
    struct process *p;
    int err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &who,
                                 to_file ? &std : NULL, &p);
    if (log != NULL)
        vfs_close(log);
    if (err < 0)
        return err;
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms((uint64_t)seconds * 1000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    return code;
}

static int run(const char *const *argv, size_t argc, struct cred who, bool to_file)
{
    return run_for(argv, argc, who, to_file, 60);
}

KTEST(a_program_built_with_musl_runs_on_the_console)
{
    const char *argv[] = { "muslhello" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run(argv, 1, user, false), 0);
}

KTEST(a_program_built_with_musl_writes_to_a_redirected_output)
{
    const char *argv[] = { "muslhello", "file" };
    struct cred user = CRED_USER;
    int code = run(argv, 2, user, true);
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(OUT, 1 << 16, &data, &size), 0);
    char text[512] = { 0 };
    if (data != NULL)
        memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
    if (code != 0)
        kprintf("muslhello said:\n%s\n", text);
    KCHECK_EQ(code, 0);
    KCHECK(strstr(text, "Hello from musl on Kovalen!\n") == text);
    KCHECK(strstr(text, "muslhello: all checks passed\n") != NULL);
    kfree(data);
    vfs_unlink(OUT);
}

/* Run a Phase 2 test program with its output in OUT; it must exit 0 and
 * say "<name>: all checks passed". */
static void run_checks(struct ktest_context *ktest_ctx, const char *name,
                       const char *const *argv, size_t argc)
{
    struct cred user = CRED_USER;
    int code = run(argv, argc, user, true);
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(OUT, 1 << 16, &data, &size), 0);
    char text[2048] = { 0 };
    if (data != NULL)
        memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
    char passed[64];
    ksnprintf(passed, sizeof passed, "%s: all checks passed\n", name);
    if (code != 0 || strstr(text, passed) == NULL)
        kprintf("%s (exit %d) said:\n%s\n", name, code, text);
    KCHECK_EQ(code, 0);
    KCHECK(strstr(text, passed) != NULL);
    kfree(data);
    vfs_unlink(OUT);
}

KTEST(musl_threads_mutexes_conditions_and_cancellation_work)
{
    const char *argv[] = { "muslthreads" };
    run_checks(ktest_ctx, "muslthreads", argv, 1);
}

KTEST(musl_signals_handlers_waits_and_timers_work)
{
    const char *argv[] = { "muslsignals" };
    run_checks(ktest_ctx, "muslsignals", argv, 1);
}

KTEST(musl_files_pipes_sockets_and_spawn_work)
{
    const char *argv[] = { "muslfiles" };
    run_checks(ktest_ctx, "muslfiles", argv, 1);
    /* Once more on the console: isatty, the console's size and modes. */
    struct cred user = CRED_USER;
    KCHECK_EQ(run(argv, 1, user, false), 0);
}

/* SYS_CONSOLE_INFO: a program on the screen's console gets the text
 * window's real size (TIOCGWINSZ), and the console always reads lines
 * with echo (TCGETS). */
KTEST(the_console_tells_its_size_and_modes)
{
    struct console_info info;
    memset(&info, 0xff, sizeof info);
    console_info_fill(&info);
    KCHECK(info.columns > 0 && info.rows > 0);
    KCHECK_EQ(info.modes, CONSOLE_LINE_MODE | CONSOLE_ECHO);
    KCHECK_EQ(info.flags & CONSOLE_INFO_WINDOW, 0u);
    if (screen_window_columns() > 0 && screen_window_rows() > 0) {
        KCHECK_EQ(info.columns, (uint32_t)screen_window_columns());
        KCHECK_EQ(info.rows, (uint32_t)screen_window_rows());
        KCHECK_EQ(info.flags & CONSOLE_INFO_SIZE_GUESSED, 0u);
    } else {
        KCHECK_EQ(info.columns, CONSOLE_DEFAULT_COLUMNS);
        KCHECK_EQ(info.rows, CONSOLE_DEFAULT_ROWS);
        KCHECK(info.flags & CONSOLE_INFO_SIZE_GUESSED);
    }
}

/* Find `needle` in text[0..size). */
static const char *find_in(const char *text, size_t size, const char *needle)
{
    size_t n = strlen(needle);
    for (size_t i = 0; i + n <= size; i++)
        if (memcmp(text + i, needle, n) == 0)
            return text + i;
    return NULL;
}

/* libc-test: every test that is not on the expected-failures list
 * passes, and every one on it still fails (else the list is stale). */
KTEST(musl_libc_test_has_no_unexpected_failures)
{
    const char *argv[] = { "libctest" };
    struct cred user = CRED_USER;
    int code = run_for(argv, 1, user, true, 400);
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(OUT, 1 << 20, &data, &size), 0);
    const char *text = data != NULL ? data : "";
    bool clean = code == 0 &&
                 find_in(text, size, "libctest: no unexpected failures\n") != NULL;
    if (!clean) {
        kprintf("libctest (exit %d) said:\n", code);
        char chunk[257];
        for (size_t at = 0; at < size; at += 256) {
            size_t n = size - at < 256 ? size - at : 256;
            memcpy(chunk, text + at, n);
            chunk[n] = 0;
            kprintf("%s", chunk);
        }
    } else {
        /* The summary line, for the log. */
        const char *line = find_in(text, size, "libctest: ");
        char summary[160] = { 0 };
        if (line != NULL) {
            size_t n = 0;
            while (n < sizeof summary - 1 && line + n < text + size && line[n] != '\n')
                n++;
            memcpy(summary, line, n);
            kprintf("%s\n", summary);
        }
    }
    KCHECK(clean);
    kfree(data);
    vfs_unlink(OUT);
}

/* Phase 3's calls (docs/MUSL.md section 5.6): eventfd, timerfd, signalfd,
 * epoll, memfd_create, /dev/null and /dev/zero, and shm_open between two
 * programs. */
KTEST(musl_eventfd_timerfd_signalfd_epoll_memfd_and_shm_work)
{
    const char *argv[] = { "muslevents" };
    run_checks(ktest_ctx, "muslevents", argv, 1);
}

/* A musl program that faults (a NULL pointer, its main or a thread's
 * stack overflowing, abort, a handler that returns) ends alone, with the
 * signal waitpid reports; its parent and the kernel go on. */
KTEST(a_musl_program_that_crashes_takes_down_only_itself)
{
    const char *argv[] = { "muslcrash" };
    run_checks(ktest_ctx, "muslcrash", argv, 1);
    /* And another program runs fine afterwards. */
    const char *hello[] = { "muslhello" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run(hello, 1, user, false), 0);
}

/* The C libraries compared (docs/MUSL.md section 8.2): muslbench and
 * libbench make the same measurements (user/musl/bench/libc_bench.h),
 * a tenth of them here; with "bench=full" on the kernel's command line
 * (make test-one KTEST=libc_benchmarks KTEST_CMDLINE=bench=full) all of
 * them - the numbers in docs/MUSL.md. The numbers go to the log; the
 * test only wants both to finish. */
static void run_bench(struct ktest_context *ktest_ctx, const char *name)
{
    bool full = boot_cmdline_has("bench=full");
    const char *argv[] = { name, "--quick" };
    struct cred user = CRED_USER;
    int code = run_for(argv, full ? 1 : 2, user, true, 300);
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(OUT, 1 << 16, &data, &size), 0);
    char text[4096] = { 0 };
    if (data != NULL)
        memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
    kprintf("%s", text);
    char done[64];
    ksnprintf(done, sizeof done, "%s: done\n", name);
    KCHECK_EQ(code, 0);
    KCHECK(strstr(text, done) != NULL);
    kfree(data);
    vfs_unlink(OUT);
}

KTEST(libc_benchmarks_run_with_musl_and_with_user_lib)
{
    run_bench(ktest_ctx, "muslbench");
    run_bench(ktest_ctx, "libbench");
}
