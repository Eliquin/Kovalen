/*
 * terminal_test.c - terminal windows' shells (proc/terminal.h).
 *
 * `termtest` (user/programs/termtest.c) drives a terminal the way the
 * Terminal window does - typing commands, starting programs, Ctrl+C,
 * `exit`, closing - and `terminal --selftest` checks the window's text
 * grid. Both report failures through their exit code. `termtest rawmode`
 * checks the terminal's console modes with a musl program (muslterm).
 *
 * Audit 13: a terminal's shell is kosh, a program whose parent is the
 * program that opened the terminal - so every rule on that program is on
 * the shell and on what it starts (the root dialog's list, the app's
 * network line: src/security/apps_test.c, the account's limits). Before,
 * a kernel thread ran the kernel shell there, and its programs had no
 * parent at all.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/cred.h"
#include "security/security.h"
#include "lib/string.h"
#include "proc/programs.h"
#include "fs/vfs.h"
#include "test/ktest.h"
#include "drivers/timer.h"
#include "sched/thread.h"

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

KTEST(a_terminal_runs_a_shell_of_its_own)
{
    const void *image;
    size_t size;
    KCHECK(program_find("termtest", &image, &size));
    KCHECK_EQ(RUN("termtest"), 0);
}

/* Console modes in a terminal window (proc/console_mode.h): muslterm
 * reads a line with echo, a password without, raw keys one by one, and
 * the mode is the default again after it exits and after it crashes. */
KTEST(a_terminal_reads_raw_and_no_echo_and_puts_the_mode_back)
{
    KCHECK_EQ(RUN("termtest", "rawmode"), 0);
}

/* Audit 6: keys past a full input are refused with a short count, not
 * dropped and reported taken. */
KTEST(a_terminal_full_of_keys_says_how_many_it_took)
{
    KCHECK_EQ(RUN("termtest", "keysfull"), 0);
}

/* kosh, the shell as a program (G8d): its own checks, then driven in a
 * terminal window (termtest kosh, above). */
KTEST(kosh_passes_its_selftest)
{
    KCHECK_EQ(RUN("kosh", "--selftest"), 0);
}

KTEST(kosh_runs_in_a_terminal_window)
{
    KCHECK_EQ(RUN("termtest", "kosh"), 0);
}

/* K1081: kosh waits for its program in front on events (the program's
 * end, a Ctrl+C watch, the hang-up), not by looking 20 times a second:
 * its wake-ups over 3 s are counted, then Ctrl+C and closing the window
 * must still end the wait. */
KTEST(kosh_waits_for_its_program_without_waking_up)
{
    KCHECK_EQ(RUN("termtest", "kosh-wait"), 0);
}

/* K1066: kosh's background job (`spin echo &`) is not in the terminal's
 * foreground, though kosh is: every line typed at the prompt reaches
 * kosh, none the job. */
KTEST(kosh_background_job_does_not_read_the_prompts_lines)
{
    KCHECK_EQ(RUN("termtest", "kosh-background"), 0);
}

/* Audit 13: the terminal's shell is /bin/kosh, our child, in the folder
 * asked for (ours when that is no folder); closing the window ends it and
 * the kernel collects it - nothing stays behind, nothing is ours to wait
 * for. Under the old kernel shell there was no kosh child at all. */
KTEST(a_terminals_shell_is_kosh_a_child_of_the_window)
{
    KCHECK_EQ(RUN("termtest", "lineage"), 0);
}

/* Audit 13: a killed shell hangs its terminal up like `exit`, and the
 * background job it left there gets SIGHUP and ends. */
KTEST(a_killed_terminal_shell_hangs_up_and_its_jobs_end)
{
    KCHECK_EQ(RUN("termtest", "orphans"), 0);
}

/* K1560: a program that ends with terminals open. Its exit closes them,
 * so each shell hangs up and ends - and collects itself - while the
 * parent is still ending, at the moment it hands its children on. That
 * used to let the parent release a shell the shell had released itself
 * (freed by then: "process descriptor ... is corrupted"), found by the
 * system-call fuzzer. Many runs, so both orders come up; nothing stays. */
KTEST(a_program_ending_with_terminals_open_leaves_the_kernel_standing)
{
    struct process_info info[8];
    size_t staying = process_snapshot(info, 8);
    for (int run_no = 0; run_no < 40; run_no++) {
        KCHECK_EQ(RUN("termtest", "open-exit", "4"), 0);
        /* Its shells end on their own; the next run's four terminals
         * must fit in the account's share again. */
        uint64_t end = timer_uptime_ms() + 10000;
        while (process_snapshot(info, 8) != staying && timer_uptime_ms() < end)
            thread_sleep_ms(2);
        KCHECK_EQ(process_snapshot(info, 8), staying);
    }
}

/* Audit 13, finding 1: a program under the root dialog's mark could open
 * a terminal and type anything there, run as root by a shell outside the
 * dialog's rules. Now the shell is the program's child, and the dialog's
 * rules refuse it: SYS_TERMINAL_OPEN says -EPERM, and the security log
 * says which rule. */
KTEST(a_root_task_is_refused_a_terminal)
{
    const char *argv[] = { "termtest", "roottask" };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    uint64_t before = security_events_last();
    KCHECK_EQ(process_spawn_as("termtest", argv, 2, NULL, "/", SPAWN_ROOT_TASK, &root, &p), 0);
    if (p == NULL)
        return;
    KCHECK(p->root_task);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 0);
    static struct security_event events[64];
    size_t n = security_events_copy(events, 64, before);
    bool said = false;
    for (size_t i = 0; i < n; i++)
        said |= strstr(events[i].detail, "refused program: /bin/kosh") != NULL;
    KCHECK(said);
}

KTEST(the_terminal_text_grid_passes_its_selftest)
{
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("terminal", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("terminal", "--selftest"), 0);
}

KTEST(the_terminal_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("terminal", "--no-such-option"), 2);
}
