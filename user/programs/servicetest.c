/*
 * servicetest - the kernel mechanisms service management is built on
 * (abi/process.h, docs/SERVICES.md sections 2 and 3), from user mode.
 *
 *   servicetest user    as an ordinary program (root or not): process
 *                       handles, PROCESS_SPAWN and its permission rules,
 *                       groups, SYS_WAIT with pid -1, and every process 1
 *                       call refused
 *   servicetest init    as process 1 (the kernel test starts it with
 *                       SPAWN_INIT): SYS_INIT, the "init" port, orphans
 *                       adopted and collected with pid -1, SIGCHLD for
 *                       them, the flags only process 1 may use
 *
 * Exit code = failed checks (0: all passed). Its helpers:
 *   orphans N   start `servicetest exit-later CODE` N times (codes 40,
 *               41, ...), then exit 0 at once: the children are orphans
 *   exit-later CODE   sleep 300 ms, exit CODE
 *   cwd PATH    exit 0 if the working folder is PATH, else 1
 */
#include "kovalen.h"
#include "abi/netservice.h"
#include "abi/accountservice.h"
#include "abi/security.h"
#include "abi/volume.h"

static int failures;

#define CHECK(cond, ...) do {                                           \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            printf("servicetest FAILED (line %d): ", __LINE__);         \
            printf(__VA_ARGS__);                                        \
            printf("\n");                                               \
        }                                                               \
    } while (0)

static bool is_root(void)
{
    struct account_entry me;
    return identity(&me) == 0 && me.uid == 0;
}

/* A PROCESS_SPAWN request for `argv` with every standard handle
 * inherited, the caller's account and folder. */
static struct process_spawn request_for(const char *const *argv, size_t argc, uint32_t flags)
{
    struct process_spawn r = {
        .program = (uint64_t)(uintptr_t)argv[0], .argv = (uint64_t)(uintptr_t)argv,
        .argc = argc, .cwd = 0,
        .std = { PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT },
        .flags = flags, .uid = PROCESS_SPAWN_SAME_ACCOUNT, .gid = PROCESS_SPAWN_SAME_ACCOUNT,
    };
    return r;
}

/* Wait until a process handle is readable (its process ended): true, or
 * false after `timeout_ms`. */
static bool wait_ended(int handle, uint64_t timeout_ms)
{
    struct handle_wait item = { .handle = handle, .wanted = HANDLE_READABLE };
    long n = handle_wait(&item, 1, timeout_ms);
    return n == 1 && (item.ready & HANDLE_READABLE);
}

/* ------------------------------------------------------- as anyone -- */

static void test_spawn_and_handle(void)
{
    const char *argv[] = { "servicetest", "exit-later", "17" };
    struct process_spawn r = request_for(argv, 3, PROCESS_SPAWN_NEW_GROUP);
    struct process_spawned out;
    memset(&out, 0xff, sizeof out);
    int64_t pid = process_spawn(&r, &out);
    CHECK(pid > 0, "spawn: %s", error_name((int)-pid));
    if (pid <= 0)
        return;
    CHECK(out.pid == pid && out.group == pid && out.handle >= 0 && out.reserved == 0,
          "spawned: pid %ld group %ld handle %d", (long)out.pid, (long)out.group, out.handle);

    /* Running: not readable, status RUNNING, our child, its own group. */
    struct process_status st;
    CHECK(process_status(out.handle, &st) == 0, "status");
    CHECK(st.state == PROCESS_STATUS_RUNNING && st.pid == pid && st.group == pid &&
          st.parent_pid == getpid() && st.end_ms == 0 && st.start_ms > 0,
          "running status: state %u parent %ld", st.state, (long)st.parent_pid);
    struct handle_wait item = { .handle = out.handle, .wanted = HANDLE_READABLE };
    CHECK(handle_wait(&item, 1, 0) == 0, "readable while running");
    int code = -1;
    CHECK(wait_any(&code, WAIT_NO_HANG) == -EAGAIN, "wait_any NO_HANG while it runs");

    /* Ended: readable; the exit code, before and after collecting it. */
    CHECK(wait_ended(out.handle, 5000), "the handle never became readable");
    CHECK(process_status(out.handle, &st) == 0 && st.state == PROCESS_STATUS_ENDED &&
          st.exit_code == 17 && st.end_ms >= st.start_ms,
          "ended status: state %u code %d", st.state, st.exit_code);
    CHECK(wait_any(&code, 0) == pid && code == 17, "wait_any collects it (code %d)", code);
    CHECK(process_status(out.handle, &st) == 0 && st.state == PROCESS_STATUS_ENDED &&
          st.exit_code == 17 && st.parent_pid == 0,
          "status after collecting: state %u code %d parent %ld", st.state, st.exit_code,
          (long)st.parent_pid);
    CHECK(wait_any(&code, 0) == -ECHILD, "wait_any with no children");
    CHECK(wait_any(&code, WAIT_NO_HANG) == -ECHILD, "wait_any NO_HANG with no children");
    /* Collected: it can't be opened again, but the open handle lives on. */
    CHECK(process_open(pid) == -ESRCH, "opening a collected process");
    CHECK(handle_close(out.handle) == 0, "close the handle");
    CHECK(process_status(out.handle, &st) == -EBADF, "status of a closed handle");

    /* Inheriting the group: without NEW_GROUP the child is in ours. */
    const char *quick[] = { "servicetest", "exit-later", "0" };
    r = request_for(quick, 3, 0);
    pid = process_spawn(&r, &out);
    CHECK(pid > 0, "spawn in our group: %s", error_name((int)-pid));
    if (pid > 0) {
        CHECK(process_status(out.handle, &st) == 0 && st.group != pid,
              "a child without NEW_GROUP got its own group");
        CHECK(wait_ended(out.handle, 5000), "the second child never ended");
        CHECK(wait_child(pid, &code) == pid && code == 0, "wait(pid) still works");
        handle_close(out.handle);
    }
}

