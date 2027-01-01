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
#include "lib/random.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "test/ktest_disk.h"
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
#include "proc/console_mode.h"
#include "input/input.h"
#include "input/tty.h"
#include "sched/thread.h"
#include "proc/signal.h"
#include "proc/musl_test.h"
#include "proc/syscall_file.h"
#include "abi/signal.h"

#define OUT "/tmp/musl-test.out"

/* Run argv as `who` (standard output to OUT if to_file), for at most
 * `seconds`; its exit code. */
static int run_for_flags(const char *const *argv, size_t argc, struct cred who,
                         bool to_file, uint32_t seconds, unsigned flags)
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
    int err = process_spawn_with(argv[0], argv, argc, NULL, "/", flags, &who,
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
    if (flags & SPAWN_FOREGROUND)
        process_set_foreground(0);      /* the tests own the console again */
    return code;
}

static int run_for(const char *const *argv, size_t argc, struct cred who,
                   bool to_file, uint32_t seconds)
{
    return run_for_flags(argv, argc, who, to_file, seconds, 0);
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

/* Audit 14: TLS too big for musl's built-in block makes __init_tls map
 * one through the translation layer, whose C reads the stack canary
 * before the main thread has its thread pointer: Kovalen's _start gives
 * it a temporary one (crt_arch.h). Big TLS works, per thread. */
KTEST(a_musl_program_with_big_thread_local_storage_starts)
{
    const char *argv[] = { "musltls" };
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

/* K466: musl's getrandom waits for an unseeded generator, as Linux's
 * blocks; GRND_NONBLOCK says EAGAIN. The generator is made not ready
 * with a CPU source that always fails, so nothing seeds it behind the
 * test's back; the program must still be waiting after 3 s (its
 * GRND_NONBLOCK try alone takes one), and finish once it is ready. */
static bool never_a_word(uint64_t *out)
{
    (void)out;
    return false;
}

/* musl_test.h; shared with rust_test.c (a Rust HashMap's keys, K584). */
void ktest_run_waiting_for_randomness(struct ktest_context *ktest_ctx,
                                      const char *const *argv, size_t argc)
{
    struct random_test_saved saved;
    random_test_unready(&saved);
    random_cpu_test_source before = random_set_cpu_test_source(never_a_word);
    struct cred user = CRED_USER;
    struct process *p;
    int err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &user, NULL, &p);
    /* No KCHECK until the generator is given back: a KCHECK returns, and
     * a generator left unready fails every later test that needs random
     * bytes (accounts, the vault, disk encryption: 40 tests once, when a
     * program was missing from the image). */
    bool still_waiting = false;
    int code = -99999;
    if (err == 0)
        still_waiting = process_wait(p, &code, false, timer_deadline_ms(3000)) < 0;
    random_set_cpu_test_source(before);
    random_test_restore(&saved);
    if (err == 0) {
        if (still_waiting && process_wait(p, &code, false, timer_deadline_ms(10000)) < 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -99999;
        }
        process_release(p);
    }
    KCHECK_EQ(err, 0);
    KCHECK(still_waiting);
    KCHECK_EQ(code, 0);
    KCHECK(random_ready());
}

KTEST(musl_getrandom_waits_for_an_unseeded_generator)
{
    const char *argv[] = { "muslhello", "random-wait" };
    ktest_run_waiting_for_randomness(ktest_ctx, argv, 2);
    /* K584: GRND_INSECURE waits too (Linux never fails it). */
    const char *insecure[] = { "muslhello", "random-wait-insecure" };
    ktest_run_waiting_for_randomness(ktest_ctx, insecure, 2);
}

/* K649: a read of /dev/urandom, as .NET's minipal does it, waits the same
 * way: never unseeded bytes. */
KTEST(musl_reading_dev_urandom_waits_for_an_unseeded_generator)
{
    const char *argv[] = { "muslhello", "urandom-wait" };
    ktest_run_waiting_for_randomness(ktest_ctx, argv, 2);
}

/* K649 review: a program's random bytes never stay behind in the file
 * calls' pooled buffer once they are copied out. */
KTEST(musl_dev_urandom_bytes_leave_nothing_in_the_kernels_buffers)
{
    const char *argv[] = { "muslhello", "urandom-keep" };
    struct cred user = CRED_USER;
    int code = run(argv, 2, user, true);
    void *data = NULL;
    size_t size = 0;
    int err = vfs_read_whole(OUT, 4096, &data, &size);
    char text[64] = { 0 };
    if (data != NULL)
        memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
    kfree(data);
    vfs_unlink(OUT);
    KCHECK_EQ(code, 0);
    KCHECK_EQ(err, 0);
    KCHECK(strncmp(text, "fnv ", 4) == 0 && strlen(text) >= 20);
    uint64_t want = 0;
    for (int i = 4; i < 20; i++) {
        char c = text[i];
        uint64_t v = c >= '0' && c <= '9' ? (uint64_t)(c - '0') : (uint64_t)(c - 'a' + 10);
        want = want << 4 | v;
    }
    /* The buffer the read went through is back in the pool (nothing
     * here empties it: K741's reclaim_pools runs at the leak counts and
     * when RAM is short), so the check below looks at real memory. */
    KCHECK(syscall_file_pool_holds(0xcbf29ce484222325ull, 0));
    KCHECK(!syscall_file_pool_holds(want, 16384));
}

/* K649 review: a long read of /dev/urandom ends early at a signal (with
 * the bytes so far), never running on to its 64 MiB regardless. */
KTEST(musl_a_signal_ends_a_long_read_of_dev_urandom)
{
    const char *argv[] = { "muslhello", "urandom-signal" };
    struct cred user = CRED_USER;
    struct vfs_file *log = NULL;
    KCHECK_EQ(vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log), 0);
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct process *p;
    int err = process_spawn_with(argv[0], argv, 2, NULL, "/", 0, &user, &std, &p);
    vfs_close(log);
    KCHECK_EQ(err, 0);
    /* Its SIGUSR1 handler is in place once it says it reads (before that
     * the signal would end it). */
    bool reading = false;
    uint64_t end = timer_uptime_ms() + 20000;
    while (!reading && timer_uptime_ms() < end) {
        void *data = NULL;
        size_t size = 0;
        if (vfs_read_whole(OUT, 4096, &data, &size) == 0 && data != NULL) {
            char text[256] = { 0 };
            memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
            reading = strstr(text, "muslhello: reading") != NULL;
        }
        kfree(data);
        if (!reading)
            thread_sleep_ms(10);
    }
    for (int i = 0; reading && i < 12; i++) {
        signal_send_kernel(p, SIGUSR1, 0);
        thread_sleep_ms(25);
    }
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(60000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    void *data = NULL;
    size_t size = 0;
    char text[512] = { 0 };
    if (vfs_read_whole(OUT, 4096, &data, &size) == 0 && data != NULL)
        memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
    kfree(data);
    vfs_unlink(OUT);
    if (code != 0)
        kprintf("muslhello said:\n%s\n", text);
    KCHECK(reading);
    KCHECK_EQ(code, 0);
}

/* K1281: a musl program that spawns while the computer shuts down (the
 * door to new programs closed, process_spawns_close, as power.c does at
 * its save) gets Kovalen's own ESHUTTINGDOWN, named by musl's <errno.h>
 * and strerror - before, EBUSY through most calls and an unnamed 142
 * ("No error information") through posix_spawn. */
KTEST(musl_a_spawn_while_shutting_down_says_eshuttingdown)
{
    const char *argv[] = { "muslhello", "spawn-closed" };
    struct cred user = CRED_USER;
    struct vfs_file *log = NULL;
    KCHECK_EQ(vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log), 0);
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct process *p;
    int err = process_spawn_with(argv[0], argv, 2, NULL, "/", 0, &user, &std, &p);
    vfs_close(log);
    KCHECK_EQ(err, 0);
    if (err < 0)
        return;
    bool waiting = false;
    uint64_t end = timer_uptime_ms() + 20000;
    while (!waiting && timer_uptime_ms() < end) {
        void *data = NULL;
        size_t size = 0;
        if (vfs_read_whole(OUT, 4096, &data, &size) == 0 && data != NULL) {
            char text[256] = { 0 };
            memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
            waiting = strstr(text, "muslhello: waiting") != NULL;
        }
        kfree(data);
        if (!waiting)
            thread_sleep_ms(10);
    }
    /* The door is shut only while the program spawns, and always opened
     * again before any check can end the test. */
    process_spawns_close(true);
    signal_send_kernel(p, SIGUSR1, 0);
    int code = -99999;
    bool ended = process_wait(p, &code, false, timer_deadline_ms(20000)) >= 0;
    process_spawns_close(false);
    if (!ended) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    void *data = NULL;
    size_t size = 0;
    char text[512] = { 0 };
    if (vfs_read_whole(OUT, 4096, &data, &size) == 0 && data != NULL)
        memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
    kfree(data);
    vfs_unlink(OUT);
    if (code != 0)
        kprintf("muslhello said:\n%s\n", text);
    KCHECK(waiting);
    KCHECK(!process_spawns_closed());
    KCHECK_EQ(code, 0);
    KCHECK(strstr(text, "posix_spawn said 142 (The computer is shutting down)") != NULL);
}

