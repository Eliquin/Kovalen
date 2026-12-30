/*
 * console_mode_test.c - console modes (proc/console_mode.h) on the
 * screen's console: keys are injected as a keyboard would report them
 * (input_report_key, as input_test.c does), read back the way
 * SYS_CONSOLE_READ reads them, and the echo is caught with
 * kprintf_capture (it is this thread's console_write).
 *
 * The programs' side - termios through musl, the mode put back when a
 * program ends or crashes - is in musl_test.c (muslterm) and termtest
 * (a terminal window).
 */
#include "test/ktest.h"
#include "proc/console_mode.h"
#include "input/input.h"
#include "input/tty.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

/* Pids no program has (the stack is keyed by pid). */
#define OUTER_PID 0x7fff0001
#define INNER_PID 0x7fff0002

static void tap(uint16_t key)
{
    input_report_key(key, true);
    input_report_key(key, false);
}

static void ctrl(uint16_t key)
{
    input_report_key(KEY_LEFT_CTRL, true);
    tap(key);
    input_report_key(KEY_LEFT_CTRL, false);
}

/* Lower-case letters, digits and spaces, as typed on the US layout. */
static void type(const char *text)
{
    for (; *text != '\0'; text++) {
        char c = *text;
        if (c >= 'a' && c <= 'z')
            tap((uint16_t)(KEY_A + (c - 'a')));
        else if (c >= '1' && c <= '9')
            tap((uint16_t)(KEY_1 + (c - '1')));
        else if (c == '0')
            tap(KEY_0);
        else if (c == ' ')
            tap(KEY_SPACE);
        else if (c == '\n')
            tap(KEY_ENTER);
    }
}

static void fresh(void)
{
    input_reset_state();
    console_mode_reset(console_state_of(NULL));
    tty_discard_input();
}

static int set(uint32_t flags, uint8_t min, uint8_t time, int64_t pid)
{
    struct console_mode mode = { .flags = flags, .min = min, .time = time };
    return console_mode_set(console_state_of(NULL), pid, &mode, false);
}

/* One read of at most `max` bytes, waiting at most a second when timed. */
static long take(char *out, size_t max, bool timed)
{
    return console_mode_read(console_state_of(NULL), out, max, timed,
                             timer_deadline_ms(1000), NULL);
}

KTEST(console_line_mode_edits_echoes_and_hides_a_password)
{
    struct console_state *s = console_state_of(NULL);
    char echo[256];
    char line[64];
    fresh();

    /* Line mode with echo: edited by Backspace, Ctrl+W and an arrow
     * (dropped), echoed as it is read, handed over at Enter. */
    KCHECK_EQ(set(CONSOLE_LINE_MODE | CONSOLE_ECHO | CONSOLE_SIGNALS, 1, 0, OUTER_PID), 0);
    type("hellp");
    tap(KEY_BACKSPACE);
    type("o wo");
    tap(KEY_LEFT);
    type("rld\n");
    kprintf_capture(echo, sizeof echo);
    memset(line, 0, sizeof line);
    long n = take(line, sizeof line - 1, true);
    kprintf_capture(NULL, 0);
    KCHECK_EQ(n, 12);
    KCHECK_STR_EQ(line, "hello world\n");
    KCHECK_STR_EQ(echo, "hellp\b \bo world\n");

    /* A long line comes in pieces; Ctrl+W erases a word, Ctrl+U the line. */
    type("one two");
    ctrl(KEY_W);
    type("three");
    ctrl(KEY_U);
    type("four five\n");
    memset(line, 0, sizeof line);
    KCHECK_EQ(take(line, 4, true), 4);
    KCHECK_EQ(take(line + 4, sizeof line - 5, true), 6);
    KCHECK_STR_EQ(line, "four five\n");

    /* Ctrl+D: on a non-empty line hands it over without a newline, on an
     * empty one is the end of input (0). */
    type("ab");
    ctrl(KEY_D);
    ctrl(KEY_D);
    memset(line, 0, sizeof line);
    KCHECK_EQ(take(line, sizeof line - 1, true), 2);
    KCHECK_STR_EQ(line, "ab");
    KCHECK_EQ(take(line, sizeof line - 1, true), 0);

    /* No echo (a password prompt): the line is read, nothing is shown. */
    KCHECK_EQ(set(CONSOLE_LINE_MODE | CONSOLE_SIGNALS, 1, 0, OUTER_PID), 0);
    type("hunter2\n");
    kprintf_capture(echo, sizeof echo);
    memset(line, 0, sizeof line);
    n = take(line, sizeof line - 1, true);
    kprintf_capture(NULL, 0);
    KCHECK_EQ(n, 8);
    KCHECK_STR_EQ(line, "hunter2\n");
    KCHECK_STR_EQ(echo, "");

    /* Nothing typed: a timed read gives 0 when its time is up. */
    KCHECK_EQ(console_mode_read(s, line, sizeof line, true, timer_deadline_ms(20), NULL), 0);
    fresh();
}

