/*
 * termtest - tests terminals (proc/terminal.h) the way the Terminal
 * window uses them: open one, type into it, read what its shell - kosh,
 * a program of ours (audit 13) - prints.
 *
 *   - the shell greets and shows a prompt
 *   - a command's output arrives ("echo")
 *   - each terminal's shell has its own working directory, and tells
 *     the window about it (ESC ] 7) at every prompt
 *   - Tab completes a command, Ctrl+R finds an earlier line
 *   - a running program's name becomes the title (ESC ] 0)
 *   - a program started from it prints into it, and reads what is typed
 *     there (it is the terminal's foreground)
 *   - Ctrl+C (a key event) stops the program; one that handles SIGINT
 *     gets the signal instead, each time
 *   - a window whose program is in the background (termtest is: the
 *     kernel tests start it so) can't switch the machine off, restart it
 *     or end other programs through its shell
 *   - `exit` ends the shell: the handle reports HUNG_UP, reads -EPIPE
 *   - closing the handle ends the shell too (the window was closed)
 *
 * `termtest rawmode`: the terminal's console modes (proc/console_mode.h)
 * with muslterm (user/musl/tests/muslterm.c), a musl program using
 * termios: a line read with echo and editing, a password read without
 * echo (it must never show), raw keys one by one (an arrow as ESC [ A,
 * Ctrl+C as a byte), and kosh's own prompt mode back - SYS_CONSOLE_MODE
 * on the terminal's handle, nobody else's mode kept - after it exits and
 * after it crashes; Ctrl+C then stops a program, as before.
 *
 * `termtest kosh`: kosh driven in the window: arguments with quotes, a
 * variable, && and ||, output into a file and a file as input, Ctrl+C at
 * the prompt (the line is forgotten) and while a program runs (it stops,
 * kosh stays), a background job listed and ended by `exit`, and the
 * terminal's mode back to the default after it.
 *
 * `termtest kosh-background`: a background job of kosh that reads the
 * console (`spin echo &`) gets none of the lines typed at kosh's prompt
 * - kosh runs every one of them - and is ended by `exit` (K1066).
 *
 * `termtest lineage` (audit 13): the terminal's shell is /bin/kosh, a
 * program whose parent is the window's program (us), running as us in
 * the folder asked for; closing the window ends it, and the kernel
 * collects it (it is never ours to wait for).
 *
 * `termtest roottask` (audit 13, finding 1): started as a root task (the
 * root dialog's mark, by the kernel test), a terminal is refused: its
 * shell is a program the root dialog's rules don't allow (-EPERM).
 *
 * `termtest orphans` (audit 13): a shell that is killed (not `exit`)
 * hangs its terminal up all the same, and its background job, left in
 * the terminal, gets SIGHUP and ends.
 *
 * `termtest open-exit N` (K1560): open N terminals and end at once with
 * their handles open. The exit closes them, so the shells hang up and end
 * - and collect themselves - while this, their parent, is still ending.
 * The kernel test runs it many times over; it used to find a shell freed
 * while the ending parent still held it (a kernel panic).
 *
 * `termtest su NAME PASSWORD`: `su` (G8d stage 4) typed into kosh in a
 * terminal window: the password asked without being shown, a shell as
 * NAME that has the keyboard (whoami), `exit` back to the first one, and
 * a wrong password refused. The kernel test starts it in the foreground
 * (src/session/run_as_test.c); the password is an argument only because
 * this is a test program.
 *
 * Exit code: the number of failed checks. The kernel runs it
 * (terminal_test.c).
 */
#include "kovalen.h"

#define WAIT_MS 10000

static int failures;
static char output[16384];
static size_t output_length;

static void fail(const char *what)
{
    failures++;
    printf("termtest FAILED: %s\n", what);
    printf("    output so far: \"%s\"\n", output);
}

/* Read the shell's output until `text` has appeared in it (searching
 * from what has not been matched yet), or the shell ended / time ran out. */