/* Run a Phase 2 test program as `who` (spawn `flags`) with its output in
 * OUT; it must exit 0 and say "<name>: all checks passed". */
static void run_checks_as(struct ktest_context *ktest_ctx, const char *name,
                          const char *const *argv, size_t argc, struct cred who,
                          unsigned flags)
{
    int code = run_for_flags(argv, argc, who, true, 60, flags);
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
    /* A line the program marks "measured:" goes to the log even when all
     * passed: a number a PLAN row quotes (K1244's signal frame). */
    for (const char *at = strstr(text, "measured:"); at != NULL; at = strstr(at + 1, "measured:")) {
        const char *end = strchr(at, '\n');
        kprintf("[ktest] %s %.*s\n", name, end != NULL ? (int)(end - at) : (int)strlen(at), at);
    }
    KCHECK_EQ(code, 0);
    KCHECK(strstr(text, passed) != NULL);
    kfree(data);
    vfs_unlink(OUT);
}

static void run_checks(struct ktest_context *ktest_ctx, const char *name,
                       const char *const *argv, size_t argc)
{
    run_checks_as(ktest_ctx, name, argv, argc, CRED_USER, 0);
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

/* K238: what the waiting thread of `muslsignals waitlong` is doing. */
struct waiter_look {
    size_t   threads;
    int      state;             /* enum thread_state of the first thread */
    uint64_t wake_ns;
    uint64_t cpu_ns;
};

static void look_at_waiter_locked(struct process *p, void *context)
{
    struct waiter_look *look = context;
    look->threads = 0;
    list_for_each(node, &p->threads) {
        struct thread *t = list_entry(node, struct thread, process_node);
        if (look->threads++ == 0) {
            look->state = (int)t->state;
            look->wake_ns = t->wake_ns;
            look->cpu_ns = t->cpu_ns;
        }
    }
}

/* K238: sigtimedwait with a timeout is one sleep in the kernel until its
 * deadline (SIGNAL_WAIT), no longer a look every 5 ms: the waiting thread
 * stays blocked with the same deadline and runs not at all (its CPU time
 * does not move) while nothing comes; a signal then wakes it at once. */
KTEST(musl_sigtimedwait_sleeps_once_until_its_deadline)
{
    struct cred user = CRED_USER;
    const char *argv[] = { "muslsignals", "waitlong" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_as(argv[0], argv, 2, NULL, "/", 0, &user, &p), 0);
    if (p == NULL)
        return;
    /* Until it waits: blocked, with the 10 s deadline. */
    struct waiter_look first = { 0 };
    bool waiting = false;
    for (int i = 0; i < 2000 && !waiting; i++) {
        process_with_lock(p, look_at_waiter_locked, &first);
        uint64_t now = timer_uptime_ns();
        waiting = first.threads == 1 && first.state == THREAD_BLOCKED &&
                  first.wake_ns > now + 5000000000ull && first.wake_ns <= now + 10100000000ull;
        if (!waiting)
            thread_sleep_ms(5);
    }
    KCHECK(waiting);
    /* 300 ms of nothing: the same sleep, never woken (with the old
     * 5 ms looks it would have run some 60 times). */
    for (int i = 0; i < 30 && waiting; i++) {
        thread_sleep_ms(10);
        struct waiter_look now = { 0 };
        process_with_lock(p, look_at_waiter_locked, &now);
        KCHECK_EQ(now.state, THREAD_BLOCKED);
        KCHECK_EQ(now.wake_ns, first.wake_ns);
        KCHECK_EQ(now.cpu_ns, first.cpu_ns);
        if (now.state != THREAD_BLOCKED || now.cpu_ns != first.cpu_ns)
            break;
    }
    /* The signal ends the wait at once: the program returns 0 for it. */
    uint64_t sent = timer_uptime_ms();
    KCHECK_EQ(signal_send_kernel(p, SIGUSR1, 0), 0);
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(5000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
    }
    KCHECK_EQ(code, 0);
    KCHECK(timer_uptime_ms() - sent < 1000);
    process_release(p);
}

/*
 * K238: kill(0, ...) reaches the caller and the programs it started;
 * kill(-1, ...) every program it may signal but process 1, the services
 * and itself - and never another user's. `muslsignals killall` runs as a
 * user of its own, in the foreground, with two `spin`s besides it: one of
 * its user that it did not start (kill(0)'s SIGUSR2 must not reach it,
 * kill(-1)'s SIGUSR1 must), and one of another user (nothing may).
 */
KTEST(musl_kill_reaches_the_group_and_everyone_it_may)
{
    struct cred own = { UID_USER + 7, GID_USERS, 0 };
    struct cred other = { UID_USER + 8, GID_USERS, 0 };
    const char *spin[] = { "spin", "sleep" };
    struct process *same = NULL, *stranger = NULL;
    KCHECK_EQ(process_spawn_as(spin[0], spin, 2, NULL, "/", 0, &own, &same), 0);
    KCHECK_EQ(process_spawn_as(spin[0], spin, 2, NULL, "/", 0, &other, &stranger), 0);
    const char *argv[] = { "muslsignals", "killall" };
    run_checks_as(ktest_ctx, "muslsignals", argv, 2, own, SPAWN_FOREGROUND);
    int code = 0;
    if (same != NULL) {
        if (process_wait(same, &code, false, timer_deadline_ms(5000)) < 0) {
            process_kill(same);
            process_wait(same, &code, false, WAIT_FOREVER);
        }
        KCHECK_EQ(code, EXIT_SIGNALED(SIGUSR1));
        process_release(same);
    }
    if (stranger != NULL) {
        KCHECK_EQ(process_wait(stranger, &code, false, timer_ticks()), -ETIMEDOUT);
        process_kill(stranger);
        process_wait(stranger, &code, false, WAIT_FOREVER);
        process_release(stranger);
    }
}

KTEST(musl_files_pipes_sockets_and_spawn_work)
{
    const char *argv[] = { "muslfiles" };
    run_checks(ktest_ctx, "muslfiles", argv, 1);
    /* Once more on the console: isatty, the console's size and modes
     * (in the foreground: only the foreground may set a mode). */
    struct cred user = CRED_USER;
    KCHECK_EQ(run_for_flags(argv, 1, user, false, 60, SPAWN_FOREGROUND), 0);
    struct console_mode mode;
    console_mode_get(console_state_of(NULL), &mode);
    KCHECK_EQ(mode.depth, 0);                       /* put back at its end */
}

/* musl's name lookups (user/musl/patches/0010-...): localhost names
 * (RFC 6761) are 127.0.0.1 at once, never asked of a server; the
 * loopback address is "localhost"; the hosts file is /config/hosts.
 * Before the patch getaddrinfo("localhost") asked a DNS server at
 * 127.0.0.1 and failed after about 5 s (docs/MUSL.md section 5.6c). */
KTEST(musl_resolver_answers_localhost_names_itself)
{
    const char *argv[] = { "muslnet" };
    run_checks(ktest_ctx, "muslnet", argv, 1);
}

/* K465: a send on a shut stream is EPIPE and, as on Linux, SIGPIPE in
 * the sending thread unless MSG_NOSIGNAL (send, sendto, sendmsg, write,
 * writev; ignored, blocked and at its default, which ends the program).
 * Before K465 no signal came at all. */
KTEST(musl_socket_send_after_shutdown_raises_sigpipe_unless_nosignal)
{
    const char *argv[] = { "muslnet", "sigpipe" };
    run_checks(ktest_ctx, "muslnet", argv, 2);
}

/* Audit 14 (r1 M3-M7): the socket layer's rules (`muslnet sockets`).
 * sendfile without an offset on a socket that fills moves the file by
 * what was sent; recvmmsg's MSG_WAITFORONE returns after the first
 * datagram and its timeout is looked at per datagram; writev, readv and
 * sendmsg keep a UDP datagram whole (EMSGSIZE past 65535); MSG_DONTWAIT
 * is the call's alone (a blocking reader beside it never sees EAGAIN);
 * recvmsg and epoll_wait work on 16 KiB thread stacks. */
KTEST(musl_socket_calls_keep_datagrams_whole_and_dontwait_per_call)
{
    const char *argv[] = { "muslnet", "sockets" };
    run_checks(ktest_ctx, "muslnet", argv, 2);
}

/* K720: musl asks the person's own name servers ([dns] of
 * /config/network.conf, here muslnet's own server on 127.0.0.1:53, which
 * is why it runs as root), with a new random id for every question; set
 * back to automatic, it no longer asks them (`muslnet dns`). */
KTEST(musl_resolver_asks_the_persons_name_servers_with_random_ids)
{
    const char *argv[] = { "muslnet", "dns" };
    run_checks_as(ktest_ctx, "muslnet", argv, 2, CRED_ROOT, 0);
}

/* K321: musl's rename over an existing file replaces it, as on Linux,
 * where Kovalen's own rename refuses the name - on the RAM file system,
 * then on FAT32 and exFAT volumes on RAM disks (`muslfiles rename DIR`:
 * a file over a file, the folder errors, the same name, renameat, and
 * renameat2 with and without RENAME_NOREPLACE). */
#define RENAME_MOUNT "/tmp/ktmuslrename"

static void rename_on_volume(struct ktest_context *ktest_ctx, bool exfat)
{
    struct block_device *disk = ramdisk_create("ktmuslrn", exfat ? 16u * 2048 : 40u * 2048);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    disk->ejected = true;               /* mounted only here, by hand */
    int err = 0;
    if (exfat) {
        struct ktest_exfat_layout layout;
        err = ktest_make_exfat(disk, 12, "KTMUSL", &layout);
    }
    if (err == 0)
        err = block_register(disk);
    if (err == 0 && !exfat)
        err = fat_format(disk, "KTMUSL");
    if (err == 0)
        err = storage_mount(disk, RENAME_MOUNT, NULL);
    KCHECK_EQ(err, 0);
    if (err == 0) {
        const char *argv[] = { "muslfiles", "rename", RENAME_MOUNT "/r" };
        run_checks_as(ktest_ctx, "muslfiles", argv, 3, CRED_ROOT, 0);
        KCHECK_EQ(storage_unmount(RENAME_MOUNT), 0);
    }
    vfs_rmdir(RENAME_MOUNT);
    block_unregister(disk);
    ramdisk_destroy(disk);
}

KTEST(musl_rename_replaces_an_existing_file)
{
    const char *argv[] = { "muslfiles", "rename", "/tmp/ktmuslrename-ram" };
    run_checks(ktest_ctx, "muslfiles", argv, 3);
    rename_on_volume(ktest_ctx, false);
    rename_on_volume(ktest_ctx, true);
}

/* SYS_CONSOLE_INFO: a program on the screen's console gets the text
 * window's real size (TIOCGWINSZ), and the console's mode now (by
 * default keys as typed, Ctrl+C an interrupt: proc/console_mode.h). */
KTEST(the_console_tells_its_size_and_modes)
{
    struct console_info info;
    memset(&info, 0xff, sizeof info);
    console_mode_reset(console_state_of(NULL));
    console_info_fill(&info);
    KCHECK(info.columns > 0 && info.rows > 0);
    KCHECK_EQ(info.modes, CONSOLE_MODE_DEFAULT);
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

/* PLAN.md K232: a program linked with -z stack-size=8 MiB gets an 8 MiB
 * main stack - getrlimit says so, recursion 8 MiB deep survives, and the
 * fault comes at its bottom; one linked plainly gets 256 KiB, its guard
 * likewise at the bottom; one asking for 128 MiB is refused at load
 * (-ENOEXEC), from the kernel and from posix_spawn. The checks are
 * muslstack's (user/musl/tests/muslstack.c). */
KTEST(a_program_can_ask_for_a_bigger_main_stack)
{
    const char *big[] = { "muslstack" };
    run_checks(ktest_ctx, "muslstack", big, 1);
    const char *normal[] = { "muslstack256" };
    run_checks(ktest_ctx, "muslstack", normal, 1);
    const char *huge[] = { "muslstackhuge" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run(huge, 1, user, false), -ENOEXEC);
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

/* A real program, unchanged (docs/MUSL.md section 8.3): Lua 5.4.7 from its
 * release tarball, built by its own Makefile with the musl wrapper. It
 * runs this script - numbers through printf and strtod, patterns, sort,
 * coroutines, errors through setjmp/longjmp, its stack overflowing
 * safely, 200 000 allocations collected, files in /tmp, time and dates,
 * the compiler at run time. */
static const char lua_script[] =
    "local n = 0\n"
    "local function check(ok, what)\n"
    "  n = n + 1\n"
    "  if not ok then print(\"lua: FAILED \" .. what); os.exit(1) end\n"
    "end\n"
    "check(arg[1] == \"kovalen\" and #arg == 1, \"arguments\")\n"
    "check(_VERSION == \"Lua 5.4\", \"version\")\n"
    "-- numbers: printf and strtod underneath\n"
    "check(tostring(1/3) == \"0.33333333333333\", \"tostring float\")\n"
    "check(string.format(\"%5.2f|%g|%x|%q\", 3.14159, 1e20, 255, \"a\\nb\") == \" 3.14|1e+20|ff|\\\"a\\\\\\nb\\\"\", \"format\")\n"
    "check(tonumber(\"0x1p4\") == 16.0 and tonumber(\"  12.5e1 \") == 125.0 and tonumber(\"z\") == nil, \"tonumber\")\n"
    "check(math.maxinteger + 1 == math.mininteger and 7 // 2 == 3 and 7.0 // 2 == 3.0, \"integers\")\n"
    "check(math.abs(math.sin(math.pi / 6) - 0.5) < 1e-12 and math.sqrt(2) ^ 2 - 2 < 1e-12, \"math\")\n"
    "check(math.floor(-3.5) == -4 and math.fmod(7, 3) == 1 and math.huge > 1e308, \"math 2\")\n"
    "-- strings and patterns\n"
    "local s = \"The quick brown fox\"\n"
    "check(s:upper() == \"THE QUICK BROWN FOX\" and s:rep(2, \"-\"):len() == 39, \"string\")\n"
    "local words = {}\n"
    "for w in s:gmatch(\"%a+\") do words[#words + 1] = w end\n"
    "check(#words == 4 and words[4] == \"fox\", \"gmatch\")\n"
    "check((\"hello world\"):gsub(\"o\", \"0\") == \"hell0 w0rld\", \"gsub\")\n"
    "check(string.pack(\"<i4\", 0x01020304) == \"\\4\\3\\2\\1\", \"pack\")\n"
    "check(utf8.len(\"na\\u{EF}ve\") == 5 and utf8.char(0x263A) == \"\\u{263A}\", \"utf8\")\n"
    "-- tables, sort, closures\n"
    "local t = {}\n"
    "for i = 1, 1000 do t[i] = (i * 7919) % 1000 end\n"
    "table.sort(t)\n"
    "local sorted = true\n"
    "for i = 2, #t do if t[i - 1] > t[i] then sorted = false end end\n"
    "check(sorted and t[1] == 0 and t[1000] == 999, \"sort\")\n"
    "check(table.concat({1, 2, 3}, \",\") == \"1,2,3\", \"concat\")\n"
    "local function counter() local c = 0; return function() c = c + 1; return c end end\n"
    "local c1 = counter(); c1(); c1()\n"
    "check(c1() == 3, \"closure\")\n"
    "-- coroutines\n"
    "local co = coroutine.wrap(function(a) local b = coroutine.yield(a + 1); return b * 2 end)\n"
    "check(co(1) == 2 and co(10) == 20, \"coroutine\")\n"
    "-- errors (setjmp/longjmp underneath), and the stack overflowing safely\n"
    "local ok, err = pcall(error, {code = 42})\n"
    "check(not ok and err.code == 42, \"pcall\")\n"
    "local function deep(k) return 1 + deep(k + 1) end\n"
    "ok, err = pcall(deep, 1)\n"
    "check(not ok and tostring(err):find(\"stack overflow\") ~= nil, \"stack overflow caught\")\n"
    "-- memory: allocate and collect a lot\n"
    "local big = {}\n"
    "for i = 1, 200000 do big[i] = { i, tostring(i) } end\n"
    "check(#big == 200000 and big[123456][2] == \"123456\", \"allocate\")\n"
    "big = nil\n"
    "collectgarbage()\n"
    "check(collectgarbage(\"count\") < 10000, \"collect\")\n"
    "-- files: io on /tmp (open, write, seek, lines, rename, remove, tmpname)\n"
    "local path = \"/tmp/lua-check.txt\"\n"
    "local f = assert(io.open(path, \"w\"))\n"
    "for i = 1, 100 do f:write(\"line \", i, \"\\n\") end\n"
    "f:close()\n"
    "f = assert(io.open(path, \"r\"))\n"
    "local count = 0\n"
    "for line in f:lines() do count = count + 1 end\n"
    "check(count == 100, \"lines\")\n"
    "check(f:seek(\"set\", 5) == 5 and f:read(\"l\") == \"1\", \"seek\")\n"
    "check(f:seek(\"end\") == 792, \"size\")\n"
    "f:close()\n"
    "check(os.rename(path, path .. \".2\") and io.open(path) == nil, \"rename\")\n"
    "check(os.remove(path .. \".2\") and not os.remove(path .. \".2\"), \"remove\")\n"
    "local tmp = os.tmpname()\n"
    "check(tmp:sub(1, 5) == \"/tmp/\" and os.remove(tmp), \"tmpname\")\n"
    "local nf, msg = io.open(\"/no/such/file\")\n"
    "check(nf == nil and msg:find(\"No such file\") ~= nil, \"strerror\")\n"
    "-- time and environment\n"
    "check(os.time() > 1700000000 and os.clock() >= 0, \"time\")\n"
    "check(os.date(\"!%Y-%m-%d %H:%M:%S\", 86400 * 365) == \"1971-01-01 00:00:00\", \"date\")\n"
    "check(os.time({year = 2000, month = 1, day = 1, hour = 12}) > 0, \"mktime\")\n"
    "check(os.getenv(\"NO_SUCH_VARIABLE\") == nil, \"getenv\")\n"
    "-- load and string.dump: the compiler at run time\n"
    "local fn = load(\"return function(x) return x * x end\")()\n"
    "check(fn(12) == 144, \"load\")\n"
    "check(load(string.dump(fn))(9) == 81, \"dump\")\n"
    "print(string.format(\"lua: %d checks\", n))\n"
    "print(\"lua: all checks passed\")\n";

KTEST(lua_built_unchanged_with_musl_runs_a_script)
{
    const char *path = "/tmp/lua-check.lua";
    struct vfs_file *file = NULL;
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file), 0);
    if (file == NULL)
        return;
    KCHECK_EQ(vfs_write(file, lua_script, sizeof lua_script - 1), (long)(sizeof lua_script - 1));
    vfs_close(file);
    const char *argv[] = { "lua", path, "kovalen" };
    run_checks(ktest_ctx, "lua", argv, 3);
    vfs_unlink(path);
}

/* zlib's minigzip, built unchanged (docs/MUSL.md section 8.4). It packs a
 * file into FILE.gz and removes FILE, then unpacks it back, byte for byte;
 * and it opens a .gz the build machine's gzip made (Python's gzip module,
 * the same format), so what Kovalen packs and what it reads are real gzip. */
static const uint8_t host_gz[] = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xff, 0xf3, 0x4d, 0x4c, 0x49,
    0x55, 0x48, 0xaa, 0x54, 0x48, 0xaf, 0xca, 0x2c, 0x50, 0xc8, 0xcf, 0x53, 0x28, 0xc9,
    0x00, 0x72, 0x4b, 0x33, 0x73, 0x52, 0x14, 0x72, 0x13, 0x93, 0x33, 0x32, 0xf3, 0x52,
    0xad, 0x14, 0xbc, 0xf3, 0xcb, 0x12, 0x73, 0x52, 0xf3, 0x14, 0x8a, 0x52, 0x13, 0x53,
    0x8a, 0x15, 0x32, 0x4b, 0xf4, 0xb8, 0x7c, 0x47, 0x35, 0x8d, 0x6a, 0x1a, 0xd5, 0x34,
    0x52, 0x34, 0x01, 0x00, 0x12, 0x6a, 0x8d, 0xc3, 0x24, 0x04, 0x00, 0x00,
};
static const char host_line[] = "Made by gzip on the build machine: Kovalen reads it.\n";

