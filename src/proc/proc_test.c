/*
 * proc_test.c - tests for user processes: starting programs, exit codes,
 * crashes, kill, system calls, IPC, and cleaning up afterwards.
 *
 * Most of these start real programs from user/programs/ (the test ISO
 * contains them, like the normal one) and check how they end. The
 * programs syscalltest, malloctest, ipctest and fputest test the system call
 * interface from the inside, in user mode, and report through their exit
 * code (0 = everything passed; they print the details of any failure).
 */
#include <stdint.h>
#include <stdarg.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "proc/elf.h"
#include "abi/program.h"
#include "proc/port.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/kheap_track.h"
#include "mm/leakcheck.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "abi/exceptions.h"
#include "drivers/screen.h"
#include "proc/syscall_display.h"
#include "proc/terminal.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "test/ktest.h"
#include "arch/x86_64/user_mode.h"
#include "proc/accounts.h"

/* Processes that stay for the whole test run: the account service
 * (kernel.c starts it for the tests). */
#define STAYING ((size_t)(accounts_service_attached() ? 1 : 0))

/* Start a program (from the kernel) and wait for its exit code. Returns
 * the exit code, or the spawn error (which are all > -100). */
static int run(const char *program, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(program, argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_[0], run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);    \
})

/* ------------------------------------------------------------ basics -- */

KTEST(the_test_programs_were_loaded)
{
    const void *image;
    size_t size;
    KCHECK(program_find("hello", &image, &size));
    KCHECK(size > 64 && memcmp(image, "\x7f" "ELF", 4) == 0);
    KCHECK(program_find("syscalltest", &image, &size));
    KCHECK(!program_find("no-such-program", &image, &size));
    KCHECK(!program_find("", &image, &size));
    KCHECK(program_count() >= 10);
}

KTEST(a_program_runs_and_returns_its_exit_code)
{
    KCHECK_EQ(RUN("args", "one", "two"), 3);      /* args returns argc */
    KCHECK_EQ(RUN("hello"), 0);
    KCHECK_EQ(RUN("spin", "10"), 0);              /* busy for 10 ms    */
}

KTEST(arguments_reach_the_program_intact)
{
    static char long_argument[201];
    memset(long_argument, 'x', 200);
    long_argument[200] = '\0';
    KCHECK_EQ(RUN("args", "check", "alpha", "beta", "", long_argument), 0);
}

KTEST(spawn_rejects_bad_requests)
{
    const char *argv[SPAWN_MAX_ARGS + 1];
    for (int i = 0; i <= SPAWN_MAX_ARGS; i++)
        argv[i] = "args";
    struct process *p;
    KCHECK_EQ(process_spawn("no-such-program", argv, 1, NULL, &p), -ENOENT);
    KCHECK_EQ(process_spawn("args", argv, SPAWN_MAX_ARGS + 1, NULL, &p), -E2BIG);

    static char huge[SPAWN_MAX_ARG_BYTES + 1];
    memset(huge, 'h', SPAWN_MAX_ARG_BYTES);
    const char *huge_argv[] = { "args", huge };
    KCHECK_EQ(process_spawn("args", huge_argv, 2, NULL, &p), -E2BIG);
}

/* ------------------------------------------------------------ crashes -- */

/* Each way of crashing, and how the process must end. The kernel prints a
 * crash report for each - that's expected. */
static const struct {
    const char *mode;
    int         exit_code;
} crash_cases[] = {
    { "null",         EXIT_CRASHED(EXCEPTION_PAGE_FAULT) },
    { "write-code",   EXIT_CRASHED(EXCEPTION_PAGE_FAULT) },
    { "exec-data",    EXIT_CRASHED(EXCEPTION_PAGE_FAULT) },
    { "kernel",       EXIT_CRASHED(EXCEPTION_PAGE_FAULT) },
    { "kernel-jump",  EXIT_CRASHED(EXCEPTION_PAGE_FAULT) },
    { "stack",        EXIT_CRASHED(EXCEPTION_PAGE_FAULT) },
    { "ud2",          EXIT_CRASHED(EXCEPTION_INVALID_OPCODE) },
    { "divide",       EXIT_CRASHED(EXCEPTION_DIVIDE) },
    { "cli",          EXIT_CRASHED(EXCEPTION_GENERAL_PROTECTION) },
    { "hlt",          EXIT_CRASHED(EXCEPTION_GENERAL_PROTECTION) },
    { "port",         EXIT_CRASHED(EXCEPTION_GENERAL_PROTECTION) },
    { "cr3",          EXIT_CRASHED(EXCEPTION_GENERAL_PROTECTION) },
    { "int3",         EXIT_CRASHED(EXCEPTION_BREAKPOINT) },
    { "noncanonical", EXIT_CRASHED(EXCEPTION_GENERAL_PROTECTION) },
    { "abort",        134 },       /* the C library's own checks */
    { "badfree",      134 },
    { "overflow",     134 },
};

KTEST(every_kind_of_crash_ends_only_the_crashing_process)
{
    for (size_t i = 0; i < sizeof crash_cases / sizeof crash_cases[0]; i++) {
        int code = RUN("crashme", crash_cases[i].mode);
        /* A "non-canonical" address (in the hole between the user and
         * kernel halves) raises a general protection fault on real CPUs;
         * QEMU's software CPU reports a page fault instead. */
        if (strcmp(crash_cases[i].mode, "noncanonical") == 0 &&
            code == EXIT_CRASHED(EXCEPTION_PAGE_FAULT))
            continue;
        if (code != crash_cases[i].exit_code) {
            ktest_fail(ktest_ctx, __FILE__, __LINE__,
                       "crashme %s: exit code %d, expected %d", crash_cases[i].mode,
                       code, crash_cases[i].exit_code);
            return;
        }
    }
    /* UMIP: a program may not learn where the kernel's tables are (on a
     * CPU without UMIP, sgdt works and crashme reports "did not crash"). */
    KCHECK_EQ(RUN("crashme", "sgdt"),
              cpu_has_umip() ? EXIT_CRASHED(EXCEPTION_GENERAL_PROTECTION) : 1);
    /* And the system is fine: programs still run normally. */
    KCHECK_EQ(RUN("args", "after", "crashes"), 3);
}

/* --------------------------------------------------------------- kill -- */

