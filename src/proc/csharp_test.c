/*
 * csharp_test.c - C# programs run on Kovalen (docs/CSHARP.md, PLAN.md TK10).
 *
 * .NET NativeAOT compiles a C# program ahead of time on the PC for
 * linux-musl-x64, and tools/kovalen-dotnet links it against Kovalen's musl:
 * the kernel knows nothing of .NET or Linux - such a program is a musl
 * program, marked as Kovalen's by musl's crt1.o, and every system call its
 * runtime and class library make goes through musl's translation layer.
 * Nothing is compiled while it runs (no JIT, W^X holds). The checks run
 * inside the programs (user/csharp/): cshello (the start, the console, the
 * exit code) and cstests, one part of .NET per run - threads, locks, time,
 * random bytes, files, the console, exceptions and hardware faults, the
 * garbage collector within Kovalen's limits, running out of heap, the
 * arguments and environment, exit codes, crashes, hostile input. Each run's
 * output goes to a file the test reads: "cstests PART: PASS (N checks)"
 * and exit 0, or FAIL lines (printed here when a run fails).
 *
 * The programs are on the C# test image only (build/kovalen-csharp.iso,
 * `make test-csharp`; GNUmakefile CSHARP_PROGRAMS): the usual test images
 * leave these tests out with "ktest.not=csharp" (src/test/ktest.c). Run on
 * an image without the programs anyway, every test fails and says so
 * (NEED_CSHARP_PROGRAMS) rather than passing with nothing checked.
 */
#include "test/ktest.h"
#include "proc/musl_test.h"
#include "proc/process.h"
#include "proc/programs.h"
#include "proc/cred.h"
#include "proc/environment.h"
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

#define OUT      "/tmp/csharp-test.out"
#define OUT_MAX  (2u << 20)            /* the console part writes 1 MiB */
#define IN       "/tmp/csharp-test.in"   /* empty: standard input at its end */
/* musl's abort() raises signal 6 (SIGABRT in <signal.h>; Kovalen's
 * numbers are the same, abi/signal.h gives 6 no name of its own). */
#define MUSL_SIGABRT 6

/* Are the C# test programs on this image? If not, the test fails with
 * the reason (the 256 MiB test machine's usual images leave them out:
 * docs/CSHARP.md section 6). */
static bool csharp_programs_here(struct ktest_context *ktest_ctx)
{
    static const char *const names[] = { "cshello", "cstests", "cscounter" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        const void *image;
        size_t size;
        if (!program_find(names[i], &image, &size)) {
            kprintf("    %s is not on this image: the C# tests run on build/kovalen-csharp.iso "
                    "(make test-csharp, or make test-one KTEST=csharp...)\n", names[i]);
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s is not in /bin", names[i]);
            return false;
        }
    }
    return true;
}

#define NEED_CSHARP_PROGRAMS() do { if (!csharp_programs_here(ktest_ctx)) return; } while (0)

/* What a run said and how it ended. */
struct cs_run {
    int    code;                    /* exit code, EXIT_SIGNALED(n), < 0 not run */
    char  *text;                    /* its output, NUL-terminated (kfree) */
    size_t size;
};

/* Run argv as a user with environment `env` (NULL: the account's), its
 * standard output and error in OUT, for at most `seconds`; a run that
 * takes longer is killed (code -ETIMEDOUT). */