static bool expect(int h, const char *text)
{
    static size_t searched;
    uint64_t start = uptime_ms();
    for (;;) {
        char *found = strstr(output + searched, text);
        if (found != NULL) {
            searched = (size_t)(found - output) + strlen(text);
            return true;
        }
        if (uptime_ms() - start > WAIT_MS)
            return false;
        struct handle_wait item = { .handle = h, .wanted = HANDLE_READABLE };
        handle_wait(&item, 1, 200);
        char buffer[1024];
        long n = terminal_read(h, buffer, sizeof buffer);
        if (n < 0)
            return false;
        if (output_length + (size_t)n >= sizeof output) {
            /* Keep the newest half. */
            size_t keep = sizeof output / 2;
            memmove(output, output + output_length - keep, keep);
            output_length = keep;
            searched = 0;
        }
        memcpy(output + output_length, buffer, (size_t)n);
        output_length += (size_t)n;
        output[output_length] = '\0';
    }
}

static void type(int h, const char *text)
{
    long n = terminal_write(h, text, strlen(text), TERMINAL_INPUT_TEXT);
    if (n != (long)strlen(text))
        fail("typing was not taken whole");
}

/* A key event, as the Terminal window sends one. */
static void press(int h, uint16_t key, uint32_t codepoint, uint32_t modifiers)
{
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_EVENT_KEY;
    e.action = KEY_ACTION_PRESS;
    e.key = key;
    e.codepoint = codepoint;
    e.modifiers = modifiers;
    if (terminal_write(h, &e, sizeof e, TERMINAL_INPUT_KEYS) != (long)sizeof e)
        fail("a key event was not taken");
}

static void press_ctrl_c(int h)
{
    press(h, KEY_C, 'c', MOD_LEFT_CTRL);
}

/* The terminal's mode is the default again: nobody's mode kept. */
static void check_default_mode(int h, const char *when)
{
    struct console_mode mode;
    memset(&mode, 0xff, sizeof mode);
    char what[96];
    snprintf(what, sizeof what, "the terminal's mode is not the default %s", when);
    if (terminal_mode(h, &mode) != 0 || mode.flags != CONSOLE_MODE_DEFAULT ||
        mode.min != 1 || mode.time != 0 || mode.depth != 0)
        fail(what);
}

/* kosh's own mode at its prompt (raw, no signals: it edits the line and
 * takes Ctrl+C as a byte), and nobody else's kept under it. */
static void check_prompt_mode(int h, const char *when)
{
    struct console_mode mode;
    memset(&mode, 0xff, sizeof mode);
    char what[96];
    snprintf(what, sizeof what, "the terminal's mode is not kosh's prompt mode %s", when);
    if (terminal_mode(h, &mode) != 0 || mode.flags != 0 || mode.min != 1 || mode.time != 0 ||
        mode.depth != 1)
        fail(what);
}

/* Read until the shell has ended: -EPIPE, and the handle says HUNG_UP. */
static bool ended(int h)
{
    uint64_t start = uptime_ms();
    long n = 0;
    char buffer[256];
    while (uptime_ms() - start < WAIT_MS && (n = terminal_read(h, buffer, sizeof buffer)) >= 0)
        sleep_ms(20);
    struct handle_wait item = { .handle = h, .wanted = HANDLE_READABLE };
    return n == -EPIPE && handle_wait(&item, 1, 0) >= 1 && (item.ready & HANDLE_HUNG_UP);
}

/* Our child named `name` (the newest), or 0. */
static int64_t child_named(const char *name)
{
    static struct process_entry list[128];
    long n = process_list(list, 128);
    int64_t found = 0;
    for (long i = 0; i < n; i++)
        if (list[i].parent_pid == getpid() && list[i].state == PROCESS_ENTRY_RUNNING &&
            strcmp(list[i].name, name) == 0)
            found = list[i].pid;
    return found;
}

