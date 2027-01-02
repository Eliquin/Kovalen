/*
 * kuitest_test.c - runs Kovalen UI's on-Kovalen checks: `kuitest
 * --selftest` (user/programs/kuitest.c), and the two example apps'
 * self-tests (kuicounter, kuitodo: TK3), the toolkit's benchmarks
 * once, quickly (kuibench --selftest: TK8s), and kui_run's end with a
 * task still working (kuitodo --exit-test: audit 15, X14) or one that
 * never stops (kuitodo --stuck-test: K1341).
 *
 * kuitest reads the shipped themes from /res/themes, draws the toolkit's
 * sample window in the dark and light themes at 100% and 150% with the
 * fonts from /res/fonts, and compares each picture with the reference
 * hash the host test (tests/host/kui_core_test.c) checks too: the same
 * pixels must come from the toolkit built for Kovalen as from the build
 * machine. It reports through its exit code: 0 = every check passed, else
 * the number of failed checks (each printed).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"
#include "fs/vfs.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "input/input.h"
#include "sched/thread.h"
#include "abi/program.h"
#include "proc/port.h"
#include "proc/signal.h"
#include "abi/signal.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"

#define GOLDEN_FOLDER "/disk/Kovalen Golden"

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

KTEST(the_toolkit_draws_its_sample_as_on_the_host)
{
    const void *image;
    size_t size;
    KCHECK(program_find("kuitest", &image, &size));
    /* With the host disk there, the pictures are saved for a person to see
     * (tests/run-tests.sh copies them to build/golden). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("kuitest", "--selftest", "--golden-out", GOLDEN_FOLDER), 0);
    else
        KCHECK_EQ(RUN("kuitest", "--selftest"), 0);
}

/* TK8s: the toolkit's benchmarks run on Kovalen (tiny rounds here; a
 * person runs `kuibench` on the Legion for the numbers). */
KTEST(the_toolkit_benchmarks_run_on_kovalen)
{
    const void *image;
    size_t size;
    KCHECK(program_find("kuibench", &image, &size));
    KCHECK_EQ(RUN("kuibench", "--selftest"), 0);
    KCHECK_EQ(RUN("kuibench", "--no-such-option"), 2);
}

KTEST(the_toolkit_test_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("kuitest", "--no-such-option"), 2);
}

/* TK3: the declarative apps (user/programs/kui_examples.h) run on Kovalen
 * without a screen - state, view, update, timers and undo, the same code
 * kui_run drives in a window. TK3b: the counter's self-test also loads its
 * layout file, checks it is already in canonical form, and runs the same
 * checks with the window described from the file. */
KTEST(the_toolkit_counter_example_runs)
{
    const void *image;
    size_t size;
    KCHECK(program_find("kuicounter", &image, &size));
    KCHECK_EQ(RUN("kuicounter", "--selftest"), 0);
    KCHECK_EQ(RUN("kuicounter", "--bad"), 2);
}

KTEST(the_toolkit_todo_example_runs)
{
    const void *image;
    size_t size;
    KCHECK(program_find("kuitodo", &image, &size));
    KCHECK_EQ(RUN("kuitodo", "--selftest"), 0);
}

/* TK3: kui_run with a real window. The desktop runs; `kuitodo
 * --window-test` opens its window and writes /tmp/kuitodo.ready; we then
 * press keys as the keyboard driver would - Tab (the text box), "milk",
 * Enter (added), Ctrl+Z (undone) - and it exits 0 once its view has seen
 * both (its own timer checks). This is the whole path: the window, the
 * keys turned into characters and shortcuts, the loop, a timer, undo. */
static bool todo_ready(void)
{
    struct file_info info;
    return vfs_stat("/tmp/kuitodo.ready", &info) == 0;
}

static void press(uint32_t key)
{
    input_report_key(key, true);
    input_report_key(key, false);
    thread_sleep_ms(40);
}

