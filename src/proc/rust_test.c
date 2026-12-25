/*
 * rust_test.c - Rust programs run on Kovalen (docs/RUST.md, Rust step 1).
 *
 * Rust's stock x86_64-unknown-linux-musl standard library, linked on the
 * PC against Kovalen's musl (tools/kovalen-rustc, tools/kovalen-cargo):
 * the kernel knows nothing of Rust or Linux - such a program is a musl
 * program, marked as Kovalen's by musl's crt1.o, and every system call
 * its standard library makes goes through musl's translation layer. The
 * checks run inside the programs (user/rust/): rusthello (the start, the
 * console, the exit code) and rusttests, one part of std per run - threads,
 * locks, thread-locals, files, time, arguments and environment, memory,
 * processes, sockets, the random keys of a HashMap, exit codes, a panic
 * with panic=abort, a thread's stack overflowing. Each run's output goes
 * to a file the test reads: "rusttests NAME: PASS (N checks)" and exit 0,
 * or FAIL lines (printed here when a run fails).
 *
 * The programs are on the test images only (GNUmakefile RUST_PROGRAMS).
 */
#include "test/ktest.h"
#include "proc/musl_test.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "mm/user_memory.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "abi/signal.h"

#define OUT      "/tmp/rust-test.out"
#define OUT_MAX  (64u << 10)           /* more is a failure in itself */
/* musl's abort() raises signal 6 (SIGABRT in <signal.h>; Kovalen's
 * numbers are the same, abi/signal.h gives 6 no name of its own). */
#define MUSL_SIGABRT 6

/* What a run said and how it ended. */
struct rust_run {
    int    code;                    /* exit code, EXIT_SIGNALED(n), < 0 not run */
    char  *text;                    /* its output, NUL-terminated (kfree) */
    size_t size;
};

/* Start argv as a user, its standard output and error in OUT. */
static int start_rust(const char *const *argv, size_t argc, struct process **out)
{
    struct vfs_file *log = NULL;
    int err = vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
    if (err < 0)
        return err;
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct cred user = CRED_USER;
    err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &user, &std, out);
    vfs_close(log);
    return err;
}

/* Wait for a started run for at most `seconds` (one that takes longer is
 * killed: code -ETIMEDOUT) and read what it said. */