static struct cs_run run_cs_sampled(const char *const *argv, size_t argc, uint32_t seconds,
                                    const struct spawn_env *env, size_t *most_regions)
{
    struct cs_run r = { .code = -EIO };
    struct vfs_file *log = NULL;
    int err = vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
    if (err < 0) {
        r.code = err;
        return r;
    }
    /* Standard input: an empty file, so reading it ends at once (left
     * out, the program would read the kernel's console and wait). */
    struct vfs_file *in = NULL;
    err = vfs_open(IN, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &in);
    if (err < 0) {
        vfs_close(log);
        r.code = err;
        return r;
    }
    struct spawn_std std = {
        .object = { &in->object, &log->object, &log->object },
        .rights = { RIGHT_READ, RIGHT_WRITE, RIGHT_WRITE },
    };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    err = process_spawn_env(argv[0], argv, argc, NULL, "/", 0, &user, &std, env, &p);
    vfs_close(log);
    vfs_close(in);
    if (err < 0) {
        r.code = err;
        return r;
    }
    int code = 0;
    uint64_t deadline = timer_deadline_ms((uint64_t)seconds * 1000);
    bool ended = false;
    if (most_regions != NULL) {
        /* Its region count, every 10 ms while it runs (a sample: read
         * without the memory lock). */
        *most_regions = 0;
        while (!ended && timer_ticks() < deadline) {
            size_t now = __atomic_load_n(&p->region_count, __ATOMIC_RELAXED);
            if (now > *most_regions)
                *most_regions = now;
            ended = process_wait(p, &code, false, timer_deadline_ms(10)) >= 0;
        }
    } else {
        ended = process_wait(p, &code, false, deadline) >= 0;
    }
    if (!ended) {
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
    vfs_unlink(IN);
    return r;
}

static struct cs_run run_cs_env(const char *const *argv, size_t argc, uint32_t seconds,
                                const struct spawn_env *env)
{
    return run_cs_sampled(argv, argc, seconds, env, NULL);
}

static struct cs_run run_cs(const char *const *argv, size_t argc, uint32_t seconds)
{
    return run_cs_env(argv, argc, seconds, NULL);
}

static bool said(const struct cs_run *r, const char *words)
{
    return r->text != NULL && strstr(r->text, words) != NULL;
}

/* Print what a run said (a failure's evidence), in pieces the log keeps;
 * at most its first 16 KiB. */
static void show(const char *what, const struct cs_run *r)
{
    kprintf("%s (exit %d) said:\n", what, r->code);
    if (r->text == NULL) {
        kprintf("  (no output)\n");
        return;
    }
    size_t shown = r->size < (16u << 10) ? r->size : (16u << 10);
    for (size_t at = 0; at < shown; at += 512)
        kprintf("%.512s", r->text + at);
    kprintf("\n");
}

/* A passing run's notes ("cstests PART: ..." lines but the verdict), for
 * the log. */
static void show_notes(const struct cs_run *r, const char *verdict)
{
    if (r->text == NULL)
        return;
    const char *line = r->text;
    while (*line != '\0') {
        const char *end = strchr(line, '\n');
        size_t length = end != NULL ? (size_t)(end - line) : strlen(line);
        if (length > 8 && memcmp(line, "cstests ", 8) == 0 &&
            (length < strlen(verdict) || memcmp(line, verdict, strlen(verdict)) != 0))
            kprintf("    %.*s\n", (int)(length > 200 ? 200 : length), line);
        line += length + (end != NULL);
    }
}

/* `cstests PART [args]`: exit 0 and "cstests PART: PASS". The run is
 * kept in *out (the caller frees its text) for further checks, or freed
 * when out is NULL. */
static void run_part_env(struct ktest_context *ktest_ctx, const char *const *argv, size_t argc,
                         uint32_t seconds, const struct spawn_env *env, struct cs_run *out)
{
    struct cs_run r = run_cs_env(argv, argc, seconds, env);
    char passed[64];
    ksnprintf(passed, sizeof passed, "cstests %s: PASS (", argv[1]);
    bool said_pass = said(&r, passed), said_fail = said(&r, "FAIL");
    int code = r.code;
    if (code != 0 || !said_pass || said_fail)
        show(argv[1], &r);
    else
        show_notes(&r, passed);
    if (out != NULL)
        *out = r;
    else
        kfree(r.text);
    KCHECK_EQ(code, 0);
    KCHECK(said_pass);
    KCHECK(!said_fail);
}

static void run_part(struct ktest_context *ktest_ctx, const char *const *argv, size_t argc,
                     uint32_t seconds)
{
    run_part_env(ktest_ctx, argv, argc, seconds, NULL, NULL);
}

KTEST(a_csharp_program_runs_on_kovalens_musl)
{
    NEED_CSHARP_PROGRAMS();
    /* On the console first (its standard output is the terminal's). */
    const char *quiet[] = { "cshello", "quiet" };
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
    const char *argv[] = { "cshello", "file" };
    struct cs_run r = run_cs(argv, 2, 30);
    if (r.code != 0 || !said(&r, "cshello: all checks passed\n"))
        show("cshello", &r);
    KCHECK_EQ(r.code, 0);
    KCHECK(r.text != NULL && strstr(r.text, "Hello from C# on Kovalen!\n") == r.text);
    KCHECK(said(&r, "cshello: 1 argument(s), the first \"file\"\n"));
    KCHECK(said(&r, "cshello: all checks passed\n"));
    kfree(r.text);
}

/* An environment for a run (borrowed by process_spawn_env, which copies
 * it): `block` holds `count` NUL-terminated NAME=VALUE strings. */
#define CS_ENV(strings, n) ((struct spawn_env){ .block = (char *)(strings), .size = sizeof(strings), .count = (n) })

KTEST(csharp_threads_start_join_and_pool)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cstests", "threads" };
    run_part(ktest_ctx, argv, 2, 240);
}