static bool write_whole(const char *path, const void *data, size_t size)
{
    struct vfs_file *file = NULL;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file) < 0)
        return false;
    bool ok = vfs_write(file, data, size) == (long)size;
    vfs_close(file);
    return ok;
}

KTEST(minigzip_built_unchanged_with_musl_packs_and_unpacks_gzip)
{
    struct cred root = CRED_ROOT;
    struct file_info info;

    /* 1. Pack and unpack 200 KB: text that compresses, and bytes that don't. */
    const size_t size = 200 * 1024;
    uint8_t *data = kmalloc(size);
    KCHECK(data != NULL);
    if (data == NULL)
        return;
    uint32_t x = 12345;
    for (size_t i = 0; i < size; i++) {
        x = x * 1103515245u + 12345u;
        data[i] = i < size / 2 ? (uint8_t)("Kovalen packs this. "[i % 20]) : (uint8_t)(x >> 24);
    }
    KCHECK(write_whole("/tmp/mgz-test.bin", data, size));
    const char *pack[] = { "minigzip", "-9", "/tmp/mgz-test.bin" };
    KCHECK_EQ(run(pack, 3, root, false), 0);
    KCHECK(vfs_stat("/tmp/mgz-test.bin", &info) < 0);        /* removed, as gzip does */
    void *gz = NULL;
    size_t gz_size = 0;
    KCHECK_EQ(vfs_read_whole("/tmp/mgz-test.bin.gz", 1 << 20, &gz, &gz_size), 0);
    if (gz != NULL) {
        KCHECK(gz_size > 18 && ((uint8_t *)gz)[0] == 0x1f && ((uint8_t *)gz)[1] == 0x8b);
        KCHECK(gz_size < size * 6 / 10);                      /* the text half shrank */
        kfree(gz);
    }
    const char *unpack[] = { "minigzip", "-d", "/tmp/mgz-test.bin.gz" };
    KCHECK_EQ(run(unpack, 3, root, false), 0);
    KCHECK(vfs_stat("/tmp/mgz-test.bin.gz", &info) < 0);
    void *back = NULL;
    size_t back_size = 0;
    KCHECK_EQ(vfs_read_whole("/tmp/mgz-test.bin", 1 << 20, &back, &back_size), 0);
    KCHECK_EQ(back_size, size);
    KCHECK(back != NULL && back_size == size && memcmp(back, data, size) == 0);
    kfree(back);
    kfree(data);
    vfs_unlink("/tmp/mgz-test.bin");

    /* 2. A .gz from another gzip. */
    KCHECK(write_whole("/tmp/mgz-host.txt.gz", host_gz, sizeof host_gz));
    const char *open_host[] = { "minigzip", "-d", "/tmp/mgz-host.txt.gz" };
    KCHECK_EQ(run(open_host, 3, root, false), 0);
    void *text = NULL;
    size_t text_size = 0;
    KCHECK_EQ(vfs_read_whole("/tmp/mgz-host.txt", 1 << 16, &text, &text_size), 0);
    KCHECK_EQ(text_size, 20 * (sizeof host_line - 1));
    bool same = text != NULL && text_size == 20 * (sizeof host_line - 1);
    for (size_t i = 0; same && i < 20; i++)
        same = memcmp((char *)text + i * (sizeof host_line - 1), host_line,
                      sizeof host_line - 1) == 0;
    KCHECK(same);
    kfree(text);
    vfs_unlink("/tmp/mgz-host.txt");

    /* 3. A damaged .gz is refused with an error, not a crash. */
    uint8_t bad[sizeof host_gz];
    memcpy(bad, host_gz, sizeof bad);
    bad[20] ^= 0x55;
    bad[sizeof bad - 6] ^= 0xff;                              /* and the CRC */
    KCHECK(write_whole("/tmp/mgz-bad.gz", bad, sizeof bad));
    const char *open_bad[] = { "minigzip", "-d", "/tmp/mgz-bad.gz" };
    int code = run(open_bad, 3, root, false);
    KCHECK_EQ(code, 1);                                       /* its error(): exit(1) */
    vfs_unlink("/tmp/mgz-bad.gz");
    vfs_unlink("/tmp/mgz-bad");
}