KTEST(kill_stops_a_process_whatever_it_is_doing)
{
    /* Busy computing; sleeping; waiting for a key; waiting for a message. */
    static const char *const modes[] = { "busy", "sleep", "read", "port" };
    for (size_t i = 0; i < 4; i++) {
        const char *argv[] = { "spin", modes[i] };
        struct process *p;
        KCHECK_EQ(process_spawn("spin", argv, 2, NULL, &p), 0);
        process_set_foreground(process_pid(p));   /* may read the keyboard */
        thread_sleep_ms(30);            /* let it get going */
        process_set_foreground(0);
        KCHECK_EQ(process_kill(p), 0);
        int code;
        KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(2000)), 0);
        KCHECK_EQ(process_kill(p), -ESRCH);     /* already finished */
        process_release(p);
        KCHECK_EQ(code, EXIT_KILLED);
    }
}

KTEST(only_the_foreground_program_reads_the_keyboard)
{
    /* Not in the foreground: it waits for its turn (and stays killable). */
    const char *argv[] = { "spin", "read" };
    struct process *p;
    KCHECK_EQ(process_spawn("spin", argv, 2, NULL, &p), 0);
    thread_sleep_ms(20);
    int code;
    int waited = process_wait(p, &code, false, timer_ticks());
    process_kill(p);
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(waited, -ETIMEDOUT);      /* still waiting, not crashed */
    KCHECK_EQ(code, EXIT_KILLED);
}

KTEST(kill_right_after_spawn)
{
    /* The new process's thread is ready but usually hasn't run yet: the
     * kill must stop it before it ever reaches user mode (or, if it did
     * get to run, right after). Either way it ends as "killed". */
    for (int i = 0; i < 10; i++) {
        const char *argv[] = { "spin" };
        struct process *p;
        KCHECK_EQ(process_spawn("spin", argv, 1, NULL, &p), 0);
        int killed = process_kill(p);
        int code;
        int waited = process_wait(p, &code, false, timer_deadline_ms(2000));
        process_release(p);
        KCHECK_EQ(killed, 0);
        KCHECK_EQ(waited, 0);
        KCHECK_EQ(code, EXIT_KILLED);
    }
}

KTEST(process_wait_times_out_and_finds_zombies)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *p;
    KCHECK_EQ(process_spawn("spin", argv, 2, NULL, &p), 0);
    int code = 12345;
    KCHECK_EQ(process_wait(p, &code, false, timer_ticks()), -ETIMEDOUT);
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(20)), -ETIMEDOUT);
    KCHECK_EQ(code, 12345);

    /* Until it is released, a finished process stays findable. */
    int64_t pid = process_pid(p);
    process_kill(p);
    KCHECK_EQ(process_wait(p, &code, false, WAIT_FOREVER), 0);
    struct process *found = process_find(pid);
    KCHECK(found == p);
    process_put(found);
    process_release(p);
    KCHECK(process_find(pid) == NULL);
}

/* ------------------------------------------- the programs that test us -- */

KTEST(system_calls_reject_every_bad_argument)
{
    KCHECK_EQ(RUN("syscalltest"), 0);
}

/* malloctest (user/programs/malloctest.c). It was called memtest until
 * audit 14, when the RAM tester command of the same name (user/commands/
 * memtest.c, G8d, tested by memtest_command_*) had long taken its place
 * in /bin: this test ran the command, and the allocator's own checks ran
 * nowhere. */
KTEST(user_memory_and_malloc_work)
{
    KCHECK_EQ(RUN("malloctest"), 0);
}

/* Audit 14, M1: a use-after-free write over a free block's list links
 * ends the program at the next malloc (safe unlinking) - before, the
 * unlink wrote where the damaged links said and the program went on. */
KTEST(malloc_stops_a_program_whose_free_list_was_overwritten)
{
    KCHECK_EQ(RUN("malloctest", "unlink"), 134);
}

/* Audit 14, R4-M2: native programs have stack canaries, set from the
 * kernel's AT_RANDOM bytes: a stack buffer overrun ends the program
 * (__stack_chk_fail, abort code) instead of returning through it. */
KTEST(a_stack_buffer_overrun_in_a_native_program_is_stopped)
{
    KCHECK_EQ(RUN("malloctest", "smash"), 134);
}

/* Start a program as the foreground one (it may then own the screen and
 * the keyboard). */
static struct process *spawn_foreground(const char *const *argv, size_t argc)
{
    struct process *p;
    if (process_spawn_flags(argv[0], argv, argc, NULL, "/", SPAWN_FOREGROUND, &p) < 0)
        return NULL;
    return p;
}

KTEST(spawn_can_make_the_foreground_before_the_program_runs)
{
    static const char *const argv[] = { "spin", "sleep" };
    struct process *p;
    /* Unknown flags are refused: the lowest bit no SPAWN_* flag uses (a
     * fixed number here became a real flag once, SPAWN_BOOT_IMAGE), and
     * the top one. */
    unsigned unknown = ~SPAWN_KNOWN_FLAGS & (SPAWN_KNOWN_FLAGS + 1u);
    KCHECK(unknown != 0 && (unknown & SPAWN_KNOWN_FLAGS) == 0);
    KCHECK_EQ(process_spawn_flags("spin", argv, 2, NULL, "/", unknown, &p), -EINVAL);
    KCHECK_EQ(process_spawn_flags("spin", argv, 2, NULL, "/", SPAWN_FOREGROUND | 0x80000000u,
                                  &p), -EINVAL);
    KCHECK_EQ(process_spawn_flags("spin", argv, 2, NULL, "/", SPAWN_FOREGROUND, &p), 0);
    KCHECK(process_in_foreground(p));
    process_kill(p);
    int code;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(2000)), 0);
    process_set_foreground(0);
    process_release(p);
}

/* The settings library (user/lib/settings.c) in /config: values, saving,
 * merging, crash leftovers, damaged files, several programs at once. */
KTEST(settings_library_works_in_config)
{
    KCHECK_EQ(RUN("settingstest"), 0);
}

/* Does the file's text contain `part`? */
static bool file_contains(const char *path, const char *part)
{
    void *data;
    size_t size;
    if (vfs_read_whole(path, 64 * 1024, &data, &size) < 0)
        return false;
    char *text = kmalloc(size + 1);
    bool found = false;
    if (text != NULL) {
        memcpy(text, data, size);
        text[size] = '\0';
        found = strstr(text, part) != NULL;
        kfree(text);
    }
    kfree(data);
    return found;
}