KTEST(csharp_locks_waits_and_channels_work)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cstests", "sync" };
    run_part(ktest_ctx, argv, 2, 240);
}

KTEST(csharp_time_is_monotonic_and_sleeps_hold)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cstests", "time" };
    run_part(ktest_ctx, argv, 2, 60);
}

/* The hex digits after `key` in r's output (at most 16), or 0. */
static uint64_t hex_after(const struct cs_run *r, const char *key)
{
    const char *at = r->text != NULL ? strstr(r->text, key) : NULL;
    if (at == NULL)
        return 0;
    at += strlen(key);
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) {
        char ch = at[i];
        int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 :
                ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
        if (d < 0)
            return i >= 8 ? v : 0;
        v = v << 4 | (uint64_t)d;
    }
    return v;
}

/* The system's random bytes (getrandom: waits for an unseeded generator,
 * K466/K584), per-process string hash seeds and Random.Shared's seed (the
 * runtime's random bytes, tools/kovalen_dotnet_random.c): a fixed text
 * hashes differently in two runs, and the random bytes, Random.Shared and
 * the stack-guard cookie (tools/kovalen_dotnet_cookie.c) differ. */
KTEST(csharp_random_bytes_wait_for_the_generator_and_differ)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cstests", "random" };
    ktest_run_waiting_for_randomness(ktest_ctx, argv, 2);
    struct cs_run a = { 0 }, b = { 0 };
    run_part_env(ktest_ctx, argv, 2, 60, NULL, &a);
    run_part_env(ktest_ctx, argv, 2, 60, NULL, &b);
    uint64_t ha = hex_after(&a, "hashes to "), hb = hex_after(&b, "hashes to ");
    uint64_t ra = hex_after(&a, "; random "), rb = hex_after(&b, "; random ");
    uint64_t sa = hex_after(&a, "; shared "), sb = hex_after(&b, "; shared ");
    uint64_t ca = hex_after(&a, "; cookie "), cb = hex_after(&b, "; cookie ");
    /* Upstream's cookie is a millisecond tick count, below 2^32 for 49
     * days of uptime; 64 random bits have high bits (but once in 2^32). */
    bool random_cookies = (ca >> 32) != 0 && (cb >> 32) != 0 && ca != cb;
    if (ha == 0 || hb == 0 || ha == hb || ra == rb || sa == sb || !random_cookies) {
        show("random", &a);
        show("random", &b);
    }
    kfree(a.text);
    kfree(b.text);
    KCHECK(ha != 0 && hb != 0);
    KCHECK(ha != hb);                   /* the runtime's random bytes (two  */
    KCHECK(ra != rb);                   /* runs, usually in the same second) */
    KCHECK(sa != sb);
    KCHECK(random_cookies);             /* the stack-guard cookie, from getrandom */
}

KTEST(csharp_files_and_folders_work)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cstests", "files" };
    run_part(ktest_ctx, argv, 2, 120);
}

/* The console: every one of the 1000 long lines arrives whole and in
 * order, the error stream's line and the UTF-8 text too. */
KTEST(csharp_console_output_arrives_whole)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cstests", "console" };
    struct cs_run r = { 0 };
    run_part_env(ktest_ctx, argv, 2, 60, NULL, &r);
    size_t whole = 0;
    if (r.text != NULL) {
        char want[8];
        const char *at = r.text;
        for (int i = 0; i < 1000; i++) {
            ksnprintf(want, sizeof want, "%04d ", i);
            const char *line = strstr(at, want);
            if (line == NULL)
                break;
            const char *end = strchr(line, '\n');
            if (end == NULL || end - line != 1005)        /* "NNNN " and 1000 x */
                break;
            whole++;
            at = end;
        }
    }
    bool utf8 = said(&r, "cstests console: UTF-8 out: \xc3\xbc\xc3\xb1\xc3\xaf \xe2\x9c\x93 \xce\xa9\n");
    bool err = said(&r, "cstests console: to the error stream\n");
    if (whole != 1000 || !utf8 || !err)
        kprintf("csharp console: %u whole lines of 1000, UTF-8 %d, error stream %d\n",
                (unsigned)whole, utf8, err);
    kfree(r.text);
    KCHECK_EQ(whole, 1000u);
    KCHECK(utf8);
    KCHECK(err);
}