/* SQLite's own shell, built unchanged (docs/MUSL.md section 8). Three
 * processes on one database file: the first builds it (20 000 rows in a
 * transaction, an index, JSON, math functions, a full-text index); the
 * second opens it again - all there, integrity_check ok - rolls a delete
 * back, switches to WAL (a shared mapping of the -shm file and POSIX
 * locks) and updates in it; the third sees the update and checkpoints.
 * Each script records its checks in a table and says "sqlite3: all checks
 * passed" only if every one held. */
#define SQLITE_DB "/tmp/sqlite-test.db"
#define SQLITE_RESULT \
    "SELECT CASE WHEN (SELECT count(*) FROM c WHERE ok IS NOT 1) = 0\n" \
    "  THEN 'sqlite3: all checks passed'\n" \
    "  ELSE 'sqlite3: FAILED ' || (SELECT group_concat(n) FROM c WHERE ok IS NOT 1) END;\n"

static const char sqlite_first[] =
    "CREATE TEMP TABLE c(n INTEGER, ok);\n"
    "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, v REAL);\n"
    "BEGIN;\n"
    "WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 20000)\n"
    "  INSERT INTO t SELECT i, 'row' || i, i * 0.5 FROM s;\n"
    "COMMIT;\n"
    "CREATE INDEX t_name ON t(name);\n"
    "CREATE VIRTUAL TABLE doc USING fts5(body);\n"
    "INSERT INTO doc VALUES ('Kovalen runs SQLite built with musl'),\n"
    "  ('a quick brown fox'), ('musl is the C library of ported programs');\n"
    "INSERT INTO c VALUES (1, (SELECT count(*) FROM t) = 20000);\n"
    "INSERT INTO c VALUES (2, (SELECT sum(v) FROM t) = 100005000.0);\n"
    "INSERT INTO c VALUES (3, (SELECT id FROM t WHERE name = 'row777') = 777);\n"
    "INSERT INTO c VALUES (4, json_extract('{\"a\":[1,2,{\"b\":\"x\"}]}', '$.a[2].b') = 'x');\n"
    "INSERT INTO c VALUES (5, printf('%.3f', sqrt(2.0)) = '1.414');\n"
    "INSERT INTO c VALUES (6, (SELECT count(*) FROM doc WHERE doc MATCH 'musl') = 2);\n"
    "INSERT INTO c VALUES (7, date('2026-12-09', '+1 month') = '2027-01-09');\n"
    "INSERT INTO c VALUES (8, length(randomblob(16)) = 16 AND randomblob(8) <> randomblob(8));\n"
    "INSERT INTO c VALUES (9, (SELECT count(*) FROM t WHERE id % 2 = 0) = 10000);\n"
    "INSERT INTO c VALUES (10, (SELECT count(*) FROM sqlite_schema WHERE name = 't_name') = 1);\n"
    SQLITE_RESULT;