KTEST(console_raw_mode_gives_keys_at_once_and_ctrl_c_as_a_byte)
{
    char out[32];
    fresh();
    uint64_t interrupts = tty_interrupt_count();

    /* Raw, no signals, Enter as '\r' (cfmakeraw): each key's bytes as they
     * come; an arrow as its escape sequence; Ctrl+C is byte 3. */
    KCHECK_EQ(set(CONSOLE_ENTER_CR, 1, 0, OUTER_PID), 0);
    type("a");
    KCHECK_EQ(take(out, sizeof out, false), 1);
    KCHECK_EQ(out[0], 'a');
    tap(KEY_UP);
    KCHECK_EQ(take(out, sizeof out, false), 3);
    KCHECK(memcmp(out, "\x1b[A", 3) == 0);
    tap(KEY_F5);
    KCHECK_EQ(take(out, sizeof out, false), 5);
    KCHECK(memcmp(out, "\x1b[15~", 5) == 0);
    ctrl(KEY_C);
    KCHECK_EQ(take(out, sizeof out, false), 1);
    KCHECK_EQ(out[0], 3);
    KCHECK_EQ(tty_interrupt_count(), interrupts);
    tap(KEY_ENTER);
    KCHECK_EQ(take(out, sizeof out, false), 1);
    KCHECK_EQ(out[0], '\r');

    /* VMIN 0, VTIME 0: just look. VMIN 0, VTIME 1: 0.1 s at most. */
    KCHECK_EQ(set(CONSOLE_ENTER_CR, 0, 0, OUTER_PID), 0);
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(take(out, sizeof out, false), 0);
    KCHECK(timer_uptime_ms() - start < 50);
    KCHECK_EQ(set(CONSOLE_ENTER_CR, 0, 1, OUTER_PID), 0);
    start = timer_uptime_ms();
    KCHECK_EQ(take(out, sizeof out, false), 0);
    uint64_t waited = timer_uptime_ms() - start;
    KCHECK(waited >= 90 && waited < 1000);
    /* VMIN 3: three keys before the read returns. */
    KCHECK_EQ(set(CONSOLE_ENTER_CR, 3, 0, OUTER_PID), 0);
    type("xyz");
    KCHECK_EQ(take(out, sizeof out, false), 3);
    KCHECK(memcmp(out, "xyz", 3) == 0);

    /* With signals, Ctrl+C is the interrupt again, never a byte. */
    KCHECK_EQ(set(CONSOLE_SIGNALS, 1, 0, OUTER_PID), 0);
    ctrl(KEY_C);
    KCHECK_EQ(tty_interrupt_count(), interrupts + 1);
    KCHECK_EQ(take(out, sizeof out, true), 0);
    fresh();
}