static struct rust_run finish_rust(struct process *p, uint32_t seconds)
{
    struct rust_run r = { .code = -EIO };
    int code = 0;
    if (process_wait(p, &code, false, timer_deadline_ms((uint64_t)seconds * 1000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -ETIMEDOUT;
    }
    process_release(p);
    r.code = code;
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(OUT, OUT_MAX, &data, &size) == 0) {
        r.text = kmalloc(size + 1);
        if (r.text != NULL) {
            memcpy(r.text, data, size);
            r.text[size] = '\0';
            r.size = size;
        }
        kfree(data);
    }
    vfs_unlink(OUT);
    return r;
}

/* Run argv as a user, its standard output and error in OUT, for at most
 * `seconds`; a run that takes longer is killed (code -ETIMEDOUT). */
static struct rust_run run_rust(const char *const *argv, size_t argc, uint32_t seconds)
{
    struct process *p = NULL;
    int err = start_rust(argv, argc, &p);
    if (err < 0) {
        struct rust_run r = { .code = err };
        return r;
    }
    return finish_rust(p, seconds);
}

static bool said(const struct rust_run *r, const char *words)
{
    return r->text != NULL && strstr(r->text, words) != NULL;
}

/* Print what a run said (a failure's evidence), in pieces the log keeps. */
static void show(const char *what, const struct rust_run *r)
{
    kprintf("%s (exit %d) said:\n", what, r->code);
    if (r->text == NULL) {
        kprintf("  (no output)\n");
        return;
    }
    for (size_t at = 0; at < r->size; at += 512)
        kprintf("%.512s", r->text + at);
    kprintf("\n");
}

/* What a passing run reported besides its checks ("rusttests threads:
 * 80 threads of the default 2 MiB stack ...", the wall clock, ...): its
 * "rusttests " lines but the verdict, for the log. */
static void show_notes(const struct rust_run *r, const char *verdict)
{
    if (r->text == NULL)
        return;
    const char *line = r->text;
    while (*line != '\0') {
        const char *end = strchr(line, '\n');
        size_t length = end != NULL ? (size_t)(end - line) : strlen(line);
        if (length > 10 && memcmp(line, "rusttests ", 10) == 0 &&
            (length < strlen(verdict) || memcmp(line, verdict, strlen(verdict)) != 0))
            kprintf("    %.*s\n", (int)(length > 200 ? 200 : length), line);
        line += length + (end != NULL);
    }
}

/* `rusttests PART [args]`: exit 0 and "rusttests PART: PASS". */
static void run_part(struct ktest_context *ktest_ctx, const char *const *argv, size_t argc,
                     uint32_t seconds)
{
    struct rust_run r = run_rust(argv, argc, seconds);
    char passed[64];
    ksnprintf(passed, sizeof passed, "rusttests %s: PASS (", argv[1]);
    if (r.code != 0 || !said(&r, passed) || said(&r, "FAIL"))
        show(argv[1], &r);
    else
        show_notes(&r, passed);
    KCHECK_EQ(r.code, 0);
    KCHECK(said(&r, passed));
    KCHECK(!said(&r, "FAIL"));
    kfree(r.text);
}

KTEST(a_rust_program_runs_on_kovalens_musl)
{
    /* On the console first (its standard output is the terminal's). */
    const char *quiet[] = { "rusthello", "quiet" };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_with(quiet[0], quiet, 2, NULL, "/", 0, &user, NULL, &p), 0);
    if (p != NULL) {
        int code = -99999;
        if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
        }
        process_release(p);
        KCHECK_EQ(code, 0);
    }
    /* Then into a file: its greeting first, its arguments, its verdict. */
    const char *argv[] = { "rusthello", "file" };
    struct rust_run r = run_rust(argv, 2, 30);
    if (r.code != 0 || !said(&r, "rusthello: all checks passed\n"))
        show("rusthello", &r);
    KCHECK_EQ(r.code, 0);
    KCHECK(r.text != NULL && strstr(r.text, "Hello from Rust on Kovalen!\n") == r.text);
    KCHECK(said(&r, "rusthello: 2 argument(s), the first Some(\"rusthello\")\n"));
    KCHECK(said(&r, "rusthello: all checks passed\n"));
    kfree(r.text);
}

/* With 2,000 default-stack threads (250 at once) in it: every page its
 * stacks were promised on touch (K586) comes back when it ends. */
KTEST(rust_threads_spawn_and_join_under_stress)
{
    struct user_memory_stats s0, s1;
    user_memory_get_stats(&s0);
    const char *argv[] = { "rusttests", "threads" };
    run_part(ktest_ctx, argv, 2, 240);
    uint64_t deadline = timer_deadline_ms(5000);
    do {
        thread_sleep_ms(10);
        user_memory_get_stats(&s1);
    } while (s1.committed != s0.committed && timer_ticks() < deadline);
    KCHECK_EQ(s1.committed, s0.committed);
}

KTEST(rust_mutexes_condvars_rwlocks_and_channels_work)
{
    const char *argv[] = { "rusttests", "sync" };
    run_part(ktest_ctx, argv, 2, 120);
}

KTEST(rust_thread_locals_are_per_thread_and_dropped_at_exit)
{
    const char *argv[] = { "rusttests", "tls" };
    run_part(ktest_ctx, argv, 2, 60);
}

KTEST(rust_files_and_folders_work)
{
    const char *argv[] = { "rusttests", "files" };
    run_part(ktest_ctx, argv, 2, 120);
}

KTEST(rust_time_is_monotonic_and_sleeps_hold)
{
    const char *argv[] = { "rusttests", "time" };
    run_part(ktest_ctx, argv, 2, 60);
}

KTEST(rust_arguments_and_environment_arrive)
{
    const char *argv[] = { "rusttests", "env", "alpha", "two words", "\xc3\xbcn\xc3\xaf" };
    run_part(ktest_ctx, argv, 5, 30);
}