static void test_open_rules(void)
{
    CHECK(process_open(0) == -ESRCH, "open pid 0");
    CHECK(process_open(-5) == -ESRCH, "open pid -5");
    CHECK(process_open(1000000) == -ESRCH, "open a pid that never was");
    /* Itself: it is its own ancestor. */
    int self = process_open(getpid());
    CHECK(self >= 0, "open itself: %s", error_name(-self));
    if (self >= 0) {
        struct process_status st;
        CHECK(process_status(self, &st) == 0 && st.pid == getpid() &&
              st.state == PROCESS_STATUS_RUNNING, "own status");
        handle_close(self);
    }
    /* The process that started us is not ours to watch - unless we are
     * root. */
    struct process_status st;
    int me = process_open(getpid());
    if (me >= 0 && process_status(me, &st) == 0 && st.parent_pid > 0) {
        int parent = process_open(st.parent_pid);
        if (is_root())
            CHECK(parent >= 0, "root opening any process: %s", error_name(-parent));
        else
            CHECK(parent == -EPERM, "opening a process that is not ours: %d", parent);
        if (parent >= 0)
            handle_close(parent);
    }
    if (me >= 0)
        handle_close(me);
    /* A handle of another kind is not a process handle. */
    int port = port_create();
    CHECK(process_status(port, &st) == -EBADF, "status of a port handle");
    handle_close(port);
}

