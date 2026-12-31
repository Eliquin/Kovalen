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
#include "drivers/serial.h"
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

KTEST(console_recovery_key_goes_to_the_screen_not_the_serial_port)
{
    /* A long stand-in key: the serial port must get far fewer bytes than
     * the key alone has (only the text around it and a note). */
    static char key[900];
    for (size_t i = 0; i < sizeof key - 1; i++)
        key[i] = (char)('A' + i % 26);
    key[sizeof key - 1] = '\0';
    static char text[2048];
    uint64_t serial_before = serial_bytes_written();
    kprintf_capture(text, sizeof text);
    shell_show_recovery_key(key);
    kprintf_capture(NULL, 0);
    uint64_t serial = serial_bytes_written() - serial_before;
    KCHECK(strstr(text, key) != NULL);              /* the person sees it */
    KCHECK(serial < sizeof key - 1);
}