/* The `config` tool: every command, its exit codes, and what it writes. */
KTEST(config_tool_reads_and_changes_settings)
{
    static const char path[] = "/config/settingstest.conf";
    vfs_unlink(path);
    KCHECK_EQ(RUN("config", "where"), 0);
    KCHECK_EQ(RUN("config", "list"), 0);
    KCHECK_EQ(RUN("config", "set", "settingstest", "view.size", "14"), 0);
    KCHECK(file_contains(path, "[view]\nsize = 14\n"));
    KCHECK_EQ(RUN("config", "get", "settingstest", "view.size"), 0);
    /* The value keeps its type: a word is not an integer. */
    KCHECK_EQ(RUN("config", "set", "settingstest", "view.size", "big"), 1);
    KCHECK_EQ(RUN("config", "set", "-b", "settingstest", "view.size", "true"), 1);
    KCHECK(file_contains(path, "size = 14\n"));
    /* Words are joined again; a new setting of no type becomes text. */
    KCHECK_EQ(RUN("config", "set", "settingstest", "view.font", "Mono", "Bold"), 0);
    KCHECK(file_contains(path, "font = \"Mono Bold\"\n"));
    KCHECK_EQ(RUN("config", "set", "-l", "settingstest", "recent.files", "a, b"), 0);
    KCHECK(file_contains(path, "files = [\"a\", \"b\"]\n"));
    KCHECK_EQ(RUN("config", "set", "settingstest", "flag", "on"), 0);  /* section "" */
    KCHECK(file_contains(path, "flag = true\n"));
    KCHECK_EQ(RUN("config", "show", "settingstest"), 0);
    KCHECK_EQ(RUN("config", "check", "settingstest"), 0);
    KCHECK_EQ(RUN("config", "get", "settingstest", "view.missing"), 1);
    KCHECK_EQ(RUN("config", "reset", "settingstest", "view.size"), 0);
    KCHECK(!file_contains(path, "size ="));
    KCHECK_EQ(RUN("config", "reset", "settingstest"), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(path, &info), -ENOENT);
    /* Wrong use. */
    KCHECK_EQ(RUN("config"), 2);
    KCHECK_EQ(RUN("config", "bogus"), 2);
    KCHECK_EQ(RUN("config", "set", "settingstest", "a b", "1"), 2);
    KCHECK_EQ(RUN("config", "show", "Bad"), 1);
    KCHECK_EQ(RUN("config", "check"), 0);       /* the shipped defaults are clean */
}

/* Audit 15, r2 F9: the wm library refuses a window buffer whose shared
 * memory is smaller than its sizes say (a flip window's must hold both
 * frames) before mapping it - it used to map and draw past it. */
KTEST(wm_library_refuses_a_window_buffer_smaller_than_its_sizes)
{
    KCHECK_EQ(RUN("wmtest", "buffer-size"), 0);
}

KTEST(graphics_library_and_display_calls_work)
{
    static const char *const argv[] = { "gfxtest" };
    struct process *p = spawn_foreground(argv, 1);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    int code = -1;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(30000)), 0);
    process_set_foreground(0);
    process_release(p);
    KCHECK_EQ(code, 0);
    /* It closed (or lost, by exiting) the display: the console is back. */
    KCHECK(!screen_console_detached());
}

/* Audit 7, K962: a present whose pixels are not in RAM yet brings them in
 * with display_lock dropped - the emergency exit (Ctrl+Alt+Backspace) and
 * every other display call need that lock, and a file mapping on a slow
 * or pulled stick could keep it for as long as the device stalls. */
static int present_faults, present_faults_unlocked;

static void present_fault_seen(void)
{
    __atomic_add_fetch(&present_faults, 1, __ATOMIC_RELAXED);
    if (display_test_lock_is_free())
        __atomic_add_fetch(&present_faults_unlocked, 1, __ATOMIC_RELAXED);
}

KTEST(display_present_brings_pixels_in_without_the_display_lock)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    present_faults = present_faults_unlocked = 0;
    display_test_present_fault_hook(present_fault_seen);
    static const char *const argv[] = { "gfxtest", "untouched" };
    struct process *p = spawn_foreground(argv, 2);
    KCHECK(p != NULL);
    int code = -1;
    if (p != NULL) {
        KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(30000)), 0);
        process_set_foreground(0);
        process_release(p);
    }
    display_test_present_fault_hook(NULL);
    KCHECK_EQ(code, 0);
    KCHECK(present_faults > 0);
    KCHECK_EQ(present_faults_unlocked, present_faults);
    KCHECK(!screen_console_detached());
}

KTEST(ctrl_alt_backspace_takes_the_screen_back)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    static const char *const argv[] = { "gfxtest", "hold" };
    struct process *p = spawn_foreground(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    /* Wait until it owns the screen... */
    for (int i = 0; i < 300 && !screen_console_detached(); i++)
        thread_sleep_ms(10);
    KCHECK(screen_console_detached());
    /* ...then press the emergency keys, as the keyboard driver would. */
    input_reset_state();
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_BACKSPACE, true);
    input_report_key(KEY_BACKSPACE, false);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
    int code = -1;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(5000)), 0);
    process_set_foreground(0);
    if (code == -1)
        process_kill(p);
    process_release(p);
    input_reset_state();
    KCHECK_EQ(code, 0);                 /* it was told: -EPIPE */
    KCHECK(!screen_console_detached());
}

/*
 * The desktop (user/programs/desktop) with real programs: `wmtest` checks
 * the window protocol, including a child that breaks every rule; then
 * waits for a key in its window, which we press here as the keyboard
 * driver would. Then `wmtest gone` waits while we KILL the desktop: the
 * program must be told (WM_EVENT_GONE), and the console must come back.
 */
static bool ready_file_exists(void)
{
    struct file_info info;
    return vfs_stat("/tmp/wmtest.ready", &info) == 0;
}

/* Wait for p to finish, at most ms milliseconds; its exit code, or -1. */
static int finish(struct process *p, uint64_t ms)
{
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

KTEST(desktop_serves_windows_and_survives_bad_programs)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    vfs_unlink("/tmp/wmtest.ready");
    input_reset_state();
    static const char *const desktop_argv[] = { "desktop" };
    struct process *desktop = spawn_foreground(desktop_argv, 1);
    KCHECK(desktop != NULL);
    if (desktop == NULL)
        return;

    /* 1. The protocol, and a key reaching the right window. */
    static const char *const test_argv[] = { "wmtest" };
    struct process *test;
    KCHECK_EQ(process_spawn("wmtest", test_argv, 1, NULL, &test), 0);
    int code = -1;
    if (test != NULL) {
        for (int i = 0; i < 600 && process_wait(test, &code, false, timer_ticks()) != 0; i++) {
            if (ready_file_exists()) {
                input_report_key(KEY_W, true);
                input_report_key(KEY_W, false);
            }
            thread_sleep_ms(50);
        }
        code = finish(test, 1000);
    }
    KCHECK_EQ(code, 0);

    /* 2. The desktop dies: its programs are told, the console returns. */
    vfs_unlink("/tmp/wmtest.ready");
    static const char *const gone_argv[] = { "wmtest", "gone" };
    KCHECK_EQ(process_spawn("wmtest", gone_argv, 2, NULL, &test), 0);
    for (int i = 0; i < 600 && !ready_file_exists(); i++)
        thread_sleep_ms(50);
    KCHECK(ready_file_exists());
    KCHECK_EQ(process_kill(desktop), 0);
    int desktop_code = -1;
    KCHECK_EQ(process_wait(desktop, &desktop_code, false, timer_deadline_ms(5000)), 0);
    KCHECK_EQ(desktop_code, EXIT_KILLED);
    process_set_foreground(0);
    process_release(desktop);
    KCHECK_EQ(finish(test, 10000), 0);
    KCHECK(!screen_console_detached());
    vfs_unlink("/tmp/wmtest.ready");
    input_reset_state();
}