static void test_spawn_rules(void)
{
    const char *argv[] = { "servicetest", "exit-later", "0" };
    struct process_spawned out;
    struct process_spawn r;

    r = request_for(argv, 3, ~PROCESS_SPAWN_ALL_FLAGS & (PROCESS_SPAWN_ALL_FLAGS + 1u));
    /* ^ the lowest bit no flag has */
    CHECK(process_spawn(&r, &out) == -EINVAL, "unknown flag");
    r = request_for(argv, 3, PROCESS_SPAWN_PROTECTED);
    CHECK(process_spawn(&r, &out) == -EPERM, "PROTECTED from an ordinary program");
    r = request_for(argv, 3, PROCESS_SPAWN_SESSION_MANAGER);
    CHECK(process_spawn(&r, &out) == -EPERM, "SESSION_MANAGER from an ordinary program");
    r = request_for(argv, 3, PROCESS_SPAWN_FOREGROUND);
    CHECK(process_spawn(&r, &out) == -EPERM, "FOREGROUND from an ordinary program");
    r = request_for(argv, 3, PROCESS_SPAWN_NET_SERVICE);
    CHECK(process_spawn(&r, &out) == -EPERM, "NET_SERVICE from an ordinary program");
    /* And the network service's operations: not for an ordinary program,
     * root's included (abi/netservice.h). */
    CHECK(syscall1(SYS_NET, NET_SVC_ATTACH) == -EPERM, "NET_SVC_ATTACH");
    struct net_svc_event event;
    CHECK(syscall3(SYS_NET, NET_SVC_WAIT, &event, 0) == -EPERM, "NET_SVC_WAIT");
    struct net_svc_address address = { 0 };
    CHECK(syscall2(SYS_NET, NET_SVC_ADDRESS, &address) == -EPERM, "NET_SVC_ADDRESS");
    CHECK(syscall4(SYS_NET, NET_SVC_EAPOL_SEND, 1, &event, 100) == -EPERM, "NET_SVC_EAPOL_SEND");
    r = request_for(argv, 3, PROCESS_SPAWN_ACCOUNT_SERVICE);
    CHECK(process_spawn(&r, &out) == -EPERM, "ACCOUNT_SERVICE from an ordinary program");
    /* The account service's operations: only accountk (abi/accountservice.h),
     * root's programs included - a program that could answer password
     * checks could log anyone in. */
    struct account_svc_boot boot;
    CHECK(syscall2(SYS_SECURITY, ACCOUNT_SVC_ATTACH, &boot) == -EPERM, "ACCOUNT_SVC_ATTACH");
    struct account_svc_request request;
    CHECK(syscall3(SYS_SECURITY, ACCOUNT_SVC_WAIT, &request, 0) == -EPERM, "ACCOUNT_SVC_WAIT");
    struct account_svc_answer answer = { .id = 1 };
    CHECK(syscall2(SYS_SECURITY, ACCOUNT_SVC_ANSWER, &answer) == -EPERM, "ACCOUNT_SVC_ANSWER");
    struct account_svc_entry entry = { .name = "root" };
    CHECK(syscall3(SYS_SECURITY, ACCOUNT_SVC_PUBLISH, &entry, 1) == -EPERM, "ACCOUNT_SVC_PUBLISH");
    char file[16];
    CHECK(syscall3(SYS_SECURITY, ACCOUNT_SVC_STORE_READ, file, sizeof file) == -EPERM,
          "ACCOUNT_SVC_STORE_READ");
    CHECK(syscall3(SYS_SECURITY, ACCOUNT_SVC_STORE_REPLACE, file, sizeof file) == -EPERM,
          "ACCOUNT_SVC_STORE_REPLACE");
    CHECK(syscall3(SYS_SECURITY, ACCOUNT_SVC_KEEP, file, 16) == -EPERM, "ACCOUNT_SVC_KEEP");
    CHECK(syscall3(SYS_SECURITY, ACCOUNT_SVC_RECALL, file, sizeof file) == -EPERM,
          "ACCOUNT_SVC_RECALL");
    r = request_for(argv, 3, PROCESS_SPAWN_DISK_SERVICE);
    CHECK(process_spawn(&r, &out) == -EPERM, "DISK_SERVICE from an ordinary program");
    CHECK(syscall1(SYS_VOLUME, DISK_SVC_ATTACH) == -EPERM, "DISK_SVC_ATTACH");
    CHECK(syscall2(SYS_VOLUME, DISK_SVC_WAIT, 0) == -EPERM, "DISK_SVC_WAIT");
    struct disk_svc_mount mount = { .device = "usb0", .plug = 1, .place = "" };
    CHECK(syscall3(SYS_VOLUME, DISK_SVC_MOUNT, &mount, file) == -EPERM, "DISK_SVC_MOUNT");
    CHECK(syscall3(SYS_VOLUME, DISK_SVC_RULES, file, sizeof file) == -EPERM, "DISK_SVC_RULES");
    struct disk_svc_identity id = { .device = "usb0", .plug = 1 };
    CHECK(syscall3(SYS_VOLUME, DISK_SVC_IDENTITY, &id, 0) == -EPERM, "DISK_SVC_IDENTITY");
    r = request_for(argv, 3, 0);
    r.uid = 0;
    CHECK(process_spawn(&r, &out) == -EINVAL, "a uid without a gid");
    r = request_for(argv, 3, 0);
    CHECK(process_spawn((const struct process_spawn *)8, &out) == -EFAULT, "bad request");
    CHECK(process_spawn(&r, (struct process_spawned *)8) == -EFAULT, "bad answer pointer");
    const char *missing[] = { "no-such-program" };
    r = request_for(missing, 1, 0);
    CHECK(process_spawn(&r, &out) == -ENOENT, "a program that doesn't exist");

    /* Another account: root's choice only. */
    struct account_entry me;
    identity(&me);
    r = request_for(argv, 3, 0);
    r.uid = me.uid == 0 ? 1000 : 0;
    r.gid = me.uid == 0 ? 1000 : 0;
    int64_t pid = process_spawn(&r, &out);
    if (me.uid == 0) {
        CHECK(pid > 0, "root starting a program as uid 1000: %s", error_name((int)-pid));
        if (pid > 0) {
            struct process_status st;
            CHECK(process_status(out.handle, &st) == 0 && st.uid == 1000 && st.gid == 1000,
                  "it runs as uid %u gid %u", st.uid, st.gid);
            int code;
            CHECK(wait_child(pid, &code) == pid && code == 0, "collect it");
            handle_close(out.handle);
        }
    } else {
        CHECK(pid == -EPERM, "a user starting a program as root: %ld", (long)pid);
    }
    /* Its own account spelled out is fine for anyone. */
    r = request_for(argv, 3, 0);
    r.uid = me.uid;
    r.gid = me.gid;
    pid = process_spawn(&r, &out);
    CHECK(pid > 0, "own account spelled out: %s", error_name((int)-pid));
    if (pid > 0) {
        int code;
        wait_child(pid, &code);
        handle_close(out.handle);
    }

    /* The working folder. */
    const char *cwd_argv[] = { "servicetest", "cwd", "/tmp" };
    r = request_for(cwd_argv, 3, 0);
    r.cwd = (uint64_t)(uintptr_t)"/tmp";
    pid = process_spawn(&r, &out);
    CHECK(pid > 0, "spawn in /tmp: %s", error_name((int)-pid));
    if (pid > 0) {
        int code = -1;
        CHECK(wait_child(pid, &code) == pid && code == 0, "it did not start in /tmp (%d)", code);
        handle_close(out.handle);
    }
    r.cwd = (uint64_t)(uintptr_t)"/no/such/folder";
    CHECK(process_spawn(&r, &out) == -ENOENT, "a folder that doesn't exist");
    r.cwd = (uint64_t)(uintptr_t)"/bin/hello";
    CHECK(process_spawn(&r, &out) == -ENOTDIR, "a file as the folder");
    int code;
    CHECK(wait_any(&code, WAIT_NO_HANG) == -ECHILD, "a refused spawn left a child");
}

