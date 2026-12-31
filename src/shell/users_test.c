/*
 * users_test.c - audit 13's checks of the console's account commands
 * (users.c), its password prompt (common.c) and the secrets it shows
 * (homes_cmds.c):
 *
 *   - su and sudo (with the command it ran) are in the security log;
 *   - a password is never taken on a command line (`users create NAME
 *     PASSWORD` is refused and left out of the history);
 *   - the password prompt takes nothing after Ctrl+C or a password longer
 *     than its room, instead of cutting it to its start;
 *   - a recovery key goes to the screen, not to the serial port.
 *
 * The console's state (its account, its su stack) is the one console
 * session's (common.c); every test puts it back.
 */
#include "test/ktest.h"
#include "lib/panic.h"
#include "shell/users.h"
#include "shell/common.h"
#include "shell/homes_cmds.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "security/security.h"
#include "session/session.h"
#include "lib/line_edit.h"
#include "drivers/serial.h"
#include "drivers/screen.h"
#include "drivers/scrollback.h"
#include "input/tty.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"

static char said_text[1024];

static const char *said(void (*fn)(const char *), const char *args)
{
    kprintf_capture(said_text, sizeof said_text);
    fn(args);
    kprintf_capture(NULL, 0);
    return said_text;
}

/* An ADMIN event since `before` whose detail is `detail` exactly, or
 * holds it (`whole` false). */
static bool logged(uint64_t before, const char *detail, bool whole)
{
    struct security_event *e = kcalloc(64, sizeof *e);
    KASSERT(e != NULL);
    size_t n = security_events_copy(e, 64, before);
    bool found = false;
    for (size_t i = 0; i < n && !found; i++)
        found = e[i].kind == SECURITY_EVENT_ADMIN &&
                (whole ? strcmp(e[i].detail, detail) == 0 : strstr(e[i].detail, detail) != NULL);
    kfree(e);
    return found;
}

KTEST(console_su_and_sudo_are_in_the_security_log)
{
    struct cred saved = cred_set_current(CRED_ROOT);
    uint64_t before = security_events_last();

    /* su (root may become anyone without a password), then back. */
    KCHECK(strstr(said(cmd_su, "root"), "You are root now") != NULL);
    cmd_exit("");
    KCHECK(logged(before, "console: su from root to root", true));

    /* sudo: the command it ran, word by word. */
    said(cmd_sudo, "echo ktsudo \"two words\"");
    KCHECK(logged(before, "console: sudo by root, 3 word(s)", true));
    KCHECK(logged(before, "sudo program: echo", true));
    KCHECK(logged(before, "sudo argument 1: ktsudo", true));
    KCHECK(logged(before, "sudo argument 2: two words", true));
    cred_set_current(saved);
}

KTEST(console_users_create_takes_no_password_on_the_command_line)
{
    struct cred saved = cred_set_current(CRED_ROOT);
    struct account_entry a;
    const char *text = said(cmd_users, "create ktnopwline secret123");
    KCHECK(strstr(text, "not given on the command line") != NULL);
    KCHECK(strstr(text, "secret123") == NULL);      /* not echoed back either */
    KCHECK(!account_by_name("ktnopwline", &a));      /* nothing was created */
    cred_set_current(saved);
}

/* Type `bytes` at the console, then read a password. */
static bool typed_secret(const char *bytes, size_t n, char *out, size_t size)
{
    if (!tty_push(bytes, n))
        return false;
    kprintf_capture(said_text, sizeof said_text);
    shell_read_secret(out, size);
    kprintf_capture(NULL, 0);
    return true;
}

KTEST(console_password_prompt_takes_nothing_too_long_or_cancelled)
{
    char secret[8];
    tty_discard_input();
    KCHECK(typed_secret("abc\n", 4, secret, sizeof secret));
    KCHECK_STR_EQ(secret, "abc");

    /* 7 fit (and the '\0'); the 8th once cut the password to its start. */
    KCHECK(typed_secret("abcdefgh\n", 9, secret, sizeof secret));
    KCHECK_STR_EQ(secret, "");
    KCHECK(strstr(said_text, "longer than 7 characters; nothing was taken") != NULL);
    KCHECK(typed_secret("abcdefg\n", 8, secret, sizeof secret));
    KCHECK_STR_EQ(secret, "abcdefg");

    /* Ctrl+C as a byte (a console mode without signals): nothing taken,
     * and what was typed before it is wiped. */
    KCHECK(typed_secret("abc\x03", 4, secret, sizeof secret));
    KCHECK_STR_EQ(secret, "");
    KCHECK(memchr(secret, 'a', sizeof secret) == NULL);
    tty_discard_input();
}