KTEST(the_toolkit_runs_an_app_in_a_window)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    vfs_unlink("/tmp/kuitodo.ready");
    input_reset_state();
    static const char *const desktop_argv[] = { "desktop" };
    struct process *desktop;
    KCHECK_EQ(process_spawn_flags("desktop", desktop_argv, 1, NULL, "/", SPAWN_FOREGROUND,
                                  &desktop), 0);
    if (desktop == NULL)
        return;
    /* until it publishes its port: a program started before that finds no
     * desktop and tries the screen itself, which is busy (frames_test.c) */
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    static const char *const argv[] = { "kuitodo", "--window-test" };
    struct process *app = NULL;
    KCHECK_EQ(process_spawn("kuitodo", argv, 2, NULL, &app), 0);
    int code = -1;
    if (app != NULL) {
        for (int i = 0; i < 400 && !todo_ready(); i++)
            thread_sleep_ms(50);
        KCHECK(todo_ready());
        thread_sleep_ms(300);           /* the window has the keyboard */
        press(KEY_TAB);
        press(KEY_M);
        press(KEY_I);
        press(KEY_L);
        press(KEY_K);
        press(KEY_ENTER);
        input_report_key(KEY_LEFT_CTRL, true);
        press(KEY_Z);
        input_report_key(KEY_LEFT_CTRL, false);
        if (process_wait(app, &code, false, timer_deadline_ms(25000)) != 0) {
            process_kill(app);
            process_wait(app, &code, false, WAIT_FOREVER);
            code = -1;
        }
        process_release(app);
    }
    KCHECK_EQ(code, 0);
    process_kill(desktop);
    int desktop_code;
    process_wait(desktop, &desktop_code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    vfs_unlink("/tmp/kuitodo.ready");
    input_reset_state();
}

/* Audit 15, X14: kui_run closes its windows before it waits for a task
 * still at work. `kuitodo --exit-test` quits with a task running; the task,
 * once kui_run waits for it, asks the desktop whether the window is still
 * listed and writes the answer: "closed" (before the fix, "shown": a stuck
 * task kept a frozen window on the screen). */
static bool exited_text(char *out, size_t size)
{
    void *data = NULL;
    size_t n = 0;
    if (vfs_read_whole("/tmp/kuitodo.exited", size - 1, &data, &n) < 0)
        return false;
    memcpy(out, data, n);
    out[n] = 0;
    kfree(data);
    return true;
}