/* Is process `pid` still listed (running, or ended and not collected)? */
static bool listed(int64_t pid)
{
    static struct process_entry list[128];
    long n = process_list(list, 128);
    for (long i = 0; i < n; i++)
        if (list[i].pid == pid)
            return true;
    return false;
}

static int rawmode(void)
{
    int h = terminal_open("/");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "kovalen"))
        fail("no prompt");
    check_prompt_mode(h, "at the start");
    struct console_mode mode;
    if (console_mode(CONSOLE_MODE_GET, &mode) != 0)
        fail("CONSOLE_MODE_GET on our own console");
    if (terminal_mode(99, &mode) != -EBADF)
        fail("CONSOLE_MODE_GET_TERMINAL of a bad handle");

    /* A Linux program's default: lines, echoed and edited as typed. */
    type(h, "muslterm line\n");
    if (!expect(h, "muslterm: name?"))
        fail("muslterm line did not start");
    type(h, "hellp\bo wo");
    press(h, KEY_LEFT, 0, 0);           /* left out of the line */
    type(h, "rld\n");
    if (!expect(h, "hellp\b \bo world\n"))
        fail("the line was not echoed as typed and edited");
    if (!expect(h, "muslterm: type ctrl-d"))
        fail("muslterm line did not read its line");
    press(h, KEY_D, 'd', MOD_LEFT_CTRL);
    if (!expect(h, "muslterm: line passed") || !expect(h, "kovalen"))
        fail("muslterm line");
    check_prompt_mode(h, "after muslterm line");

    /* A password: read, never shown. */
    type(h, "muslterm secret\n");
    if (!expect(h, "muslterm: password?"))
        fail("muslterm secret did not start");
    /* Its mode alone: kosh gave its prompt's back before it started. */
    if (terminal_mode(h, &mode) != 0 || mode.flags != (CONSOLE_LINE_MODE | CONSOLE_SIGNALS) ||
        mode.depth != 1)
        fail("no-echo line mode while the password is asked");
    type(h, "hunter2\n");
    if (!expect(h, "muslterm: secret passed") || !expect(h, "kovalen"))
        fail("muslterm secret");
    if (strstr(output, "hunter2") != NULL)
        fail("the password was shown");
    check_prompt_mode(h, "after muslterm secret");

    /* Raw: keys one by one. */
    type(h, "muslterm raw\n");
    if (!expect(h, "muslterm: type a"))
        fail("muslterm raw did not start");
    if (terminal_mode(h, &mode) != 0 || mode.flags != CONSOLE_ENTER_CR || mode.min != 1)
        fail("raw mode while muslterm raw reads");
    type(h, "a");
    if (!expect(h, "muslterm: type up"))
        fail("muslterm raw: 'a'");
    press(h, KEY_UP, 0, 0);
    if (!expect(h, "muslterm: type ctrl-c"))
        fail("muslterm raw: Up");
    press_ctrl_c(h);                    /* a byte now, not a stop */
    if (!expect(h, "muslterm: type enter"))
        fail("muslterm raw: Ctrl+C");
    press(h, KEY_ENTER, 0, 0);
    if (!expect(h, "muslterm: type b"))
        fail("muslterm raw: Enter");
    type(h, "b");
    if (!expect(h, "muslterm: raw passed") || !expect(h, "kovalen"))
        fail("muslterm raw");
    check_prompt_mode(h, "after muslterm raw (it did not put it back)");

    /* A crash in raw mode: put back all the same. */
    type(h, "muslterm crash\n");
    if (!expect(h, "muslterm: raw, crashing") || !expect(h, "kovalen"))
        fail("muslterm crash");
    check_prompt_mode(h, "after muslterm crashed");

    /* The shell as ever: it echoes, and Ctrl+C stops a program. */
    type(h, "echo still here\n");
    if (!expect(h, "echo still here") || !expect(h, "still here\n"))
        fail("the shell's echo after raw mode");
    type(h, "spin\n");
    sleep_ms(300);
    press_ctrl_c(h);
    if (!expect(h, "^C") || !expect(h, "kovalen"))
        fail("Ctrl+C after raw mode");
    handle_close(h);
    if (failures == 0)
        printf("termtest rawmode: all checks passed\n");
    return failures;
}