static const char sqlite_second[] =
    "CREATE TEMP TABLE c(n INTEGER, ok);\n"
    "INSERT INTO c VALUES (11, (SELECT count(*) FROM t) = 20000);\n"
    "INSERT INTO c VALUES (12, (SELECT integrity_check FROM pragma_integrity_check) = 'ok');\n"
    "BEGIN; DELETE FROM t; ROLLBACK;\n"
    "INSERT INTO c VALUES (13, (SELECT count(*) FROM t) = 20000);\n"
    "PRAGMA journal_mode = WAL;\n"
    "INSERT INTO c VALUES (14, (SELECT journal_mode FROM pragma_journal_mode) = 'wal');\n"
    "UPDATE t SET v = 0 WHERE id <= 100;\n"
    "INSERT INTO c VALUES (15, (SELECT sum(v) FROM t) = 100002475.0);\n"
    SQLITE_RESULT;

static const char sqlite_third[] =
    "CREATE TEMP TABLE c(n INTEGER, ok);\n"
    "INSERT INTO c VALUES (16, (SELECT journal_mode FROM pragma_journal_mode) = 'wal');\n"
    "INSERT INTO c VALUES (17, (SELECT sum(v) FROM t) = 100002475.0);\n"
    "INSERT INTO c VALUES (18, (SELECT integrity_check FROM pragma_integrity_check) = 'ok');\n"
    "PRAGMA wal_checkpoint(TRUNCATE);\n"
    "INSERT INTO c VALUES (19, (SELECT count(*) FROM doc WHERE doc MATCH 'kovalen') = 1);\n"
    SQLITE_RESULT;