KTEST(the_toolkit_closes_its_windows_before_waiting_for_tasks)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    vfs_unlink("/tmp/kuitodo.exited");
    static const char *const desktop_argv[] = { "desktop" };
    struct process *desktop;
    KCHECK_EQ(process_spawn_flags("desktop", desktop_argv, 1, NULL, "/", SPAWN_FOREGROUND,
                                  &desktop), 0);
    if (desktop == NULL)
        return;
    for (int i = 0; i < 200; i++) {     /* until it publishes its port */
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    static const char *const argv[] = { "kuitodo", "--exit-test" };
    struct process *app = NULL;
    KCHECK_EQ(process_spawn("kuitodo", argv, 2, NULL, &app), 0);
    int code = -1;
    if (app != NULL) {
        if (process_wait(app, &code, false, timer_deadline_ms(25000)) != 0) {
            process_kill(app);
            process_wait(app, &code, false, WAIT_FOREVER);
            code = -1;
        }
        process_release(app);
    }
    KCHECK_EQ(code, 0);
    char seen[16] = "";
    KCHECK(exited_text(seen, sizeof seen));
    KCHECK(strcmp(seen, "closed") == 0);
    if (strcmp(seen, "closed") != 0)
        kprintf("kuitodo --exit-test: the window was %s while kui_run waited for its task\n",
                seen[0] != 0 ? seen : "(not written)");
    process_kill(desktop);
    int desktop_code;
    process_wait(desktop, &desktop_code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    vfs_unlink("/tmp/kuitodo.exited");
}

/* K1341: kui_run's end with a task whose work never returns and never asks
 * whether to stop (as one blocked in I/O): `kuitodo --stuck-test` quits
 * with 7. kui_run waits KUI__TASK_END_MS (5 s) for the task, then ends the
 * process itself with that code - before the fix it waited for ever (the
 * process killed here at 25 s), and it must not return to main either
 * (which would end with 3). */
KTEST(the_toolkit_ends_a_program_whose_task_never_stops)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    static const char *const desktop_argv[] = { "desktop" };
    struct process *desktop;
    KCHECK_EQ(process_spawn_flags("desktop", desktop_argv, 1, NULL, "/", SPAWN_FOREGROUND,
                                  &desktop), 0);
    if (desktop == NULL)
        return;
    for (int i = 0; i < 200; i++) {     /* until it publishes its port */
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    static const char *const argv[] = { "kuitodo", "--stuck-test" };
    struct process *app = NULL;
    KCHECK_EQ(process_spawn("kuitodo", argv, 2, NULL, &app), 0);
    int code = -1;
    uint64_t took = 0;
    if (app != NULL) {
        uint64_t started = timer_uptime_ms();
        if (process_wait(app, &code, false, timer_deadline_ms(25000)) != 0) {
            process_kill(app);
            process_wait(app, &code, false, WAIT_FOREVER);
            code = -1;
        }
        took = timer_uptime_ms() - started;
        process_release(app);
    }
    process_kill(desktop);
    int desktop_code;
    process_wait(desktop, &desktop_code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    if (code != 7)
        kprintf("kuitodo --stuck-test: exit code %d after %llu ms\n", code,
                (unsigned long long)took);
    KCHECK_EQ(code, 7);
    KCHECK(took >= 5000);               /* the task had its time */
}

/* kui 1.15 (audit 18 H1): a kui app ended from outside - the shutdown or
 * Task Manager's End send SIGTERM - gets its last message and ends as if
 * closed, instead of dying at once with its unsaved work. `kuitodo
 * --terminate-test` asks for kui_on_terminate and sleeps in kui_run with
 * nothing due; SIGTERM must wake it, its update must see the message once
 * and kui_run must return: exit 0. Before 1.15: EXIT_KILLED. */
static bool terminate_ready(void)
{
    struct file_info info;
    return vfs_stat("/tmp/kuitodo.terminate-ready", &info) == 0;
}

KTEST(the_toolkit_gives_an_app_ended_from_outside_its_last_message)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    vfs_unlink("/tmp/kuitodo.terminate-ready");
    static const char *const desktop_argv[] = { "desktop" };
    struct process *desktop;
    KCHECK_EQ(process_spawn_flags("desktop", desktop_argv, 1, NULL, "/", SPAWN_FOREGROUND,
                                  &desktop), 0);
    if (desktop == NULL)
        return;
    for (int i = 0; i < 200; i++) {     /* until it publishes its port */
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    static const char *const argv[] = { "kuitodo", "--terminate-test" };
    struct process *app = NULL;
    KCHECK_EQ(process_spawn("kuitodo", argv, 2, NULL, &app), 0);
    int code = -1;
    if (app != NULL) {
        for (int i = 0; i < 400 && !terminate_ready(); i++)
            thread_sleep_ms(50);
        KCHECK(terminate_ready());
        thread_sleep_ms(300);           /* asleep in kui_run, nothing due */
        KCHECK_EQ(signal_send_kernel(app, SIGTERM, 0), 0);
        if (process_wait(app, &code, false, timer_deadline_ms(15000)) != 0) {
            process_kill(app);
            process_wait(app, &code, false, WAIT_FOREVER);
            code = -1;
        }
        process_release(app);
    }
    if (code != 0)
        kprintf("kuitodo --terminate-test: exit code %d (EXIT_KILLED is %d)\n", code,
                EXIT_KILLED);
    KCHECK_EQ(code, 0);
    process_kill(desktop);
    int desktop_code;
    process_wait(desktop, &desktop_code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    vfs_unlink("/tmp/kuitodo.terminate-ready");
}