/* K587: what std reads of the program itself. current_exe names the
 * program's file (/proc/self/exe, answered by Kovalen's musl from
 * AT_EXECFN), a backtrace names its functions, and thread names set the
 * pthread and prctl ways reach the kernel: read here, in the kernel's
 * own list, while the program waits for us. */
#define SELF_READY "/tmp/rusttests-self.ready"
#define SELF_GO    "/tmp/rusttests-self.go"

static bool has_thread_named(char (*names)[THREAD_NAME_MAX], size_t n, const char *name)
{
    for (size_t i = 0; i < n; i++)
        if (strcmp(names[i], name) == 0)
            return true;
    return false;
}

KTEST(rust_finds_its_own_file_and_names_its_threads)
{
    vfs_unlink(SELF_READY);
    vfs_unlink(SELF_GO);
    const char *argv[] = { "rusttests", "self" };
    struct process *p = NULL;
    KCHECK_EQ(start_rust(argv, 2, &p), 0);
    if (p == NULL)
        return;
    struct file_info info;
    for (int i = 0; i < 3000 && vfs_stat(SELF_READY, &info) != 0 &&
                    __atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == PROCESS_ALIVE; i++)
        thread_sleep_ms(10);
    static char names[16][THREAD_NAME_MAX];
    size_t n = process_thread_names(p, names, 16);
    bool worker = has_thread_named(names, n, "rt-renamed");
    bool main_thread = has_thread_named(names, n, "rt-main-thread-");
    if (!worker || !main_thread) {
        kprintf("rusttests self: %zu thread(s):", n);
        for (size_t i = 0; i < n; i++)
            kprintf(" \"%s\"", names[i]);
        kprintf("\n");
    }
    KCHECK(worker);
    KCHECK(main_thread);
    struct vfs_file *go = NULL;
    KCHECK_EQ(vfs_open(SELF_GO, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &go), 0);
    if (go != NULL)
        vfs_close(go);
    struct rust_run r = finish_rust(p, 60);
    char passed[] = "rusttests self: PASS (";
    if (r.code != 0 || !said(&r, passed) || said(&r, "FAIL"))
        show("self", &r);
    else
        show_notes(&r, passed);
    KCHECK_EQ(r.code, 0);
    KCHECK(said(&r, passed));
    KCHECK(said(&r, "rusttests self: current_exe is \"/bin/rusttests\""));
    kfree(r.text);
    vfs_unlink(SELF_READY);
    vfs_unlink(SELF_GO);
}

KTEST(rust_allocations_big_small_and_aligned_work)
{
    const char *argv[] = { "rusttests", "alloc" };
    run_part(ktest_ctx, argv, 2, 120);
}

KTEST(rust_command_spawns_waits_pipes_and_kills)
{
    const char *argv[] = { "rusttests", "process" };
    run_part(ktest_ctx, argv, 2, 120);
}

KTEST(rust_tcp_and_udp_work_over_loopback)
{
    const char *argv[] = { "rusttests", "net" };
    run_part(ktest_ctx, argv, 2, 120);
}

/* K584: a HashMap's keys come from getrandom(GRND_INSECURE); on a
 * generator not yet seeded it waits (as the musl test checks for C)
 * instead of panicking. Then once more with a ready one. */
/* The 16 hex digits after "hashes to " in r's output, or 0. */
static uint64_t fixed_hash(const struct rust_run *r)
{
    const char *at = r->text != NULL ? strstr(r->text, "hashes to ") : NULL;
    if (at == NULL)
        return 0;
    at += 10;
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) {
        char ch = at[i];
        int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
        if (d < 0)
            return 0;
        v = v << 4 | (uint64_t)d;
    }
    return v;
}

/* A HashMap's keys wait for the generator (K584) and are really random:
 * a fixed value hashes differently in two runs (one run's RandomStates
 * differ only by a counter, so that is no proof). */