static void sqlite_run(struct ktest_context *ktest_ctx, const char *script, size_t size)
{
    KCHECK(write_whole("/tmp/sqlite-test.sql", script, size));
    const char *argv[] = { "sqlite3", "-bail", SQLITE_DB, ".read /tmp/sqlite-test.sql" };
    run_checks(ktest_ctx, "sqlite3", argv, 4);
}

KTEST(sqlite3_built_unchanged_with_musl_keeps_a_database)
{
    vfs_unlink(SQLITE_DB);
    sqlite_run(ktest_ctx, sqlite_first, sizeof sqlite_first - 1);
    sqlite_run(ktest_ctx, sqlite_second, sizeof sqlite_second - 1);
    sqlite_run(ktest_ctx, sqlite_third, sizeof sqlite_third - 1);
    vfs_unlink("/tmp/sqlite-test.sql");
    vfs_unlink(SQLITE_DB "-wal");
    vfs_unlink(SQLITE_DB "-shm");
    vfs_unlink(SQLITE_DB);
}

/* ------------------------------------------- the console's modes -- */

/*
 * muslterm (user/musl/tests/muslterm.c) on the screen's console, in the
 * foreground, its output in OUT: keys are injected as the keyboard would
 * report them (input_report_key, as input_test.c does) when it says it
 * is ready for them. termios through musl's layer, the kernel's modes
 * (proc/console_mode.h), and the mode put back when it ends or crashes.
 * The echo itself is checked in console_mode_test.c and by termtest
 * (where the output can be read).
 */