/* termtest kosh (above). */
/* `termtest keysfull` (audit 6): keys sent while the shell is busy and
 * its input is full are not taken - and the call says so, so the window
 * can send them later. Before, all were reported taken and most dropped. */
static int keysfull(void)
{
    int h = terminal_open("/");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "kovalen"))
        fail("no prompt");
    type(h, "sleep 3\n");              /* busy: nobody reads the input */
    sleep_ms(500);
    static struct input_event keys[3000];
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        keys[i].type = INPUT_EVENT_KEY;
        keys[i].action = KEY_ACTION_PRESS;
        keys[i].key = KEY_A;
        keys[i].codepoint = 'a';
    }
    long n = terminal_write(h, keys, sizeof keys, TERMINAL_INPUT_KEYS);
    printf("termtest keysfull: %ld of %zu bytes taken\n", n, sizeof keys);
    if (n <= 0 || n >= (long)sizeof keys)
        fail("a full input took every key (or none)");
    if (n % (long)sizeof keys[0] != 0)
        fail("a short count that is not whole events");
    handle_close(h);
    return failures;
}

static int kosh_mode(void)
{
    int h = terminal_open("/bin");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "Kovalen shell.") || !expect(h, "@kovalen:/bin# "))
        fail("kosh did not start with its prompt");

    type(h, "hello one 'two words'\n");
    if (!expect(h, "\"one\" \"two words\""))
        fail("kosh: quoted arguments");
    type(h, "KOSH_W=from-var; hello $KOSH_W\n");
    if (!expect(h, "\"from-var\""))
        fail("kosh: a variable");
    type(h, "kosh -c 'exit 5' && hello not-me || hello after-or\n");
    if (!expect(h, "\"after-or\""))
        fail("kosh: && and ||");
    if (strstr(output, "not-me\"") != NULL)
        fail("kosh: && ran after a failure");

    /* Output into a file, then the file as kosh's input: its first word
     * ("Hello") is then a program kosh can't find. */
    type(h, "hello > /tmp/termtest-kosh.txt && kosh < /tmp/termtest-kosh.txt\n");
    if (!expect(h, "there is no program 'Hello'"))
        fail("kosh: > and < with a file");

    /* Ctrl+C at the prompt forgets the line. */
    type(h, "half a line");
    sleep_ms(200);
    press_ctrl_c(h);
    if (!expect(h, "^C"))
        fail("kosh: Ctrl+C at the prompt");
    type(h, "hello after-ctrl-c\n");
    if (!expect(h, "\"after-ctrl-c\""))
        fail("kosh: the line after Ctrl+C");
    if (strstr(output, "\"half\"") != NULL)
        fail("kosh: Ctrl+C did not forget the line");

    /* A background job, started first: a Ctrl+C for the program in
     * front must not reach it (K892). */
    type(h, "spin sleep &\n");
    if (!expect(h, "[1] "))
        fail("kosh: a background job's number");

    /* Ctrl+C while a program runs stops it; kosh stays, and the
     * background job is not the press's (K892). */
    type(h, "spin\n");
    sleep_ms(500);
    press_ctrl_c(h);
    if (!expect(h, "^C"))
        fail("kosh: Ctrl+C while a program runs");
    type(h, "hello still-here\n");
    if (!expect(h, "\"still-here\""))
        fail("kosh: the prompt after Ctrl+C stopped a program");

    /* The background job still runs: listed ("[1] process N: ..."; an
     * ended one is reported "[1] spin sleep: ..." instead), then ended
     * with kosh. */
    type(h, "jobs\n");
    if (!expect(h, "[1] process ") || !expect(h, "spin sleep"))
        fail("kosh: jobs (the Ctrl+C for the program in front ended the background job)");
    type(h, "exit\n");
    if (!expect(h, "Ending 1 background job."))
        fail("kosh: exit ends the background job");
    if (!ended(h))
        fail("kosh: exit did not hang the terminal up");
    check_default_mode(h, "after kosh");
    file_delete("/tmp/termtest-kosh.txt");
    handle_close(h);
    return failures;
}

