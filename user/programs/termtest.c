/*
 * termtest - tests terminals (proc/terminal.h) the way the Terminal
 * window uses them: open one, type into it, read what its shell prints.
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
 *     or end other programs through its shell - only its own jobs
 *   - `exit` ends the shell: the handle reports HUNG_UP, reads -EPIPE
 *   - closing the handle ends the shell too (the window was closed)
 *
 * `termtest rawmode`: the terminal's console modes (proc/console_mode.h)
 * with muslterm (user/musl/tests/muslterm.c), a musl program using
 * termios: a line read with echo and editing, a password read without
 * echo (it must never show), raw keys one by one (an arrow as ESC [ A,
 * Ctrl+C as a byte), and the mode back to the default - SYS_CONSOLE_MODE
 * on the terminal's handle - after it exits and after it crashes; the
 * shell then echoes, and Ctrl+C stops a program, as before.
 *
 * `termtest kosh`: kosh (user/programs/kosh, G8d), the shell as a
 * program, started from the terminal's shell: arguments with quotes, a
 * variable, && and ||, output into a file and a file as input, Ctrl+C at
 * the prompt (the line is forgotten) and while a program runs (it stops,
 * kosh stays), a background job listed and ended by `exit`, and the
 * terminal's mode back to the default after it.
 *
 * `termtest kosh-background`: a background job of kosh that reads the
 * console (`spin echo &`) gets none of the lines typed at kosh's prompt
 * - kosh runs every one of them - and is ended by `exit` (K1066).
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

static int rawmode(void)
{
    int h = terminal_open("/");
    if (h < 0) {
        printf("termtest FAILED: terminal_open: %s\n", error_name(h));
        return 1;
    }
    if (!expect(h, "kovalen"))
        fail("no prompt");
    check_default_mode(h, "at the start");
    struct console_mode mode;
    if (console_mode(CONSOLE_MODE_GET, &mode) != 0)
        fail("CONSOLE_MODE_GET on our own console");
    if (terminal_mode(99, &mode) != -EBADF)
        fail("CONSOLE_MODE_GET_TERMINAL of a bad handle");

    /* A Linux program's default: lines, echoed and edited as typed. */
    type(h, "run muslterm line\n");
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
    check_default_mode(h, "after muslterm line");

    /* A password: read, never shown. */
    type(h, "run muslterm secret\n");
    if (!expect(h, "muslterm: password?"))
        fail("muslterm secret did not start");
    if (terminal_mode(h, &mode) != 0 || mode.flags != (CONSOLE_LINE_MODE | CONSOLE_SIGNALS) ||
        mode.depth != 1)
        fail("no-echo line mode while the password is asked");
    type(h, "hunter2\n");
    if (!expect(h, "muslterm: secret passed") || !expect(h, "kovalen"))
        fail("muslterm secret");
    if (strstr(output, "hunter2") != NULL)
        fail("the password was shown");
    check_default_mode(h, "after muslterm secret");

    /* Raw: keys one by one. */
    type(h, "run muslterm raw\n");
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
    check_default_mode(h, "after muslterm raw (it did not put it back)");

    /* A crash in raw mode: put back all the same. */
    type(h, "run muslterm crash\n");
    if (!expect(h, "muslterm: raw, crashing") || !expect(h, "kovalen"))
        fail("muslterm crash");
    check_default_mode(h, "after muslterm crashed");

    /* The shell as ever: it echoes, and Ctrl+C stops a program. */
    type(h, "echo still here\n");
    if (!expect(h, "echo still here") || !expect(h, "still here\n"))
        fail("the shell's echo after raw mode");
    type(h, "run spin\n");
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
    if (!expect(h, "kovalen"))
        fail("no prompt");
    type(h, "run kosh\n");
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

    /* Ctrl+C while a program runs stops it; kosh stays. Both shells say
     * "^C" when they act on the press - kosh, and the terminal's shell
     * that runs kosh - so after the second one neither will act on it
     * again. The terminal's shell used to send SIGINT to all of kosh's
     * programs, the background job too (K892: when it looked late, the
     * job started after the press). */
    type(h, "spin\n");
    sleep_ms(500);
    press_ctrl_c(h);
    if (!expect(h, "^C") || !expect(h, "^C"))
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
    if (!expect(h, "kosh (process"))
        fail("kosh: the terminal's shell did not see kosh end");
    sleep_ms(200);
    check_default_mode(h, "after kosh");
    file_delete("/tmp/termtest-kosh.txt");
    handle_close(h);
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
    if (!expect(h, "kovalen"))
        fail("no prompt");
    type(h, "run kosh\n");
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
    if (!expect(h, "kosh (process"))
        fail("kosh: the terminal's shell did not see kosh end");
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
    if (!expect(h, "kovalen"))
        fail("no prompt");
    type(h, "run kosh\n");
    if (!expect(h, "Kovalen shell."))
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
    if (!expect(h, "kosh (process"))
        fail("the terminal's shell did not see kosh end");
    handle_close(h);
    return failures;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "su") == 0)
        return su_mode(argv[2], argv[3]);
    if (argc > 1 && strcmp(argv[1], "rawmode") == 0)
        return rawmode();
    if (argc > 1 && strcmp(argv[1], "kosh") == 0)
        return kosh_mode();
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
    type(h, "run greet\n");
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
    type(h, "run spin\n");
    sleep_ms(300);
    press_ctrl_c(h);
    if (!expect(h, "^C"))
        fail("Ctrl+C was not noticed");
    if (!expect(h, "kovalen"))
        fail("the prompt after Ctrl+C");

    /* Ctrl+C is SIGINT (K3): a program that handles it gets it each time
     * and decides for itself - this one goes on until the second. */
    type(h, "run signaltest ctrlc\n");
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

    /* From the background, the shell refuses what SYS_POWER and ending
     * another program would refuse (threat 3). Should the check ever
     * fail, the machine restarts or this program dies: the kernel tests
     * notice either. */
    type(h, "reboot\n");
    if (!expect(h, "reboot: not allowed from a window in the background"))
        fail("reboot from a background window was not refused");
    char line[64];
    snprintf(line, sizeof line, "kill %ld\n", (long)getpid());
    type(h, line);
    if (!expect(h, "kill: not allowed from a window in the background"))
        fail("ending another program from a background window was not refused");
    /* Its own background job: allowed. */
    type(h, "run spin &\n");
    if (!expect(h, "] spin started in the background")) {
        fail("starting a background job");
    } else {
        /* "[pid] spin started...": the number before it. */
        const char *end = strstr(output, "] spin started in the background");
        const char *start = end;
        while (start > output && start[-1] >= '0' && start[-1] <= '9')
            start--;
        snprintf(line, sizeof line, "kill %.*s\n", (int)(end - start), start);
        type(h, line);
        sleep_ms(300);
        type(h, "jobs\n");
        if (!expect(h, "spin was stopped (killed)"))
            fail("the shell's own background job could not be ended");
    }

    /* exit: the shell ends, the handle says so. */
    type(h, "exit\n");
    uint64_t start = uptime_ms();
    long n = 0;
    char buffer[256];
    while (uptime_ms() - start < WAIT_MS && (n = terminal_read(h, buffer, sizeof buffer)) >= 0)
        sleep_ms(20);
    if (n != -EPIPE)
        fail("reading after exit did not give -EPIPE");
    struct handle_wait item = { .handle = h, .wanted = HANDLE_READABLE };
    if (handle_wait(&item, 1, 0) < 1 || !(item.ready & HANDLE_HUNG_UP))
        fail("the handle does not report HUNG_UP after exit");
    handle_close(h);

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