KTEST(two_processes_talk_through_ports_and_shared_memory)
{
    KCHECK_EQ(RUN("ipctest"), 0);
}

/* A message put back in the queue (port_message_return: the receiver's
 * buffer faulted) wakes a receiver already sleeping on the port: the
 * send's one wake went to the receiver that failed, and without its own
 * wake a second receiving thread slept until its time-out (review of
 * K889). */
struct port_return_waiter {
    struct port *port;
    int          result;
    uint64_t     waited_ms;
};

static int port_return_receiver(void *arg)
{
    struct port_return_waiter *w = arg;
    uint64_t start = timer_uptime_ms();
    struct port_message *m = NULL;
    w->result = port_receive(w->port, &m, timer_deadline_ms(4000));
    w->waited_ms = timer_uptime_ms() - start;
    if (w->result == 0)
        port_message_free(m);
    return 0;
}

KTEST(a_message_put_back_wakes_a_waiting_receiver)
{
    struct port *port = port_create();
    KCHECK(port != NULL);
    if (port == NULL)
        return;
    char byte = 'r';
    KCHECK_EQ(port_send(port, &byte, 1, 5, NULL, 0), 0);
    struct port_message *taken = NULL;
    KCHECK_EQ(port_receive(port, &taken, timer_ticks()), 0);   /* the first receiver */
    struct port_return_waiter w = { .port = port, .result = 1 };
    struct thread *t = thread_create("port return", port_return_receiver, &w);
    KCHECK(t != NULL);
    /* Until the second receiver sleeps on the port (at most 2 s). */
    for (int i = 0; i < 200; i++) {
        uint64_t flags = spin_lock_irqsave(&port->lock);
        bool waiting = !list_empty(&port->receivers.waiters);
        spin_unlock_irqrestore(&port->lock, flags);
        if (waiting)
            break;
        thread_sleep_ms(10);
    }
    if (taken != NULL)
        port_message_return(port, taken);   /* the first one's buffer faulted */
    if (t != NULL)
        thread_join(t);
    KCHECK_EQ(w.result, 0);
    KCHECK(w.waited_ms < 3000);
    kobject_put(&port->object);
}

/* One sender may fill half a port's queue, never all of it; the kernel's
 * own messages get in even when it is full (review fix 2). */
KTEST(one_sender_cannot_fill_a_port_for_everyone)
{
    struct port *port = port_create();
    KCHECK(port != NULL);
    if (port == NULL)
        return;
    char byte = 'x';
    int plain = 0;                      /* an ordinary port: no share */
    while (plain < PORT_QUEUE_MAX + 10 && port_send(port, &byte, 1, 5, NULL, 0) == 0)
        plain++;
    KCHECK_EQ(plain, PORT_QUEUE_MAX);
    kobject_put(&port->object);         /* frees the waiting messages */
    port = port_create();
    KCHECK(port != NULL);
    if (port == NULL)
        return;
    port->shared = true;                /* as process 1's published port */
    int sent = 0;
    while (sent < PORT_QUEUE_MAX + 10 && port_send(port, &byte, 1, 5, NULL, 0) == 0)
        sent++;
    KCHECK_EQ(sent, PORT_SENDER_SHARE);
    int others = 0;
    for (int64_t pid = 6; pid < 6 + PORT_QUEUE_MAX; pid++)
        if (port_send(port, &byte, 1, pid, NULL, 0) == 0)
            others++;
    KCHECK_EQ(others, PORT_QUEUE_MAX - PORT_SENDER_SHARE);   /* full now */
    KCHECK_EQ(port_send(port, &byte, 1, 200, NULL, 0), -EAGAIN);
    int kernel = 0;
    while (kernel < PORT_KERNEL_EXTRA + 4 && port_send(port, &byte, 1, 0, NULL, 0) == 0)
        kernel++;
    KCHECK_EQ(kernel, PORT_KERNEL_EXTRA);
    struct port_message *m;
    int received = 0;
    while (port_receive(port, &m, timer_ticks()) == 0) {
        port_message_free(m);
        received++;
    }
    KCHECK_EQ(received, PORT_QUEUE_MAX + PORT_KERNEL_EXTRA);
    KCHECK_EQ(port_send(port, &byte, 1, 5, NULL, 0), 0);     /* room again */
    kobject_put(&port->object);
}

KTEST(each_process_has_its_own_fpu_registers)
{
    /* Four at once, with different numbers, switching all the time. */
    enum { COUNT = 4 };
    static const char *const seeds[COUNT] = { "1", "22", "333", "4444" };
    struct process *p[COUNT];
    int started = 0;
    for (; started < COUNT; started++) {
        const char *argv[] = { "fputest", seeds[started] };
        if (process_spawn("fputest", argv, 2, NULL, &p[started]) < 0)
            break;
    }
    int codes[COUNT] = { 0 };
    for (int i = 0; i < started; i++) {
        process_wait(p[i], &codes[i], false, WAIT_FOREVER);
        process_release(p[i]);
    }
    KCHECK_EQ(started, COUNT);
    for (int i = 0; i < COUNT; i++)
        KCHECK_EQ(codes[i], 0);
}

/* ----------------------------------------------------------- clean up -- */

static void workload(void)
{
    RUN("hello");
    RUN("crashme", "null");
    RUN("ipctest");
    const char *argv[] = { "spin", "sleep" };
    struct process *p;
    if (process_spawn("spin", argv, 2, NULL, &p) == 0) {
        thread_sleep_ms(10);
        process_kill(p);
        process_wait(p, NULL, false, WAIT_FOREVER);
        process_release(p);
    }
}