KTEST(csharp_exceptions_and_hardware_faults_are_caught)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cstests", "exceptions" };
    run_part(ktest_ctx, argv, 2, 120);
}

/* The GC with Kovalen's settings: collections, finalizers, the large
 * objects, too-big arrays refused - and every page the program was
 * promised comes back when it ends. */
KTEST(csharp_gc_collects_within_kovalens_limits)
{
    NEED_CSHARP_PROGRAMS();
    struct user_memory_stats s0, s1;
    user_memory_get_stats(&s0);
    const char *argv[] = { "cstests", "gc" };
    run_part(ktest_ctx, argv, 2, 180);
    uint64_t deadline = timer_deadline_ms(5000);
    do {
        thread_sleep_ms(10);
        user_memory_get_stats(&s1);
    } while (s1.committed != s0.committed && timer_ticks() < deadline);
    KCHECK_EQ(s1.committed, s0.committed);
}

/* Audit 14 (r3-langs M2): a range the environment gives is the GC's, and
 * tools/kovalen_dotnet_gc.c leaves it alone (`cstests gc` checks both
 * cases; csharp_gc_collects_within_kovalens_limits runs the chosen one). */
KTEST(csharp_a_gc_range_from_the_environment_is_kept)
{
    NEED_CSHARP_PROGRAMS();
    static const char block[] = "PATH=/bin\0DOTNET_GCRegionRange=50000000";
    struct spawn_env env = CS_ENV(block, 2);
    const char *argv[] = { "cstests", "gc" };
    run_part_env(ktest_ctx, argv, 2, 180, &env, NULL);
}

/* A 64 MiB heap (DOTNET_GCHeapHardLimit, read by the GC at start; in
 * hexadecimal without "0x", which NativeAOT ignores - until audit 14 this
 * test ran with the whole 152 MiB because its value had the prefix):
 * allocating past it is an OutOfMemoryException the program catches. */
KTEST(csharp_running_out_of_heap_is_an_exception)
{
    NEED_CSHARP_PROGRAMS();
    static const char block[] = "PATH=/bin\0DOTNET_GCHeapHardLimit=4000000";
    struct spawn_env env = CS_ENV(block, 2);
    const char *argv[] = { "cstests", "oom" };
    run_part_env(ktest_ctx, argv, 2, 120, &env, NULL);
}

KTEST(csharp_arguments_and_environment_arrive)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cstests", "env", "alpha", "two words", "\xc3\xbcn\xc3\xaf" };
    run_part(ktest_ctx, argv, 5, 60);
}