/* The wake-ups of program `pid`'s threads so far, all kinds (HWINFO_WAKEUPS,
 * not rounded: termtest runs as root in the tests). -1: not listed. */
static int64_t wakeups_of(int64_t pid)
{
    static struct hwinfo_wakeups w;
    if (hwinfo(HWINFO_WAKEUPS, &w, sizeof w, 0) < 0)
        return -1;
    int64_t sum = -1;
    for (uint32_t i = 0; i < w.thread_count && i < HWINFO_WAKEUP_THREADS_MAX; i++)
        if (w.threads[i].pid == pid)
            sum = (sum < 0 ? 0 : sum) + (int64_t)w.threads[i].wakeups;
    return sum;
}

/* termtest kosh-wait (K1081): kosh waiting for a program in front sleeps
 * until it ends, Ctrl+C is pressed or the window closes - it looked 20
 * times a second. Its wake-ups over 3 s of `sleep 5` are counted (each
 * of the old looks was one), then a Ctrl+C must still stop the program
 * at once, and closing the window during a wait must end kosh. */
static int kosh_wait(void)
{
    int h = terminal_open("/bin");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "Kovalen shell.") || !expect(h, "@kovalen:/bin# "))
        fail("kosh did not start with its prompt");
    int64_t shell = child_named("kosh");
    if (shell <= 0)
        fail("no kosh of ours");
    type(h, "sleep 5\n");
    sleep_ms(300);                                  /* it waits now */
    int64_t before = wakeups_of(shell);
    sleep_ms(3000);
    int64_t after = wakeups_of(shell);
    printf("termtest kosh-wait: kosh woke %lld times in 3 s of a program in front\n",
           (long long)(after - before));
    /* A few are fine (the terminal's own traffic); a look every 50 ms
     * would be 60. */
    if (before < 0 || after < 0 || after - before > 10)
        fail("kosh: the foreground wait wakes up while nothing happens");
    uint64_t pressed = uptime_ms();
    press_ctrl_c(h);
    if (!expect(h, "^C") || !expect(h, "@kovalen:/bin# "))
        fail("kosh: Ctrl+C during an event wait");
    if (uptime_ms() - pressed > 1500)
        fail("kosh: Ctrl+C took more than 1.5 s to stop the program");
    /* The window closes while kosh waits: the watch says hung up, kosh
     * ends the program and itself. */
    type(h, "sleep 30\n");
    sleep_ms(300);
    handle_close(h);
    uint64_t start = uptime_ms();
    while (shell > 0 && listed(shell) && uptime_ms() - start < WAIT_MS)
        sleep_ms(20);
    if (shell > 0 && listed(shell))
        fail("kosh: closing the window during a wait did not end it");
    if (failures == 0)
        printf("termtest kosh-wait: all checks passed\n");
    return failures;
}