KTEST(finished_processes_give_back_all_their_memory)
{
    /* Measured the way fuzz_test does (mm/leakcheck.h): a fixed sleep
     * after the warm-up let a dying thread's pages land in the "before"
     * now and then, so the check failed with one page too many free.
     * The block cache is left out (leakcheck.h, 9.: K375): the programs'
     * crash reports go to the kernel log, which the log keeper writes to
     * the system disk, and a sync then may leave a block cached. */
    struct mem_snapshot idle, before, after;
    mem_snapshot_now(&idle);
    workload();                       /* warm up the kernel heap's caches */
    /* Record who allocates (kheap_track.h), to name the callers of any
     * block left over. Its table is made before the "before" count. */
    int tracking = kheap_track_start(8192);
    /* Idle page caches (an earlier test's files, the programs' images)
     * are dropped before each measurement (leakcheck.h, 5.): emptied by
     * a reclaim meanwhile (K654: on every shortage now) they went with
     * their few heap blocks, and a full run once ended 12 objects SHORT. */
    mem_drop_caches();
    KCHECK(mem_settle(idle.threads, 10000, &before));
    kheap_track_reset();

    for (int i = 0; i < 3; i++)
        workload();
    mem_drop_caches();

    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    KCHECK(after.threads <= before.threads); /* fewer: an earlier test's thread ended; no leak */
    uint64_t heap_before = mem_heap_apart_from_disk_cache(&before);
    uint64_t heap_after = mem_heap_apart_from_disk_cache(&after);
    if (tracking == 0) {
        if (heap_after != heap_before) {
            kprintf("heap objects: %lu before, %lu after (disk cache blocks %lu, %lu); "
                    "pages %lu, %lu\n",
                    (unsigned long)before.heap_allocations,
                    (unsigned long)after.heap_allocations,
                    (unsigned long)before.disk_cache_blocks,
                    (unsigned long)after.disk_cache_blocks,
                    (unsigned long)before.comparable_pages,
                    (unsigned long)after.comparable_pages);
            kheap_track_report(16);
        }
        kheap_track_stop();
    }
    KCHECK_EQ(heap_after, heap_before);
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(after.empty_kernel_tables, 0);
    struct process_info info[4];
    KCHECK_EQ(process_snapshot(info, 4), STAYING);    /* no leftover processes */
}

/* ------------------------------------------------- the ELF validator -- */

/* Field offsets in the ELF header and program headers (see elf.c). */
#define E_TYPE      16
#define E_MACHINE   18
#define E_ENTRY     24
#define E_PHOFF     32
#define E_PHENTSIZE 54
#define E_PHNUM     56
#define P_FLAGS     4
#define P_OFFSET    8
#define P_VADDR     16
#define P_FILESZ    32
#define P_MEMSZ     40
#define PHDR_SIZE   56

static uint8_t *elf_copy;
static size_t   elf_size;

static void put16(size_t offset, uint16_t v) { memcpy(elf_copy + offset, &v, 2); }
static void put32(size_t offset, uint32_t v) { memcpy(elf_copy + offset, &v, 4); }
static void put64(size_t offset, uint64_t v) { memcpy(elf_copy + offset, &v, 8); }
static uint64_t get64(size_t offset) { uint64_t v; memcpy(&v, elf_copy + offset, 8); return v; }

static size_t phdr(int index)
{
    return get64(E_PHOFF) + (size_t)index * PHDR_SIZE;
}

KTEST(the_elf_loader_rejects_damaged_program_files)
{
    const void *image;
    KCHECK(program_find("hello", &image, &elf_size));
    elf_copy = kmalloc(elf_size);
    KCHECK(elf_copy != NULL);

    struct elf_info info;
    /* Each case: restore the original, damage one thing, expect -ENOEXEC. */
#define DAMAGED(description, damage)                                         \
    do {                                                                     \
        memcpy(elf_copy, image, elf_size);                                   \
        damage;                                                              \
        if (elf_check(elf_copy, elf_size, &info) != -ENOEXEC) {              \
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "accepted: %s", description); \
            kfree(elf_copy);                                                 \
            return;                                                          \
        }                                                                    \
    } while (0)

    memcpy(elf_copy, image, elf_size);
    int ok = elf_check(elf_copy, elf_size, &info);
    if (ok != 0) {
        kfree(elf_copy);
        KCHECK_EQ(ok, 0);
    }

    DAMAGED("bad magic",               elf_copy[1] = 'X');
    DAMAGED("32-bit file",             elf_copy[4] = 1);
    DAMAGED("big endian",              elf_copy[5] = 2);
    DAMAGED("shared library",          put16(E_TYPE, 3));
    DAMAGED("ARM program",             put16(E_MACHINE, 183));
    DAMAGED("wrong header size",       put16(E_PHENTSIZE, 32));
    DAMAGED("no segments",             put16(E_PHNUM, 0));
    DAMAGED("too many segments",       put16(E_PHNUM, 1000));
    DAMAGED("headers past the end",    put64(E_PHOFF, elf_size - 10));
    DAMAGED("header offset overflow",  put64(E_PHOFF, UINT64_MAX - 8));
    DAMAGED("entry not in code",       put64(E_ENTRY, get64(phdr(2) + P_VADDR)));
    DAMAGED("entry in kernel",         put64(E_ENTRY, 0xffffffff80000000ull));
    DAMAGED("writable code",           put32(phdr(0) + P_FLAGS, 7));
    DAMAGED("data past the file end",  put64(phdr(0) + P_OFFSET, elf_size));
    DAMAGED("file size > memory size", put64(phdr(1) + P_FILESZ, get64(phdr(1) + P_MEMSZ) + 1));
    DAMAGED("segment in the kernel",   put64(phdr(1) + P_VADDR, 0xffff800000000000ull));
    DAMAGED("segment at address 0",    put64(phdr(0) + P_VADDR, 0));
    DAMAGED("segments overlap",        put64(phdr(1) + P_VADDR, get64(phdr(0) + P_VADDR)));
    DAMAGED("huge segment",            put64(phdr(2) + P_MEMSZ, 1ull << 46));
    DAMAGED("cut off",                 elf_size = 40);
#undef DAMAGED
    kfree(elf_copy);
}

/* PLAN.md K232: the main stack's size is read from PT_GNU_STACK's p_memsz
 * (the GNU linker's -z stack-size): none or a small one gives the default
 * 256 KiB, others are rounded up to whole pages, and more than 64 MiB
 * refuses the file. muslstack is linked asking for 8 MiB, muslstack256
 * and the user library's hello for nothing. */