static void test_groups(void)
{
    const char *argv[] = { "spin", "sleep" };
    struct process_spawn r = request_for(argv, 2, PROCESS_SPAWN_NEW_GROUP);
    struct process_spawned out;
    int64_t pid = process_spawn(&r, &out);
    CHECK(pid > 0, "spawn spin: %s", error_name((int)-pid));
    if (pid <= 0)
        return;
    if (!is_root()) {
        CHECK(process_group_count(pid) == -EPERM, "group count as a user");
        CHECK(process_group_signal(pid, SIGTERM) == -EPERM, "group signal as a user");
        CHECK(kill(pid) == 0, "kill our own child");
    } else {
        CHECK(process_group_count(pid) == 1, "count %ld", process_group_count(pid));
        CHECK(process_group_count(0) == -EINVAL, "group 0");
        CHECK(process_group_signal(pid, 99) == -EINVAL, "signal 99");
        CHECK(process_group_signal(pid, 0) == 1, "signal 0 reaches the member");
        CHECK(process_group_count(pid) == 1, "signal 0 ended it");
        CHECK(process_group_signal(pid, SIGTERM) == 1, "SIGTERM to the group");
    }
    CHECK(wait_ended(out.handle, 5000), "the group did not end");
    struct process_status st;
    CHECK(process_status(out.handle, &st) == 0 && st.state == PROCESS_STATUS_ENDED,
          "ended");
    if (is_root()) {
        CHECK(st.ended_by == getpid(), "ended_by %ld", (long)st.ended_by);
        CHECK(process_group_count(pid) == 0, "count after the end %ld",
              process_group_count(pid));
        CHECK(process_group_signal(pid, SIGTERM) == 0, "signal to an empty group");
    }
    int code;
    CHECK(wait_any(&code, 0) == pid, "collect spin");
    handle_close(out.handle);
}