KTEST(console_mode_comes_back_when_the_program_that_set_it_ends)
{
    struct console_state *s = console_state_of(NULL);
    struct console_mode mode;
    fresh();
    console_mode_get(s, &mode);
    KCHECK_EQ(mode.flags, CONSOLE_MODE_DEFAULT);
    KCHECK_EQ(mode.min, 1);
    KCHECK_EQ(mode.time, 0);
    KCHECK_EQ(mode.depth, 0);

    /* One program sets line mode, one it started sets raw. */
    KCHECK_EQ(set(CONSOLE_LINE_MODE | CONSOLE_ECHO | CONSOLE_SIGNALS, 1, 0, OUTER_PID), 0);
    KCHECK_EQ(set(0, 1, 0, INNER_PID), 0);
    KCHECK_EQ(set(CONSOLE_ENTER_CR, 0, 5, INNER_PID), 0);    /* again: not kept twice */
    console_mode_get(s, &mode);
    KCHECK_EQ(mode.flags, CONSOLE_ENTER_CR);
    KCHECK_EQ(mode.time, 5);
    KCHECK_EQ(mode.depth, 2);
    /* The inner one ends: the outer one's mode is back. */
    console_mode_pid_ended(s, INNER_PID);
    console_mode_get(s, &mode);
    KCHECK_EQ(mode.flags, CONSOLE_LINE_MODE | CONSOLE_ECHO | CONSOLE_SIGNALS);
    KCHECK_EQ(mode.depth, 1);
    console_mode_pid_ended(s, INNER_PID);                     /* nothing more */
    KCHECK_EQ(console_mode_flags(s), CONSOLE_LINE_MODE | CONSOLE_ECHO | CONSOLE_SIGNALS);
    /* The outer one ends: the default. */
    console_mode_pid_ended(s, OUTER_PID);
    console_mode_get(s, &mode);
    KCHECK_EQ(mode.flags, CONSOLE_MODE_DEFAULT);
    KCHECK_EQ(mode.depth, 0);

    /* The outer one ending first takes the inner one's with it. */
    KCHECK_EQ(set(CONSOLE_ECHO, 1, 0, OUTER_PID), 0);
    KCHECK_EQ(set(0, 1, 0, INNER_PID), 0);
    console_mode_pid_ended(s, OUTER_PID);
    console_mode_get(s, &mode);
    KCHECK_EQ(mode.flags, CONSOLE_MODE_DEFAULT);
    KCHECK_EQ(mode.depth, 0);

    /* Bad modes; a full stack. */
    KCHECK_EQ(set(0x100, 1, 0, OUTER_PID), -EINVAL);
    struct console_mode bad = { .flags = 0, .min = 1, .reserved = 1 };
    KCHECK_EQ(console_mode_set(s, OUTER_PID, &bad, false), -EINVAL);
    for (unsigned i = 0; i < CONSOLE_MODE_DEPTH; i++)
        KCHECK_EQ(set(0, 1, 0, OUTER_PID + 16 + i), 0);
    KCHECK_EQ(set(0, 1, 0, OUTER_PID + 15), -EBUSY);

    /* The shell's reset: the default, nothing kept, signals back. */
    console_mode_reset(s);
    console_mode_get(s, &mode);
    KCHECK_EQ(mode.flags, CONSOLE_MODE_DEFAULT);
    KCHECK_EQ(mode.depth, 0);
    uint64_t interrupts = tty_interrupt_count();
    ctrl(KEY_C);
    KCHECK_EQ(tty_interrupt_count(), interrupts + 1);

    /* Flushing forgets what was typed. */
    type("lost");
    struct console_mode raw = { .flags = 0, .min = 0, .time = 0 };
    KCHECK_EQ(console_mode_set(s, OUTER_PID, &raw, true), 0);
    char out[8];
    KCHECK_EQ(take(out, sizeof out, false), 0);
    fresh();
}

/* Fresh review (30 December 2026), K1066: the foreground changes right
 * after a line-mode read took an ESC, before the rest of the key. */
static void move_the_gate(void)
{
    tty_gate_changed();
}

KTEST(console_an_escape_sequence_is_never_split_by_a_stale_gate)
{
    char line[32];
    fresh();
    KCHECK_EQ(set(CONSOLE_LINE_MODE | CONSOLE_SIGNALS, 1, 0, OUTER_PID), 0);
    /* An arrow key (one whole sequence, as tty.c puts it in), then a line. */
    KCHECK(tty_push("\x1b[Ax\n", 5));
    uint64_t gate = tty_gate_generation();
    console_mode_after_escape_for_tests(move_the_gate);
    long first = console_mode_read(console_state_of(NULL), line, sizeof line, true,
                                   timer_deadline_ms(1000), &gate);
    console_mode_after_escape_for_tests(NULL);
    /* The stale reader stops - but only after the whole arrow, which was
     * its own key: it is dropped, as an arrow always is. */
    KCHECK_EQ(first, -ESTALE);
    /* The next reader gets the line, not "[A" as typed text. */
    memset(line, 0, sizeof line);
    long n = take(line, sizeof line - 1, true);
    KCHECK_EQ(n, 2);
    KCHECK_STR_EQ(line, "x\n");
    fresh();
}