KTEST(the_main_stack_size_comes_from_pt_gnu_stack)
{
    const void *image;
    struct elf_info info;
    KCHECK(program_find("hello", &image, &elf_size));
    KCHECK_EQ(elf_check(image, elf_size, &info), 0);
    KCHECK_EQ(info.stack_pages, USER_STACK_PAGES);
    KCHECK(program_find("muslstack256", &image, &elf_size));
    KCHECK_EQ(elf_check(image, elf_size, &info), 0);
    KCHECK_EQ(info.stack_pages, USER_STACK_PAGES);
    KCHECK(program_find("muslstack", &image, &elf_size));
    KCHECK_EQ(elf_check(image, elf_size, &info), 0);
    KCHECK_EQ(info.stack_pages, (8u << 20) / PAGE_SIZE);

    elf_copy = kmalloc(elf_size);
    KCHECK(elf_copy != NULL);
    memcpy(elf_copy, image, elf_size);
    uint16_t phnum;
    memcpy(&phnum, elf_copy + E_PHNUM, 2);
    size_t stack = 0;
    for (int i = 0; i < phnum; i++) {
        uint32_t type;
        memcpy(&type, elf_copy + phdr(i), 4);
        if (type == 0x6474e551)                 /* PT_GNU_STACK */
            stack = phdr(i);
    }
    if (stack == 0)
        kfree(elf_copy);
    KCHECK(stack != 0);
    static const struct { uint64_t size; int err; uint64_t pages; } cases[] = {
        { 0,                       0,        USER_STACK_PAGES },
        { 4096,                    0,        USER_STACK_PAGES },
        { 256 * 1024 + 1,          0,        USER_STACK_PAGES + 1 },
        { 1 << 20,                 0,        256 },
        { USER_STACK_MAX_PAGES * PAGE_SIZE, 0, USER_STACK_MAX_PAGES },
        { USER_STACK_MAX_PAGES * PAGE_SIZE + 1, -ENOEXEC, 0 },
        { 128ull << 20,            -ENOEXEC, 0 },
        { UINT64_MAX,              -ENOEXEC, 0 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        put64(stack + P_MEMSZ, cases[i].size);
        int err = elf_check(elf_copy, elf_size, &info);
        KCHECK_EQ(err, cases[i].err);
        if (err == 0)
            KCHECK_EQ(info.stack_pages, cases[i].pages);
    }
    kfree(elf_copy);
}

/* The Kovalen mark (abi/program.h): a file without it is not a Kovalen
 * program and is refused, whatever else is right about it. */
KTEST(programs_without_the_kovalen_mark_are_refused)
{
    const void *image;
    KCHECK(program_find("hello", &image, &elf_size));
    elf_copy = kmalloc(elf_size);
    KCHECK(elf_copy != NULL);
    memcpy(elf_copy, image, elf_size);
    struct elf_info info;
    KCHECK_EQ(elf_check(elf_copy, elf_size, &info), 0);
    KCHECK(info.note_count >= 1);
    KCHECK(elf_marked(elf_copy, elf_size, &info));
    size_t note = (size_t)info.notes[0].file_offset;

    /* Each change to the note makes the file unmarked. */
    static const struct { size_t offset; uint32_t value; } changes[] = {
        { 0, 7 },           /* namesz      */
        { 4, 8 },           /* descsz      */
        { 8, 2 },           /* type        */
        { 12, 0x4c564f4b }, /* the name    */
        { 20, 0 },          /* ABI 0       */
        { 20, KOVALEN_NOTE_ABI + 1 },   /* an ABI from the future */
        { 4, 0xfffffff0 },  /* sizes past the segment's end */
    };
    for (size_t i = 0; i < sizeof changes / sizeof changes[0]; i++) {
        memcpy(elf_copy, image, elf_size);
        put32(note + changes[i].offset, changes[i].value);
        KCHECK(!elf_marked(elf_copy, elf_size, &info));
        uint64_t entry;
        KCHECK_EQ(elf_load(NULL, elf_copy, elf_size, &entry), -ENOEXEC);
    }
    /* No PT_NOTE at all: refused by the structural check already. */
    memcpy(elf_copy, image, elf_size);
    uint16_t phnum;
    memcpy(&phnum, elf_copy + E_PHNUM, 2);
    for (int i = 0; i < phnum; i++)
        if (elf_copy[phdr(i)] == 4)             /* PT_NOTE */
            put32(phdr(i), 0x6474e550);         /* PT_GNU_EH_FRAME: not a note */
    KCHECK_EQ(elf_check(elf_copy, elf_size, &info), -ENOEXEC);

    /* The note parser on its own: a well-formed note after another. */
    uint8_t two[48] = { 0 };
    uint32_t first[3] = { 4, 4, 3 };            /* "GNU\0", a 4-byte desc */
    memcpy(two, first, 12);
    memcpy(two + 12, "GNU", 4);
    uint32_t second[3] = { 8, 4, KOVALEN_NOTE_PROGRAM };
    memcpy(two + 20, second, 12);
    memcpy(two + 32, "Kovalen", 8);
    uint32_t abi = 1;
    memcpy(two + 40, &abi, 4);
    KCHECK(elf_note_is_kovalen(two, 44));
    KCHECK(!elf_note_is_kovalen(two, 43));      /* cut off */
    KCHECK(!elf_note_is_kovalen(two, 20));      /* only the first */
    kfree(elf_copy);
}

/* K889: the minor note. A program built for additions this kernel lacks
 * (the newest version, M above KOVALEN_NOTE_ABI_MINOR) is refused; one
 * without the note (every program built before it) and one at or below
 * the kernel's M run; the note counts wherever it is in the segment. */
static size_t put_note(uint8_t *at, uint32_t type, uint32_t value)
{
    uint32_t h[3] = { KOVALEN_NOTE_NAME_SIZE, 4, type };
    memcpy(at, h, 12);
    memcpy(at + 12, KOVALEN_NOTE_NAME, KOVALEN_NOTE_NAME_SIZE);
    memcpy(at + 20, &value, 4);
    return 24;
}

/* The mark and minor note of a real program in /bin, from its file. */
static bool program_mark(const char *path, uint32_t *abi, uint32_t *minor)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(path, 64u << 20, &data, &size) != 0)
        return false;
    struct elf_info info;
    bool ok = elf_check(data, size, &info) == 0;
    bool marked = false;
    for (size_t i = 0; ok && i < info.note_count && !marked; i++)
        marked = elf_note_mark((const uint8_t *)data + info.notes[i].file_offset,
                               (size_t)info.notes[i].file_size, abi, minor);
    kfree(data);
    return marked;
}

/* Review of K889: the notes are read the same way by the loader and the
 * installer (lib/program_note.c). A malformed note after the mark ends the
 * walk and refuses nothing (a toolchain's note; the loader always stopped
 * at the mark); every note segment counts, so a newer minor or a second
 * version in one is not outvoted by a fine mark in another. */