KTEST(csharp_exit_codes_reach_the_parent)
{
    NEED_CSHARP_PROGRAMS();
    static const struct {
        const char *how, *arg;
        int code;
        const char *words;
    } cases[] = {
        { "exit", "0", 0, "cstests exit: exiting with 0\n" },
        { "exit", "3", 3, "cstests exit: exiting with 3\n" },
        { "exit", "255", 255, "cstests exit: exiting with 255\n" },
        { "exit-thread", "7", 7, "cstests exit-thread: exiting with 7 from a thread\n" },
        { "no-such-part", NULL, 2, "usage: cstests PART" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char *argv[] = { "cstests", cases[i].how, cases[i].arg };
        struct cs_run r = run_cs(argv, cases[i].arg ? 3 : 2, 30);
        bool ok = r.code == cases[i].code && said(&r, cases[i].words);
        if (!ok)
            show(cases[i].how, &r);
        kfree(r.text);
        KCHECK(ok);
    }
}

/* A crash ends the program with .NET's message and a signal, or the
 * kernel's crash report, never anything worse; another C# program runs
 * fine afterwards. */
KTEST(a_csharp_crash_ends_with_a_clear_message)
{
    NEED_CSHARP_PROGRAMS();
    static const struct {
        const char *part;
        int code;
        const char *words[3];
    } cases[] = {
        { "crash-unhandled", EXIT_SIGNALED(MUSL_SIGABRT),
          { "Unhandled exception. System.InvalidOperationException: a deliberate unhandled exception",
            "cstests crash-unhandled: throwing", NULL } },
        { "crash-thread", EXIT_SIGNALED(MUSL_SIGABRT),
          { "Unhandled exception. DeliberateException: a deliberate exception in a thread", NULL } },
        { "crash-null", EXIT_SIGNALED(MUSL_SIGABRT),
          { "Unhandled exception. System.NullReferenceException", "cstests crash-null: dereferencing null", NULL } },
        { "crash-failfast", EXIT_SIGNALED(MUSL_SIGABRT),
          { "a deliberate fail-fast", NULL } },
        /* NativeAOT on Linux has no stack-overflow report of its own: the
         * guard page's fault, with no stack left for the runtime's
         * handler, ends the program as a crash, with the kernel's report
         * naming the recursing method (docs/CSHARP.md section 6). */
        { "crash-overflow", EXIT_CRASHED(14),
          { "cstests crash-overflow: recursing", NULL } },
        /* No OpenSSL on Kovalen (K644): .NET's crypto classes say so. */
        { "crypto-refused", EXIT_SIGNALED(MUSL_SIGABRT),
          { "No usable version of libssl was found",
            "cstests crypto-refused: asking RandomNumberGenerator", NULL } },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char *argv[] = { "cstests", cases[i].part };
        struct cs_run r = run_cs(argv, 2, 60);
        bool ok = r.code == cases[i].code && !said(&r, "went on");
        for (int w = 0; w < 3 && cases[i].words[w] != NULL; w++)
            ok = ok && said(&r, cases[i].words[w]);
        if (!ok) {
            kprintf("csharp crash: %s: expected exit %d\n", cases[i].part, cases[i].code);
            show(cases[i].part, &r);
        }
        kfree(r.text);
        KCHECK(ok);
    }
    const char *hello[] = { "cshello", "quiet" };
    struct cs_run r = run_cs(hello, 2, 30);
    kfree(r.text);
    KCHECK_EQ(r.code, 0);
}

/* Hostile input. Files: garbage, broken UTF-8, JSON nested 100,000
 * deep, a truncated document, a number of 10,000 digits, an empty file:
 * each read and refused or accepted cleanly. The environment: GC
 * settings that cannot fit Kovalen (a range of 64 PiB, a heap limit of
 * one byte, words where numbers go) - the program ends at start with an
 * error, the kernel and later programs are untouched. */
#define HOSTILE_DIR "/tmp/cs-hostile"
static bool put_file(const char *path, const void *data, size_t size)
{
    return vfs_save_atomic(path, data, size, 0644) == 0;
}

KTEST(csharp_hostile_input_is_refused_cleanly)
{
    NEED_CSHARP_PROGRAMS();
    vfs_mkdir(HOSTILE_DIR);
    uint8_t *buf = kmalloc(200001);
    KCHECK(buf != NULL);
    /* Garbage from a fixed generator. */
    uint32_t x = 0x2545F491u;
    for (size_t i = 0; i < 8192; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        buf[i] = (uint8_t)x;
    }
    KCHECK(put_file(HOSTILE_DIR "/garbage", buf, 8192));
    /* Broken UTF-8: lone continuation bytes, an overlong form, a cut
     * sequence, a surrogate's encoding. */
    static const char broken[] = "{\"a\": \"\x80\x80 \xc0\xaf \xe2\x82 \xed\xa0\x80\"}";
    KCHECK(put_file(HOSTILE_DIR "/broken-utf8", broken, sizeof broken - 1));
    /* JSON nested 100,000 deep. */
    for (size_t i = 0; i < 100000; i++) {
        buf[i] = '[';
        buf[200000 - 1 - i] = ']';
    }
    KCHECK(put_file(HOSTILE_DIR "/deep", buf, 200000));
    static const char cut[] = "{\"name\": \"Kovalen\", \"list\": [1, 2, 3, {\"x\": tr";
    KCHECK(put_file(HOSTILE_DIR "/truncated", cut, sizeof cut - 1));
    for (size_t i = 0; i < 10000; i++)
        buf[i] = (uint8_t)('1' + i % 9);
    KCHECK(put_file(HOSTILE_DIR "/long-number", buf, 10000));
    KCHECK(put_file(HOSTILE_DIR "/empty", "", 0));
    kfree(buf);

    const char *argv[] = { "cstests", "hostile", HOSTILE_DIR "/garbage", HOSTILE_DIR "/broken-utf8",
                           HOSTILE_DIR "/deep", HOSTILE_DIR "/truncated", HOSTILE_DIR "/long-number",
                           HOSTILE_DIR "/empty" };
    struct cs_run r = { 0 };
    run_part_env(ktest_ctx, argv, 8, 60, NULL, &r);
    bool deep = said(&r, "deep: 200000 bytes, UTF-8 valid, refused as JSON");
    bool brk = said(&r, "broken-utf8: 21 bytes, UTF-8 broken");
    bool trunc = said(&r, "truncated: 46 bytes, UTF-8 valid, refused as JSON");
    bool num = said(&r, "long-number: 10000 bytes, UTF-8 valid, JSON Number (infinite), not a long");
    bool empty = said(&r, "empty: 0 bytes, UTF-8 valid, refused as JSON");
    if (!deep || !brk || !trunc || !num || !empty) {
        kprintf("csharp hostile: deep %d broken %d truncated %d number %d empty %d\n", deep, brk, trunc,
                num, empty);
        show("hostile", &r);
    }
    kfree(r.text);
    KCHECK(deep && brk && trunc && num && empty);
    static const char *const names[] = { "garbage", "broken-utf8", "deep", "truncated", "long-number", "empty" };
    char path[64];
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        ksnprintf(path, sizeof path, HOSTILE_DIR "/%s", names[i]);
        vfs_unlink(path);
    }
    vfs_rmdir(HOSTILE_DIR);

    /* GC settings that can't fit: each run must end (not hang, not crash
     * the kernel) with a non-zero exit, and promise nothing afterwards. */
    static const char huge_range[] = "PATH=/bin\0DOTNET_GCRegionRange=100000000000000";
    static const char tiny_limit[] = "PATH=/bin\0DOTNET_GCHeapHardLimit=1";
    static const char words[] = "PATH=/bin\0DOTNET_GCRegionRange=lots\0DOTNET_GCgen0size=-5";
    static const char over_mapping[] = "PATH=/bin\0DOTNET_GCRegionRange=200000000";
    const struct spawn_env envs[] = { CS_ENV(huge_range, 2), CS_ENV(tiny_limit, 2), CS_ENV(words, 3),
                                      CS_ENV(over_mapping, 2) };
    static const char *const what[] = { "a 64 PiB range", "a 1-byte heap limit", "words for numbers",
                                        "an 8 GiB range (over one mapping)" };
    struct user_memory_stats s0, s1;
    user_memory_get_stats(&s0);
    const char *hello[] = { "cshello", "file" };
    for (size_t i = 0; i < sizeof envs / sizeof envs[0]; i++) {
        struct cs_run h = run_cs_env(hello, 2, 60, &envs[i]);
        kprintf("    cshello with %s: exit %d%s\n", what[i], h.code,
                said(&h, "cshello: all checks passed") ? " (ran: the setting was ignored or fit)" : "");
        /* Either it refused at start (exit not 0, no greeting past the
         * runtime's start), or the runtime ignored a word it couldn't
         * read and the program ran correctly. Never a timeout. */
        bool clean = h.code != -ETIMEDOUT &&
                     (h.code != 0 || said(&h, "cshello: all checks passed"));
        /* Audit 14: the numbers are hexadecimal without "0x" (NativeAOT's
         * RhConfig reads no prefix; with one the setting was ignored and
         * this case passed by running). The three that can't fit must
         * now be refused at start; only the words may be ignored. */
        if (i != 2 && h.code == 0)
            clean = false;
        if (!clean)
            show(what[i], &h);
        kfree(h.text);
        KCHECK(clean);
    }
    uint64_t deadline = timer_deadline_ms(5000);
    do {
        thread_sleep_ms(10);
        user_memory_get_stats(&s1);
    } while (s1.committed != s0.committed && timer_ticks() < deadline);
    KCHECK_EQ(s1.committed, s0.committed);
    struct cs_run ok = run_cs(hello, 2, 30);
    kfree(ok.text);
    KCHECK_EQ(ok.code, 0);
}