/* termtest kosh-background (above). */
static int kosh_background(void)
{
    int h = terminal_open("/bin");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "Kovalen shell.") || !expect(h, "@kovalen:/bin# "))
        fail("kosh did not start with its prompt");
    type(h, "spin echo &\n");
    if (!expect(h, "[1] ") || !expect(h, "@kovalen:/bin# "))
        fail("kosh: the background reader's job number");
    /* Each line after the job has had time to sit down to read: while it
     * counted as in front, it raced kosh for every one of them. */
    static const char *const lines[] = { "first", "second", "third", "fourth", "fifth" };
    for (size_t i = 0; i < sizeof lines / sizeof lines[0]; i++) {
        sleep_ms(100);
        char line[64], answer[64];
        snprintf(line, sizeof line, "hello bg-%s\n", lines[i]);
        snprintf(answer, sizeof answer, "\"bg-%s\"", lines[i]);
        type(h, line);
        if (!expect(h, answer))
            fail("kosh: a line typed at the prompt did not reach kosh");
    }
    if (strstr(output, "spin got:") != NULL)
        fail("kosh: the background job read the lines typed at kosh's prompt");
    type(h, "exit\n");
    if (!expect(h, "Ending 1 background job."))
        fail("kosh: exit ends the background job");
    if (!ended(h))
        fail("kosh: exit did not hang the terminal up");
    handle_close(h);
    return failures;
}

static int su_mode(const char *name, const char *password)
{
    struct account_entry me;
    if (identity(&me) < 0)
        return 1;
    int h = terminal_open("/");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "Kovalen shell.") || !expect(h, "kovalen"))
        fail("kosh did not start");
    char line[96];
    snprintf(line, sizeof line, "su %s\n", name);
    type(h, line);
    snprintf(line, sizeof line, "Password for %s: ", name);
    if (!expect(h, line))
        fail("su: no password prompt");
    sleep_ms(200);
    snprintf(line, sizeof line, "%s\n", password);
    type(h, line);
    if (!expect(h, "Kovalen shell."))
        fail("su: no shell as the account");
    if (strstr(output, password) != NULL)
        fail("su: the password was shown");
    /* whoami's answer (and the prompt after it) names the account. */
    type(h, "whoami\n");
    if (!expect(h, "whoami") || !expect(h, name))
        fail("su: whoami in the new shell");
    type(h, "exit\n");
    sleep_ms(300);
    type(h, "whoami\n");
    if (!expect(h, "whoami") || !expect(h, me.name))
        fail("su: exit did not come back to the first shell");
    /* A wrong password: refused, and nothing started. */
    snprintf(line, sizeof line, "su %s\n", name);
    type(h, line);
    if (!expect(h, "Password for "))
        fail("su: no prompt the second time");
    sleep_ms(200);
    type(h, "not the password\n");
    if (!expect(h, "wrong password"))
        fail("su: a wrong password was not refused");
    type(h, "exit\n");
    if (!ended(h))
        fail("exit did not hang the terminal up");
    handle_close(h);
    return failures;
}

/* termtest lineage (above). */
static int lineage(void)
{
    int h = terminal_open("/bin");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "@kovalen:/bin"))
        fail("no prompt in the folder asked for");
    int64_t shell = child_named("kosh");
    if (shell <= 0)
        fail("the terminal's shell is not a kosh of ours (our child)");
    /* Not ours to collect: the kernel does, when it ends. */
    int code = 0;
    if (shell > 0 && wait_child_no_hang(shell, &code) != -EAGAIN)
        fail("the running shell answered a wait as if it had ended");
    /* A folder that is not one, and one that doesn't exist: the shell
     * starts in ours instead (getcwd), never nowhere. */
    char here[FILE_PATH_MAX];
    if (getcwd(here, sizeof here) < 0)
        fail("getcwd");
    int h2 = terminal_open("/bin/kosh");
    char prompt[FILE_PATH_MAX + 16];
    snprintf(prompt, sizeof prompt, "@kovalen:%s", here);
    if (h2 < 0 || !expect(h2, prompt))
        fail("a terminal asked to start in a file does not start in the opener's folder");
    if (h2 >= 0)
        handle_close(h2);
    /* The window closes: its shell ends, and nothing of it stays. */
    handle_close(h);
    uint64_t start = uptime_ms();
    while (shell > 0 && listed(shell) && uptime_ms() - start < WAIT_MS)
        sleep_ms(20);
    if (shell > 0 && listed(shell))
        fail("closing the window did not end its shell (or it was left uncollected)");
    if (shell > 0 && wait_child_no_hang(shell, &code) != -ECHILD)
        fail("the ended shell is still a child of ours to collect");
    if (failures == 0)
        printf("termtest lineage: all checks passed\n");
    return failures;
}

