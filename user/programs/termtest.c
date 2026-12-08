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

static void press_ctrl_c(int h)
{
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_EVENT_KEY;
    e.action = KEY_ACTION_PRESS;
    e.key = KEY_C;
    e.codepoint = 'c';
    e.modifiers = MOD_LEFT_CTRL;
    if (terminal_write(h, &e, sizeof e, TERMINAL_INPUT_KEYS) != (long)sizeof e)
        fail("a key event was not taken");
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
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