/* Does a line of the console's scrollback hold 20 capital letters in
 * alphabetical order, Z wrapping to A (a piece of the stand-in key
 * below)? False without a scrollback. */
static bool scrollback_holds_key_text(void)
{
    uint64_t count = screen_scrollback_count();
    for (uint64_t back = 1; back <= count; back++) {
        const struct sb_cell *line = screen_scrollback_line(back);
        if (line == NULL)
            break;
        unsigned run = 0;
        uint32_t prev = 0;
        for (uint64_t i = 0; i < screen_columns(); i++) {
            uint32_t ch = sb_cell_char(line[i]);
            bool next = ch >= 'A' && ch <= 'Z' &&
                        (run == 0 || ch == prev + 1 || (prev == 'Z' && ch == 'A'));
            run = next ? run + 1 : (ch >= 'A' && ch <= 'Z' ? 1 : 0);
            prev = ch;
            if (run >= 20)
                return true;
        }
    }
    return false;
}

KTEST(console_recovery_key_goes_to_the_screen_not_the_serial_port)
{
    /* A long stand-in key: the serial port must get far fewer bytes than
     * the key alone has (only the text around it and a note). */
    static char key[900];
    for (size_t i = 0; i < sizeof key - 1; i++)
        key[i] = (char)('A' + i % 26);
    key[sizeof key - 1] = '\0';
    static char text[2048];
    tty_discard_input();
    KCHECK(tty_push("\n", 1));          /* "written down" */
    uint64_t serial_before = serial_bytes_written();
    kprintf_capture(text, sizeof text);
    shell_show_recovery_key(key);
    kprintf_capture(NULL, 0);
    uint64_t serial = serial_bytes_written() - serial_before;
    KCHECK(strstr(text, key) != NULL);              /* the person sees it */
    KCHECK(serial < sizeof key - 1);
    /* K1220: once written down, it is wiped - the screen's lines go into
     * the scrollback (as `clear`), and no line there holds any of it. */
    KCHECK(strstr(text, "The recovery key was wiped from the screen.") != NULL);
    kprintf("\f");
    KCHECK(!scrollback_holds_key_text());
}

/* Review r3: does any event since `before` hold `text` anywhere? */
static bool anywhere(uint64_t before, const char *text)
{
    struct security_event *e = kcalloc(256, sizeof *e);
    KASSERT(e != NULL);
    size_t n = security_events_copy(e, 256, before);
    bool found = false;
    for (size_t i = 0; i < n && !found; i++)
        found = strstr(e[i].detail, text) != NULL || strstr(e[i].subject, text) != NULL;
    kfree(e);
    return found;
}

/* Does the console's history still hold `text`? */
static bool in_history(const char *text)
{
    struct line_history *h = &shell_session()->history;
    for (unsigned i = 0; i < h->count && i < LINE_HISTORY_MAX; i++)
        if (strstr(h->lines[i], text) != NULL)
            return true;
    return false;
}

KTEST(console_sudo_refuses_a_password_line_before_it_is_logged)
{
    /* Review r3, finding 1: sudo logged `users create NAME PASSWORD`
     * word by word before `users` refused it. */
    struct cred saved = cred_set_current(CRED_ROOT);
    uint64_t before = security_events_last();
    line_history_add(&shell_session()->history, "sudo users create ktsudopw hunter2zz");
    const char *text = said(cmd_sudo, "users create ktsudopw hunter2zz");
    KCHECK(strstr(text, "not given on the command line") != NULL);
    KCHECK(!anywhere(before, "hunter2zz"));
    KCHECK(!in_history("hunter2zz"));
    struct account_entry a;
    KCHECK(!account_by_name("ktsudopw", &a));
    cred_set_current(saved);
}