static void test_init_calls_refused(void)
{
    char buffer[64];
    CHECK(init_log(INIT_LOG_INFO, "servicetest: must not appear") == -EPERM, "INIT_LOG");
    CHECK(init_power(POWER_OFF) == -EPERM, "INIT_POWER");
    CHECK(init_boot_options(buffer, sizeof buffer) == -EPERM, "INIT_BOOT_OPTIONS");
    CHECK(syscall2(SYS_INIT, 99, 0) == -EPERM, "an unknown SYS_INIT op");
    CHECK(syscall2(SYS_PROCESS, 99, 0) == -EINVAL, "an unknown SYS_PROCESS op");
    int port = port_create();
    CHECK(port_publish(port, "init") == -EPERM, "publishing \"init\"");
    handle_close(port);
}

static int run_user(void)
{
    test_spawn_and_handle();
    test_open_rules();
    test_spawn_rules();
    test_groups();
    test_init_calls_refused();
    return failures;
}

/* ----------------------------------------------------- as process 1 -- */

static volatile int child_signals;

static void on_child(int sig, struct signal_info *info, struct signal_context *context)
{
    (void)info; (void)context;
    if (sig == SIGCHLD)
        child_signals++;
}

static void test_init_calls(void)
{
    CHECK(init_log(INIT_LOG_INFO, "servicetest: process 1 writes to the kernel log") == 0,
          "INIT_LOG");
    CHECK(init_log(INIT_LOG_WARN, "servicetest: line\nwith\x1b[31m controls") == 0,
          "INIT_LOG with control characters");
    CHECK(init_log(7, "x") == -EINVAL, "INIT_LOG level 7");
    CHECK(syscall4(SYS_INIT, INIT_LOG, INIT_LOG_INFO, "x", 0) == -EINVAL, "an empty line");
    char long_line[INIT_LOG_LINE_MAX + 2];
    memset(long_line, 'x', sizeof long_line - 1);
    long_line[sizeof long_line - 1] = '\0';
    CHECK(init_log(INIT_LOG_INFO, long_line) == -EINVAL, "a line that is too long");
    CHECK(syscall4(SYS_INIT, INIT_LOG, INIT_LOG_INFO, 8, 4) == -EFAULT, "a bad line pointer");
    CHECK(init_power(77) == -EINVAL, "INIT_POWER 77");
    /* K462: the rest of SYS_INIT's refusals, as process 1. None of them
     * reaches the action (a power request, the rescue console). */
    CHECK(syscall2(SYS_INIT, 0, 0) == -EINVAL, "SYS_INIT operation 0");
    CHECK(syscall2(SYS_INIT, 99, 0) == -EINVAL, "an unknown SYS_INIT op as process 1");
    CHECK(syscall2(SYS_INIT, INIT_POWER, ((uint64_t)1 << 32) | POWER_OFF) == -EINVAL,
          "INIT_POWER with high bits set");
    CHECK(syscall3(SYS_INIT, INIT_RESCUE, "why", 0) == -EINVAL, "INIT_RESCUE with no reason");
    CHECK(syscall3(SYS_INIT, INIT_RESCUE, "why", INIT_RESCUE_REASON_MAX + 1) == -EINVAL,
          "INIT_RESCUE with a reason too long");
    CHECK(syscall3(SYS_INIT, INIT_RESCUE, 8, 3) == -EFAULT, "INIT_RESCUE's reason in page 0");

    char options[512];
    long length = init_boot_options(options, sizeof options);
    CHECK(length >= 0 && (size_t)length == strlen(options), "boot options: %ld", length);
    /* The test kernel was booted with "selftest". */
    CHECK(length >= 0 && strstr(options, "selftest") != NULL, "boot options '%s'", options);
    char tiny[2];
    if (length >= 2)
        CHECK(init_boot_options(tiny, sizeof tiny) == -ERANGE, "boot options into 2 bytes");
    CHECK(init_boot_options((char *)8, sizeof options) == -EFAULT, "bad boot options buffer");

    int port = port_create();
    CHECK(port_publish(port, "init") == 0, "process 1 publishing \"init\"");
    int found = port_lookup("init");
    CHECK(found >= 0, "looking \"init\" up");
    if (found >= 0)
        handle_close(found);
    handle_close(port);
}