static void key_tap(uint16_t key)
{
    input_report_key(key, true);
    input_report_key(key, false);
}

static void key_ctrl(uint16_t key)
{
    input_report_key(KEY_LEFT_CTRL, true);
    key_tap(key);
    input_report_key(KEY_LEFT_CTRL, false);
}

static void key_type(const char *text)
{
    for (; *text != '\0'; text++) {
        char c = *text;
        if (c >= 'a' && c <= 'z')
            key_tap((uint16_t)(KEY_A + (c - 'a')));
        else if (c >= '1' && c <= '9')
            key_tap((uint16_t)(KEY_1 + (c - '1')));
        else if (c == ' ')
            key_tap(KEY_SPACE);
        else if (c == '\n')
            key_tap(KEY_ENTER);
    }
}

/* Wait (at most 15 s) until OUT holds "muslterm: <step>". */
static bool wait_for_step(const char *step)
{
    char needle[96];
    ksnprintf(needle, sizeof needle, "muslterm: %s\n", step);
    uint64_t until = timer_uptime_ms() + 15000;
    while (timer_uptime_ms() < until) {
        void *data = NULL;
        size_t size = 0;
        bool found = false;
        if (vfs_read_whole(OUT, 1 << 16, &data, &size) == 0 && data != NULL)
            found = find_in(data, size, needle) != NULL;
        kfree(data);
        if (found)
            return true;
        thread_sleep_ms(20);
    }
    return false;
}