/* termtest roottask (above). */
static int roottask(void)
{
    if (process_is_root_task() != 1) {
        printf("termtest FAILED: not started as a root task\n");
        return 1;
    }
    int h = terminal_open("/");
    if (h != -EPERM) {
        printf("termtest FAILED: a root task opened a terminal (%d)\n", h);
        if (h >= 0) {
            /* The escape the audit found: anything typed would run as
             * root, outside the root dialog's rules. */
            handle_close(h);
        }
        return 1;
    }
    printf("termtest roottask: refused, as it must be\n");
    return 0;
}

/* termtest orphans (above). */
static int orphans(void)
{
    int h = terminal_open("/");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "kovalen"))
        fail("no prompt");
    type(h, "spin sleep &\n");
    /* kosh says "[1] PID" (user/programs/kosh/run.c). */
    if (!expect(h, "[1] ") || !expect(h, "\n"))
        fail("no background job");
    const char *at = strstr(output, "[1] ");
    char number[24] = "";
    int64_t job = 0;
    if (at != NULL) {
        size_t i = 0;
        for (at += 4; *at >= '0' && *at <= '9' && i < sizeof number - 1; at++)
            number[i++] = *at;
        if (!parse_int(number, &job))
            job = 0;
    }
    int64_t shell = child_named("kosh");
    if (job <= 0 || shell <= 0) {
        fail("the job's or the shell's pid");
        handle_close(h);
        return failures;
    }
    /* Killed, not `exit`: kosh has no chance to stop its job. */
    if (signal_send(shell, SIGKILL) != 0)
        fail("killing our own shell");
    if (!ended(h))
        fail("a killed shell did not hang its terminal up");
    uint64_t start = uptime_ms();
    while (listed(job) && uptime_ms() - start < WAIT_MS)
        sleep_ms(20);
    if (listed(job))
        fail("the killed shell's background job did not end (no SIGHUP)");
    handle_close(h);
    if (failures == 0)
        printf("termtest orphans: all checks passed\n");
    return failures;
}

static int open_exit(int64_t count)
{
    for (int64_t i = 0; i < count; i++) {
        int h = terminal_open("/");
        if (h < 0) {
            printf("termtest FAILED: terminal_open: %s\n", error_name(h));
            return 1;
        }
    }
    return 0;                           /* the exit closes them */
}