static void test_orphans(void)
{
    child_signals = 0;
    CHECK(signal_handle(SIGCHLD, on_child, 0) == 0, "SIGCHLD handler");
    const char *argv[] = { "servicetest", "orphans", "3" };
    int64_t maker = spawn("servicetest", argv, 3);
    CHECK(maker > 0, "spawn the orphan maker: %s", error_name((int)-maker));
    if (maker <= 0)
        return;
    /* Four children end: the maker, then its three orphans - which are
     * ours by then, and collected with pid -1 like our own. */
    bool seen[3] = { false, false, false };
    bool maker_seen = false;
    uint64_t deadline = uptime_ms() + 10000;
    int collected = 0;
    while (collected < 4 && uptime_ms() < deadline) {
        int code = -1;
        int64_t pid = wait_any(&code, 0);
        if (pid == -EINTR)
            continue;                   /* the SIGCHLD handler ran */
        CHECK(pid > 0, "wait_any: %s", error_name((int)-pid));
        if (pid <= 0)
            break;
        collected++;
        if (pid == maker) {
            CHECK(code == 0, "the maker's code %d", code);
            maker_seen = true;
        } else if (code >= 40 && code <= 42) {
            seen[code - 40] = true;
        } else {
            CHECK(false, "an unexpected child %ld (code %d)", (long)pid, code);
        }
    }
    CHECK(maker_seen && seen[0] && seen[1] && seen[2],
          "collected: maker %d, orphans %d %d %d", maker_seen, seen[0], seen[1], seen[2]);
    int code;
    CHECK(wait_any(&code, WAIT_NO_HANG) == -ECHILD, "children left over");
    CHECK(child_signals >= 1, "SIGCHLD ran %d times", child_signals);
    signal_default(SIGCHLD);
}

static void test_init_flags(void)
{
    struct process_spawned out;
    /* PROTECTED passes the process 1 check, then the security service's
     * own: only /bin/securityk. */
    const char *hello[] = { "hello" };
    struct process_spawn r = request_for(hello, 1, PROCESS_SPAWN_PROTECTED);
    CHECK(process_spawn(&r, &out) == -EPERM, "PROTECTED for hello");
    /* SESSION_MANAGER: allowed; such a program may then use FOREGROUND. */
    const char *argv[] = { "servicetest", "exit-later", "5" };
    r = request_for(argv, 3, PROCESS_SPAWN_SESSION_MANAGER | PROCESS_SPAWN_NEW_GROUP);
    int64_t pid = process_spawn(&r, &out);
    CHECK(pid > 0, "SESSION_MANAGER: %s", error_name((int)-pid));
    if (pid > 0) {
        int code = -1;
        CHECK(wait_child(pid, &code) == pid && code == 5, "collect it (%d)", code);
        handle_close(out.handle);
    }
}

static int run_init(void)
{
    if (getpid() <= 0)
        return 1;
    test_init_calls();
    test_orphans();
    test_init_flags();
    return failures;
}

/* ---------------------------------------------------------- helpers -- */

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    int64_t n;
    if (strcmp(mode, "user") == 0)
        return run_user();
    if (strcmp(mode, "init") == 0)
        return run_init();
    if (strcmp(mode, "exit-later") == 0 && argc > 2 && parse_int(argv[2], &n)) {
        sleep_ms(300);
        return (int)n;
    }
    if (strcmp(mode, "orphans") == 0 && argc > 2 && parse_int(argv[2], &n)) {
        for (int64_t i = 0; i < n; i++) {
            char code[8];
            snprintf(code, sizeof code, "%ld", (long)(40 + i));
            const char *child[] = { "servicetest", "exit-later", code };
            if (spawn("servicetest", child, 3) < 0)
                return 1;
        }
        return 0;                       /* at once: they are orphans now */
    }
    if (strcmp(mode, "cwd") == 0 && argc > 2) {
        char cwd[FILE_PATH_MAX];
        return getcwd(cwd, sizeof cwd) >= 0 && strcmp(cwd, argv[2]) == 0 ? 0 : 1;
    }
    printf("usage: servicetest user | init\n");
    return 2;
}