/* muslterm `what` started in the foreground; NULL if it could not be. */
static struct process *start_muslterm(const char *what)
{
    struct vfs_file *log = NULL;
    if (vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log) < 0)
        return NULL;
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;       /* its standard input stays the console */
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    const char *argv[] = { "muslterm", what };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    int err = process_spawn_with("muslterm", argv, 2, NULL, "/", SPAWN_FOREGROUND, &user,
                                 &std, &p);
    vfs_close(log);
    return err < 0 ? NULL : p;
}

/* Its exit code (killed after 15 s: -99999); prints its output if
 * `expected` is not what came (CRASHED: any crash), or `passed` is not
 * in it (then -99998). */
#define CRASHED (-1)
static int end_muslterm(struct process *p, int expected, const char *passed)
{
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(15000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    process_set_foreground(0);
    void *data = NULL;
    size_t size = 0;
    vfs_read_whole(OUT, 1 << 16, &data, &size);
    bool said = passed == NULL || (data != NULL && find_in(data, size, passed) != NULL);
    bool as_expected = expected == CRASHED ? code < 0 && code != -99999 : code == expected;
    if (!as_expected || !said) {
        char text[1024] = { 0 };
        if (data != NULL)
            memcpy(text, data, size < sizeof text - 1 ? size : sizeof text - 1);
        kprintf("muslterm (exit %d) said:\n%s\n", code, text);
    }
    kfree(data);
    vfs_unlink(OUT);
    return said ? code : -99998;
}

/* The screen's console is back to the default, nothing kept: keys as
 * typed, and Ctrl+C an interrupt again. */
static bool console_is_default(void)
{
    struct console_mode mode;
    console_mode_get(console_state_of(NULL), &mode);
    if (mode.flags != CONSOLE_MODE_DEFAULT || mode.min != 1 || mode.time != 0 ||
        mode.depth != 0)
        return false;
    uint64_t interrupts = tty_interrupt_count();
    key_ctrl(KEY_C);
    char c;
    bool no_byte = tty_read_until(&c, 1, false, timer_deadline_ms(0)) == 0;
    return tty_interrupt_count() == interrupts + 1 && no_byte;
}

KTEST(musl_raw_mode_reads_single_bytes_and_the_console_mode_comes_back)
{
    input_reset_state();
    console_mode_reset(console_state_of(NULL));
    tty_discard_input();
    uint64_t interrupts = tty_interrupt_count();

    struct process *p = start_muslterm("raw");
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_step("type a"));
    /* Raw, set by the program: no line mode, no echo, no signals. */
    KCHECK_EQ(console_mode_flags(console_state_of(NULL)), CONSOLE_ENTER_CR);
    key_type("a");
    KCHECK(wait_for_step("type up"));
    key_tap(KEY_UP);
    KCHECK(wait_for_step("type ctrl-c"));
    key_ctrl(KEY_C);
    KCHECK(wait_for_step("type enter"));
    key_tap(KEY_ENTER);
    KCHECK(wait_for_step("type b"));
    key_type("b");
    KCHECK_EQ(end_muslterm(p, 0, "muslterm: raw passed\n"), 0);
    KCHECK_EQ(tty_interrupt_count(), interrupts);   /* Ctrl+C was a byte */
    /* It ended in raw mode: the kernel put the default back. */
    KCHECK(console_is_default());

    /* Crashing in raw mode: put back all the same. */
    p = start_muslterm("crash");
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_step("raw, crashing"));
    int code = end_muslterm(p, CRASHED, NULL);
    KCHECK(code < 0 && code != -99999);
    KCHECK(console_is_default());
    input_reset_state();
    tty_discard_input();
}

KTEST(musl_no_echo_and_line_modes_read_lines_and_the_mode_comes_back)
{
    input_reset_state();
    console_mode_reset(console_state_of(NULL));
    tty_discard_input();

    /* No echo, still lines: a password. */
    struct process *p = start_muslterm("secret");
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_step("password?"));
    KCHECK_EQ(console_mode_flags(console_state_of(NULL)), CONSOLE_LINE_MODE | CONSOLE_SIGNALS);
    key_type("hunter2\n");
    KCHECK_EQ(end_muslterm(p, 0, "muslterm: secret passed\n"), 0);
    KCHECK(console_is_default());

    /* A Linux program's default: line mode with echo, set by musl at its
     * first read; edited with Backspace (an arrow is left out); Ctrl+D. */
    p = start_muslterm("line");
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_step("name?"));
    key_type("hellp");
    key_tap(KEY_BACKSPACE);
    key_type("o wo");
    key_tap(KEY_LEFT);
    key_type("rld\n");
    KCHECK(wait_for_step("type ctrl-d"));
    KCHECK_EQ(console_mode_flags(console_state_of(NULL)),
              CONSOLE_LINE_MODE | CONSOLE_ECHO | CONSOLE_SIGNALS);
    key_ctrl(KEY_D);
    KCHECK_EQ(end_muslterm(p, 0, "muslterm: line passed\n"), 0);
    KCHECK(console_is_default());
    input_reset_state();
    tty_discard_input();
}
