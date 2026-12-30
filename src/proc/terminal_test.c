/*
 * terminal_test.c - terminal windows' shells (proc/terminal.h).
 *
 * `termtest` (user/programs/termtest.c) drives a terminal the way the
 * Terminal window does - typing commands, starting programs, Ctrl+C,
 * `exit`, closing - and `terminal --selftest` checks the window's text
 * grid. Both report failures through their exit code. `termtest rawmode`
 * checks the terminal's console modes with a musl program (muslterm).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "fs/vfs.h"
#include "test/ktest.h"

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

/* K1066: kosh's background job (`spin echo &`) is not in the terminal's
 * foreground, though kosh is: every line typed at the prompt reaches
 * kosh, none the job. */
KTEST(kosh_background_job_does_not_read_the_prompts_lines)
{
    KCHECK_EQ(RUN("termtest", "kosh-background"), 0);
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