/*
 * TK10 stage 2: the counter in C# on the generated Kovalen.Kui binding.
 * Its self-test (user/csharp/cscounter/Program.cs) presses, undoes and
 * ticks as the Lua counter's does, compares its window with the C
 * counter's (counter_view, linked in from reference.c) pixel for pixel
 * and meaning tree for meaning tree at four states, checks the golden
 * hash the C and Lua counters share, a disabled control's refusal with
 * kui's words, an agent's press, and that kui accepts every element the
 * generated binding offers. A wrong argument is a usage line, exit 2.
 */
KTEST(a_csharp_kui_counter_draws_the_c_counters_pixels)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cscounter", "--selftest" };
    struct cs_run r = run_cs(argv, 2, 180);
    bool passed = said(&r, "checks, 0 failed\n") && !said(&r, "FAILED");
    if (r.code != 0 || !passed)
        show("cscounter", &r);
    else
        kprintf("    %s", r.text);
    KCHECK_EQ(r.code, 0);
    KCHECK(passed);
    KCHECK(said(&r, "cscounter selftest: pixels 0e2f3cd5865185c9\n"));
    kfree(r.text);

    const char *wrong[] = { "cscounter", "--no-such-option" };
    r = run_cs(wrong, 2, 60);
    if (r.code != 2)
        show("cscounter --no-such-option", &r);
    KCHECK_EQ(r.code, 2);
    KCHECK(said(&r, "usage: cscounter [--selftest]\n"));
    kfree(r.text);
}