KTEST(elf_notes_after_the_mark_and_in_other_segments_count_alike)
{
    static uint8_t image[256];
    memset(image, 0, sizeof image);
    uint32_t abi = 0, minor = 0;
    /* Mark, then a note whose name runs past the segment: runs. */
    put_note(image, KOVALEN_NOTE_PROGRAM, KOVALEN_NOTE_ABI);
    uint32_t bad[3] = { 0x1000, 4, 1 };
    memcpy(image + 24, bad, 12);
    KCHECK(elf_note_mark(image, 48, &abi, &minor));
    KCHECK_EQ(abi, KOVALEN_NOTE_ABI);
    /* ... and a minor note before the bad one still counts. */
    put_note(image + 24, KOVALEN_NOTE_MINOR, KOVALEN_NOTE_ABI_MINOR + 1);
    memcpy(image + 48, bad, 12);
    KCHECK(!elf_note_mark(image, 72, &abi, &minor));
    /* A bad note before any mark: no mark. */
    memcpy(image, bad, 12);
    KCHECK(!elf_note_mark(image, 72, &abi, &minor));

    /* Two segments: [0, 24) a fine mark, [128, 176) a mark and v1.99. */
    memset(image, 0, sizeof image);
    put_note(image, KOVALEN_NOTE_PROGRAM, KOVALEN_NOTE_ABI);
    put_note(image + 128, KOVALEN_NOTE_PROGRAM, KOVALEN_NOTE_ABI);
    put_note(image + 152, KOVALEN_NOTE_MINOR, KOVALEN_NOTE_ABI_MINOR + 1);
    static struct elf_info info;
    memset(&info, 0, sizeof info);
    info.note_count = 2;
    info.notes[0].file_offset = 0;
    info.notes[0].file_size = 24;
    info.notes[1].file_offset = 128;
    info.notes[1].file_size = 48;
    KCHECK(!elf_marked(image, sizeof image, &info));
    /* The same with this kernel's minor: runs. */
    put_note(image + 152, KOVALEN_NOTE_MINOR, KOVALEN_NOTE_ABI_MINOR);
    KCHECK(elf_marked(image, sizeof image, &info));
    /* A mark of another version in the second: refused. */
    put_note(image + 128, KOVALEN_NOTE_PROGRAM, KOVALEN_NOTE_ABI + 1);
    KCHECK(!elf_marked(image, sizeof image, &info));
    /* A second segment that is all junk refuses nothing. */
    memset(image + 128, 0xff, 48);
    KCHECK(elf_marked(image, sizeof image, &info));
}

KTEST(elf_minor_note_refuses_additions_this_kernel_lacks)
{
    uint8_t notes[48];
    uint32_t abi = 7, minor = 7;
    /* The mark alone: M = 0, runs. */
    size_t n = put_note(notes, KOVALEN_NOTE_PROGRAM, KOVALEN_NOTE_ABI);
    KCHECK(elf_note_mark(notes, n, &abi, &minor));
    KCHECK_EQ(abi, KOVALEN_NOTE_ABI);
    KCHECK_EQ(minor, 0);
    /* With this kernel's M, after or before the mark: runs. */
    put_note(notes + 24, KOVALEN_NOTE_MINOR, KOVALEN_NOTE_ABI_MINOR);
    KCHECK(elf_note_mark(notes, 48, &abi, &minor));
    KCHECK_EQ(minor, KOVALEN_NOTE_ABI_MINOR);
    put_note(notes, KOVALEN_NOTE_MINOR, KOVALEN_NOTE_ABI_MINOR + 1);
    put_note(notes + 24, KOVALEN_NOTE_PROGRAM, KOVALEN_NOTE_ABI);
    /* One addition past this kernel's: refused, before or after. */
    KCHECK(!elf_note_mark(notes, 48, &abi, &minor));
    KCHECK_EQ(minor, KOVALEN_NOTE_ABI_MINOR + 1);
    KCHECK(!elf_note_is_kovalen(notes, 48));
    put_note(notes, KOVALEN_NOTE_PROGRAM, KOVALEN_NOTE_ABI);
    put_note(notes + 24, KOVALEN_NOTE_MINOR, 0xFFFFFFFFu);
    KCHECK(!elf_note_is_kovalen(notes, 48));
    /* The minor note alone is no mark. */
    KCHECK(!elf_note_is_kovalen(notes + 24, 24));
    KCHECK(elf_abi_runs(KOVALEN_NOTE_ABI, KOVALEN_NOTE_ABI_MINOR));
    KCHECK(!elf_abi_runs(KOVALEN_NOTE_ABI, KOVALEN_NOTE_ABI_MINOR + 1));
    KCHECK(!elf_abi_runs(KOVALEN_NOTE_ABI + 1, 0));
    KCHECK(!elf_abi_runs(KOVALEN_NOTE_ABI_MIN - 1, 0));

    /* Today's start files carry today's M: the user library's crt0
     * (hello) and Kovalen's musl crt1 (muslhello). A start file left
     * behind when KOVALEN_NOTE_ABI_MINOR is raised fails here. */
    static const char *const programs[] = { "/bin/hello", "/bin/muslhello" };
    for (size_t i = 0; i < sizeof programs / sizeof programs[0]; i++) {
        abi = minor = 0;
        bool marked = program_mark(programs[i], &abi, &minor);
        if (!marked || abi != KOVALEN_NOTE_ABI || minor != KOVALEN_NOTE_ABI_MINOR)
            kprintf("%s: built as %u.%u (marked: %d), the kernel is %u.%u ", programs[i],
                    abi, minor, (int)marked, KOVALEN_NOTE_ABI, KOVALEN_NOTE_ABI_MINOR);
        KCHECK(marked);
        KCHECK_EQ(abi, KOVALEN_NOTE_ABI);
        KCHECK_EQ(minor, KOVALEN_NOTE_ABI_MINOR);
    }
}

/* ------------------------------------------ a kernel print on a full ring -- */

/* Audit 7, K963: a kernel print into a program's terminal (kprintf on its
 * thread, e.g. its crash report) waits while the window is not reading.
 * That wait was not even killable: a program whose window stopped
 * draining could not be ended. Now a stop request ends it (the rest of
 * the text is dropped); a signal still doesn't. */
static struct terminal *flood_terminal;
static volatile int flood_done;

static void flood_print(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    terminal_vprintf(flood_terminal, format, args);
    va_end(args);
}

static int flood_thread(void *unused)
{
    (void)unused;
    static char line[129];
    memset(line, 'x', 128);
    line[128] = '\0';
    /* Twice the ring's size: the second half has to wait. */
    for (size_t i = 0; i < 2 * TERMINAL_OUTPUT_SIZE / 128; i++)
        flood_print("%s", line);
    __atomic_store_n(&flood_done, 1, __ATOMIC_RELEASE);
    return 0;
}