KTEST(rust_hashmap_waits_for_an_unseeded_generator)
{
    const char *argv[] = { "rusttests", "random" };
    ktest_run_waiting_for_randomness(ktest_ctx, argv, 2);
    run_part(ktest_ctx, argv, 2, 30);
    struct rust_run a = run_rust(argv, 2, 30), b = run_rust(argv, 2, 30);
    uint64_t ha = fixed_hash(&a), hb = fixed_hash(&b);
    if (ha == 0 || hb == 0 || ha == hb) {
        show("random", &a);
        show("random", &b);
    }
    KCHECK(ha != 0 && hb != 0);
    KCHECK(ha != hb);
    kfree(a.text);
    kfree(b.text);
}

KTEST(rust_exit_codes_reach_the_parent)
{
    static const struct {
        const char *how, *arg;
        int code;
        const char *words;
    } cases[] = {
        { "exit", "0", 0, "rusttests exit: exiting with 0\n" },
        { "exit", "3", 3, "rusttests exit: exiting with 3\n" },
        { "exit", "255", 255, "rusttests exit: exiting with 255\n" },
        { "exitcode", "42", 42, "rusttests exitcode: main returns 42\n" },
        { "mainerr", NULL, 1, "Error: \"a deliberate error from main\"\n" },
        { "no-such-part", NULL, 1, "Error: \"usage: rusttests" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char *argv[] = { "rusttests", cases[i].how, cases[i].arg };
        struct rust_run r = run_rust(argv, cases[i].arg ? 3 : 2, 30);
        if (r.code != cases[i].code || !said(&r, cases[i].words))
            show(cases[i].how, &r);
        KCHECK_EQ(r.code, cases[i].code);
        KCHECK(said(&r, cases[i].words));
        kfree(r.text);
    }
}

/* panic=abort: std prints where and why, then abort() - SIGABRT, from
 * main or from any thread; the program ends at once. */
KTEST(a_rust_panic_aborts_with_its_message)
{
    const char *main_argv[] = { "rusttests", "panic" };
    struct rust_run r = run_rust(main_argv, 2, 30);
    if (r.code != EXIT_SIGNALED(MUSL_SIGABRT) || !said(&r, "a deliberate panic"))
        show("panic", &r);
    KCHECK_EQ(r.code, EXIT_SIGNALED(MUSL_SIGABRT));
    KCHECK(said(&r, "thread 'main'"));
    KCHECK(said(&r, "panicked at"));
    KCHECK(said(&r, "rusttests: a deliberate panic\n"));
    kfree(r.text);

    const char *thread_argv[] = { "rusttests", "panic-thread" };
    r = run_rust(thread_argv, 2, 30);
    if (r.code != EXIT_SIGNALED(MUSL_SIGABRT) || !said(&r, "in a thread"))
        show("panic-thread", &r);
    KCHECK_EQ(r.code, EXIT_SIGNALED(MUSL_SIGABRT));
    KCHECK(said(&r, "thread 'doomed'"));
    KCHECK(said(&r, "rusttests: a deliberate panic in a thread\n"));
    KCHECK(!said(&r, "went on"));
    kfree(r.text);
}

/* A thread's stack overflows into its guard page: std's SIGSEGV handler,
 * on its own signal stack (sigaltstack), sees the fault address in the
 * guard musl put below the stack, says so and aborts. */
KTEST(a_rust_threads_stack_overflow_is_reported)
{
    const char *argv[] = { "rusttests", "overflow" };
    struct rust_run r = run_rust(argv, 2, 60);
    if (r.code != EXIT_SIGNALED(MUSL_SIGABRT) || !said(&r, "has overflowed its stack"))
        show("overflow", &r);
    KCHECK_EQ(r.code, EXIT_SIGNALED(MUSL_SIGABRT));
    KCHECK(said(&r, "thread 'deep'"));
    KCHECK(said(&r, "has overflowed its stack\n"));
    KCHECK(!said(&r, "went on"));
    kfree(r.text);
    /* And another Rust program runs fine afterwards. */
    const char *hello[] = { "rusthello", "quiet" };
    r = run_rust(hello, 2, 30);
    KCHECK_EQ(r.code, 0);
    kfree(r.text);
}