int main(int argc, char **argv)
{
    int64_t count;
    if (argc == 3 && strcmp(argv[1], "open-exit") == 0 && parse_int(argv[2], &count) &&
        count > 0 && count <= 8)
        return open_exit(count);
    if (argc > 1 && strcmp(argv[1], "lineage") == 0)
        return lineage();
    if (argc > 1 && strcmp(argv[1], "roottask") == 0)
        return roottask();
    if (argc > 1 && strcmp(argv[1], "orphans") == 0)
        return orphans();
    if (argc == 4 && strcmp(argv[1], "su") == 0)
        return su_mode(argv[2], argv[3]);
    if (argc > 1 && strcmp(argv[1], "rawmode") == 0)
        return rawmode();
    if (argc > 1 && strcmp(argv[1], "kosh") == 0)
        return kosh_mode();
    if (argc > 1 && strcmp(argv[1], "kosh-wait") == 0)
        return kosh_wait();
    if (argc > 1 && strcmp(argv[1], "kosh-background") == 0)
        return kosh_background();
    if (argc > 1 && strcmp(argv[1], "keysfull") == 0)
        return keysfull();
    int h = terminal_open("/bin");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "kovalen"))
        fail("no prompt");

    type(h, "echo hello from the terminal\n");
    if (!expect(h, "hello from the terminal\n"))
        fail("echo's output");

    /* The working directory is this shell's own ("/bin", as asked). */
    type(h, "pwd\n");
    if (!expect(h, "/bin\n"))
        fail("the terminal's own working directory");
    /* Each prompt tells the window the folder (ESC ] 7) and a title. */
    if (!expect(h, "\x1b]7;file://kovalen/bin\x07\x1b]0;/bin\x07"))
        fail("the prompt's working-directory escape code");

    /* Tab completes a command name; Ctrl+R finds an earlier line. */
    type(h, "ech\t");
    if (!expect(h, "echo "))
        fail("Tab did not complete 'ech'");
    type(h, "completed\n");
    if (!expect(h, "completed\n"))
        fail("the completed command's output");
    type(h, "\x12" "from the\n");
    if (!expect(h, "(search)'from the': echo hello from the terminal") ||
        !expect(h, "hello from the terminal\n"))
        fail("Ctrl+R did not find and run the earlier line");

    /* A program prints into the terminal and reads from it. */
    type(h, "greet\n");
    if (!expect(h, "\x1b]0;greet\x07"))
        fail("the title while a program runs");
    if (!expect(h, "What's your name?"))
        fail("greet's question");
    type(h, "Terminal\n");
    if (!expect(h, "Hello, Terminal!"))
        fail("greet read what was typed in the terminal");
    type(h, "quit\n");
    if (!expect(h, "kovalen"))
        fail("the prompt after greet");

    /* Ctrl+C stops the foreground program. */
    type(h, "spin\n");
    sleep_ms(300);
    press_ctrl_c(h);
    if (!expect(h, "^C"))
        fail("Ctrl+C was not noticed");
    if (!expect(h, "kovalen"))
        fail("the prompt after Ctrl+C");

    /* Ctrl+C is SIGINT (K3): a program that handles it gets it each time
     * and decides for itself - this one goes on until the second. */
    type(h, "signaltest ctrlc\n");
    if (!expect(h, "signaltest: press Ctrl+C"))
        fail("signaltest ctrlc did not start");
    press_ctrl_c(h);
    if (!expect(h, "signaltest: caught SIGINT 1"))
        fail("the first Ctrl+C did not reach the handler");
    press_ctrl_c(h);
    if (!expect(h, "signaltest: caught SIGINT 2, done"))
        fail("the second Ctrl+C did not reach the handler");
    if (!expect(h, "kovalen"))
        fail("the prompt after a program that handled Ctrl+C");

    /* From the background, the kernel refuses what a window in front
     * may do (threat 3): restarting, ending a program that isn't the
     * caller's child. The shell's programs are the window's (its
     * parent), so they are in the background with it. Should the check
     * ever fail, the machine restarts or this program dies: the kernel
     * tests notice either. */
    type(h, "reboot\n");
    if (!expect(h, "only root or the program in the foreground may"))
        fail("reboot from a background window was not refused");
    char line[64];
    snprintf(line, sizeof line, "kill %ld\n", (long)getpid());
    type(h, line);
    if (!expect(h, "not allowed - a program that isn't yours"))
        fail("ending another program from a background window was not refused");

    /* exit: the shell ends, the handle says so. */
    type(h, "exit\n");
    if (!ended(h))
        fail("reading after exit did not give -EPIPE with HUNG_UP");
    handle_close(h);
    char buffer[256];

    /* A second one, closed while its shell waits for a line: the shell
     * must end (nothing to check from here but that nothing breaks). */
    h = terminal_open(NULL);
    if (h < 0) {
        fail("a second terminal");
    } else {
        expect(h, "kovalen");
        handle_close(h);
    }

    /* Bad requests. */
    if (terminal_read(99, buffer, sizeof buffer) != -EBADF)
        fail("reading a bad handle");
    h = terminal_open("/");
    if (h >= 0) {
        if (terminal_write(h, "x", 1, 7) != -EINVAL)
            fail("an unknown input kind");
        handle_close(h);
    }

    if (failures == 0)
        printf("termtest: all checks passed\n");
    return failures;
}