/*
 * The GC hands memory back by mapping MEMORY_NONE over it (MEMORY_FIXED):
 * each piece is a mapping of its own and never merges with the
 * reservation around it, so a long-running program's region count could
 * creep towards PROCESS_MAX_REGIONS (8192). A soak - 150 rounds of
 * allocating and dropping 16 MiB, an aggressive (decommitting) collection
 * every 5th - while its region count is sampled: the most seen is
 * reported, and must stay well under the cap (K651 records the numbers).
 */
KTEST(csharp_gc_soak_keeps_its_regions_few)
{
    NEED_CSHARP_PROGRAMS();
    const char *argv[] = { "cstests", "gc-soak" };
    size_t most = 0;
    struct cs_run r = run_cs_sampled(argv, 2, 600, NULL, &most);
    bool pass = said(&r, "cstests gc-soak: PASS");
    kprintf("csharp gc soak: at most %u regions (cap %u)\n", (unsigned)most,
            (unsigned)PROCESS_MAX_REGIONS);
    if (r.code != 0 || !pass)
        show("gc-soak", &r);
    else
        show_notes(&r, "cstests gc-soak: PASS");
    kfree(r.text);
    KCHECK_EQ(r.code, 0);
    KCHECK(pass);
    KCHECK(most > 0);
    KCHECK(most < PROCESS_MAX_REGIONS / 4);
}

/*
 * Sockets, HttpClient, memory-mapped files, pipes, FileSystemWatcher and
 * the console's keys (K645; user/csharp/cstests/Io.cs): TCP and UDP on
 * 127.0.0.1 (blocking and .NET's epoll-driven async engine), a GET and a
 * POST to a server of the test's own, a file mapped shared and read back
 * from the file, an anonymous mapping, 256 kB through a pipe. What Kovalen
 * hasn't must be refused with an exception, never faked or hung: IPv6 and
 * Unix-domain sockets, named pipes (Unix-domain sockets in .NET), named
 * mappings, FileSystemWatcher (no inotify), ReadKey without a terminal.
 */
KTEST(csharp_sockets_and_http_work_on_loopback)
{
    NEED_CSHARP_PROGRAMS();
    const char *sockets[] = { "cstests", "sockets" };
    run_part(ktest_ctx, sockets, 2, 120);
    const char *http[] = { "cstests", "http" };
    run_part(ktest_ctx, http, 2, 120);
}

KTEST(csharp_mapped_files_pipes_and_refusals_work)
{
    NEED_CSHARP_PROGRAMS();
    const char *mapped[] = { "cstests", "mapped" };
    run_part(ktest_ctx, mapped, 2, 60);
    const char *pipes[] = { "cstests", "pipes" };
    run_part(ktest_ctx, pipes, 2, 60);
    const char *watcher[] = { "cstests", "watcher" };
    run_part(ktest_ctx, watcher, 2, 60);
}