KTEST(a_kernel_print_waiting_on_a_full_terminal_ends_when_stopped)
{
    flood_terminal = terminal_test_make();
    KCHECK(flood_terminal != NULL);
    if (flood_terminal == NULL)
        return;
    flood_done = 0;
    struct thread *t = thread_create("ktest flood", flood_thread, NULL);
    KCHECK(t != NULL);
    if (t == NULL) {
        terminal_put(flood_terminal);
        return;
    }
    thread_sleep_ms(200);               /* the ring is full; it waits */
    KCHECK_EQ(__atomic_load_n(&flood_done, __ATOMIC_ACQUIRE), 0);
    thread_interrupt(t);
    for (int i = 0; i < 200 && !__atomic_load_n(&flood_done, __ATOMIC_ACQUIRE); i++)
        thread_sleep_ms(10);
    bool ended = __atomic_load_n(&flood_done, __ATOMIC_ACQUIRE) != 0;
    KCHECK(ended);
    if (!ended)
        terminal_shell_ended(flood_terminal);   /* hung up: let it go */
    thread_join(t);
    terminal_put(flood_terminal);
    flood_terminal = NULL;
}

/* ------------------------------------------- queued messages, audit 7 -- */

/* K971: messages waiting in port queues are kernel memory: a person's
 * account may have PORT_QUEUED_PER_ACCOUNT waiting at once, over all its
 * ports (an agent PORT_QUEUED_PER_AGENT); then even a fresh port refuses
 * its sends, and everything is given back as the queues go. */
static int fill_queues(struct port **ports, size_t port_count, uint32_t uid, uint32_t agent,
                       uint32_t *sent)
{
    *sent = 0;
    for (size_t i = 0; i < port_count; i++)
        for (uint32_t m = 0; m < PORT_QUEUE_MAX; m++) {
            int err = port_send_as(ports[i], "q", 1, 4242, uid, agent, NULL, 0);
            if (err < 0)
                return err;
            (*sent)++;
        }
    return 0;
}

KTEST(queued_port_messages_are_counted_per_account_and_agent)
{
    const size_t count = PORT_QUEUED_PER_ACCOUNT / PORT_QUEUE_MAX + 1;
    struct port **ports = kzalloc(count * sizeof *ports);
    KCHECK(ports != NULL);
    if (ports == NULL)
        return;
    bool made = true;
    for (size_t i = 0; i < count && made; i++)
        made = (ports[i] = port_create()) != NULL;
    KCHECK(made);
    const uint32_t uid = 4100, agent = 77;
    uint32_t sent = 0;
    if (made) {
        /* An agent: refused at its own share. */
        KCHECK_EQ(fill_queues(ports, count, uid, agent, &sent), -EAGAIN);
        KCHECK_EQ(sent, PORT_QUEUED_PER_AGENT);
        KCHECK_EQ(port_queued_by(uid, agent), PORT_QUEUED_PER_AGENT);
        for (size_t i = 0; i < count; i++) {
            kobject_put(&ports[i]->object);
            ports[i] = port_create();
            made = made && ports[i] != NULL;
        }
        KCHECK_EQ(port_queued_by(uid, agent), 0);       /* given back */
        KCHECK_EQ(port_queued_by(uid, 0), 0);
    }
    if (made) {
        /* The person's account: refused at its share, on any port. */
        KCHECK_EQ(fill_queues(ports, count, uid, 0, &sent), -EAGAIN);
        KCHECK_EQ(sent, PORT_QUEUED_PER_ACCOUNT);
        /* Root and the services are not counted. */
        KCHECK_EQ(port_send_as(ports[count - 1], "r", 1, 4243, UID_ROOT, 0, NULL, 0), 0);
    }
    for (size_t i = 0; i < count; i++)
        if (ports[i] != NULL)
            kobject_put(&ports[i]->object);
    kfree(ports);
    KCHECK_EQ(port_queued_by(uid, 0), 0);
}

/* Fresh review of audit 7 (K971): one program of a person can't fill its
 * account's queued-message share alone, and a program within its reserve
 * may still send when the share is full - one stuck app can't silence the
 * person's desktop. */
KTEST(one_program_cannot_fill_its_accounts_port_share_or_silence_the_rest)
{
    const size_t count = PORT_QUEUED_PER_ACCOUNT / PORT_QUEUE_MAX + 2;
    struct port **ports = kzalloc(count * sizeof *ports);
    KCHECK(ports != NULL);
    if (ports == NULL)
        return;
    bool made = true;
    for (size_t i = 0; i < count && made; i++)
        made = (ports[i] = port_create()) != NULL;
    KCHECK(made);
    const uint32_t uid = 4101;
    struct port_charge *hog = NULL, *desktop = NULL;
    if (made) {
        /* One program: refused at its own limit, far below the share. */
        uint32_t sent = 0;
        int err = 0;
        for (size_t i = 0; i < count && err == 0; i++)
            for (uint32_t m = 0; m < PORT_QUEUE_MAX && err == 0; m++)
                if ((err = port_send_held(ports[i], "h", 1, 5001, uid, 0, &hog)) == 0)
                    sent++;
        KCHECK_EQ(err, -EAGAIN);
        KCHECK_EQ(sent, PORT_QUEUED_PER_PROCESS);
        /* Fill the rest of the share from programs with no count. */
        size_t next = PORT_QUEUED_PER_PROCESS / PORT_QUEUE_MAX;
        err = 0;
        for (size_t i = next; i < count && err == 0; i++)
            for (uint32_t m = 0; m < PORT_QUEUE_MAX && err == 0; m++)
                err = port_send_as(ports[i], "o", 1, 5002, uid, 0, NULL, 0);
        KCHECK_EQ(err, -EAGAIN);
        KCHECK_EQ(port_queued_by(uid, 0), PORT_QUEUED_PER_ACCOUNT);
        /* The desktop (a program with little queued) still gets through,
         * up to its reserve; then it too waits for the share. */
        struct port *to = port_create();
        KCHECK(to != NULL);
        if (to != NULL) {
            uint32_t through = 0;
            err = 0;
            while (err == 0 && through <= PORT_QUEUED_RESERVE)
                if ((err = port_send_held(to, "d", 1, 5003, uid, 0, &desktop)) == 0)
                    through++;
            KCHECK_EQ(err, -EAGAIN);
            KCHECK_EQ(through, PORT_QUEUED_RESERVE);
            kobject_put(&to->object);
        }
        /* The programs end before their messages: the counts stay valid
         * until the last message goes. */
        port_charge_release(&hog);
        port_charge_release(&desktop);
    }
    for (size_t i = 0; i < count; i++)
        if (ports[i] != NULL)
            kobject_put(&ports[i]->object);
    kfree(ports);
    KCHECK_EQ(port_queued_by(uid, 0), 0);
}