KTEST(console_users_create_refuses_any_number_of_words_after_the_name)
{
    /* Review r3, finding 13: four words fell to the usage text, the line
     * kept in the history. */
    struct cred saved = cred_set_current(CRED_ROOT);
    line_history_add(&shell_session()->history, "users create ktnopw4 my pass");
    const char *text = said(cmd_users, "create ktnopw4 my pass");
    KCHECK(strstr(text, "not given on the command line") != NULL);
    KCHECK(!in_history("my pass"));
    struct account_entry a;
    KCHECK(!account_by_name("ktnopw4", &a));
    cred_set_current(saved);
}

KTEST(console_sudo_logs_a_long_line_cut_with_its_hash)
{
    /* Review r3, finding 10: past 16 words the line was logged cut to
     * about 78 characters, with no mark and no hash. */
    struct cred saved = cred_set_current(CRED_ROOT);
    static char line[SHELL_LINE_MAX];
    strlcpy(line, "echo", sizeof line);
    for (int i = 0; i < 40; i++)
        strlcpy(line + 4 + 3 * i, " ab", sizeof line - 4 - 3 * (size_t)i);
    uint64_t before = security_events_last();
    said(cmd_sudo, line);
    KCHECK(logged(before, "console: sudo by root, 41 word(s)", true));
    KCHECK(logged(before, "sudo cut here: the line is", false));
    KCHECK(logged(before, "sudo sha256 ", false));

    /* Not splittable (a quote not closed): its length and hash, no text. */
    before = security_events_last();
    said(cmd_sudo, "echo \"ktunclosed");
    KCHECK(logged(before, "not split into words (a missing quote)", false));
    KCHECK(logged(before, "sudo sha256 ", false));
    KCHECK(!anywhere(before, "ktunclosed"));
    cred_set_current(saved);
}

/* Review r3, finding 12: an empty password from Ctrl+C or one too long
 * counted as a wrong try at the console's login (the S10 wait), and at the
 * rescue console root + Ctrl+C started the recovery. shell_read_secret
 * says which it was; the login takes a cancel as no try. */
KTEST(console_login_takes_a_cancelled_password_as_no_try)
{
    char secret[8];
    tty_discard_input();
    KCHECK(tty_push("abc\n", 4));
    kprintf_capture(said_text, sizeof said_text);
    KCHECK_EQ(shell_read_secret(secret, sizeof secret), SHELL_SECRET_TYPED);
    KCHECK(tty_push("abc\x03", 4));
    KCHECK_EQ(shell_read_secret(secret, sizeof secret), SHELL_SECRET_CANCELLED);
    KCHECK(tty_push("abcdefghij\n", 11));
    KCHECK_EQ(shell_read_secret(secret, sizeof secret), SHELL_SECRET_TOO_LONG);
    KCHECK(tty_push("\n", 1));
    KCHECK_EQ(shell_read_secret(secret, sizeof secret), SHELL_SECRET_TYPED);
    kprintf_capture(NULL, 0);
    KCHECK_STR_EQ(secret, "");
    tty_discard_input();

    KCHECK_EQ(session_console_login_step("root", SHELL_SECRET_CANCELLED, "", true),
              CONSOLE_LOGIN_ASK_AGAIN);
    KCHECK_EQ(session_console_login_step("root", SHELL_SECRET_TOO_LONG, "", true),
              CONSOLE_LOGIN_ASK_AGAIN);
    KCHECK_EQ(session_console_login_step("alice", SHELL_SECRET_CANCELLED, "", false),
              CONSOLE_LOGIN_ASK_AGAIN);
    KCHECK_EQ(session_console_login_step("root", SHELL_SECRET_TYPED, "", true),
              CONSOLE_LOGIN_RESCUE);
    KCHECK_EQ(session_console_login_step("root", SHELL_SECRET_TYPED, "", false),
              CONSOLE_LOGIN_CHECK);
    KCHECK_EQ(session_console_login_step("alice", SHELL_SECRET_TYPED, "", true),
              CONSOLE_LOGIN_CHECK);
    KCHECK_EQ(session_console_login_step("alice", SHELL_SECRET_TYPED, "pw", false),
              CONSOLE_LOGIN_CHECK);
}
