/*
 * passwd - change a password (G8d stage 4: the kernel shell's `passwd`,
 * as a program).
 *
 *   passwd          your own: the current one, then the new one twice
 *                   (SYS_LOGIN's LOGIN_PASSWORD: the person logged in,
 *                   for themselves; the waits after wrong passwords)
 *   passwd NAME     root sets anyone's, without the old one
 *                   (SYS_ACCOUNT's ACCOUNT_SET_PASSWORD)
 *
 * Passwords are typed at the keyboard without being shown, never taken
 * from arguments, a pipe or a file. An agent never changes a password
 * (the kernel refuses; here it is said before anything is asked).
 */
#include "command.h"
#include "security.h"
#include "lib/password_rule.h"     /* password_rule_met, PASSWORD_RULE_TEXT */

static struct command c = {
    .name = "passwd",
    .group = HELP_GROUP_USERS,
    .usage = "passwd [NAME]",
    .about = "Changes your password (the current one first), or as root anyone's.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static int selftest(void)
{
    int failures = 0;
    char out[1024];
    const char *preview[] = { "passwd", "--preview", "--json", "root" };
    COMMAND_CHECK(failures, command_run_capture(preview, 4, out, sizeof out) == 0 &&
                            command_contains(out, "\"would\":\"change the password\"") &&
                            command_contains(out, "\"account\":\"root\""),
                  "--preview");
    const char *two[] = { "passwd", "a", "b" };
    COMMAND_CHECK(failures, command_run_capture(two, 3, out, sizeof out) == 2, "usage");
    const char *none[] = { "passwd", "ktno-such-account" };
    COMMAND_CHECK(failures, command_run_capture(none, 2, out, sizeof out) == 1 &&
                            command_contains(out, "no account"),
                  "no such account");
    /* Nothing that would ask for a password: a captured child still
     * reads the console it was started on (command_run_capture), so a
     * prompt here would wait for the person. The prompts are tested by
     * src/session/run_as_test.c (termtest su). */
    printf("passwd selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

/* 1: there is an account `name`; 0: there isn't; or the list's error
 * (never folded into "no account": audit 16, L8). */
static int account_exists(const char *name)
{
    struct account_entry list[ACCOUNT_LIST_MAX];
    long n = account_list(list, ACCOUNT_LIST_MAX);
    if (n < 0)
        return (int)n;
    for (long i = 0; i < n; i++)
        if (strcmp(list[i].name, name) == 0)
            return 1;
    return 0;
}

static void changed(const char *name)
{
    if (c.json) {
        json_string(&c, "account", name);
        json_bool(&c, "changed", true);
    } else {
        command_print(&c, "The password of %s was changed.\n", name);
    }
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 2)
        return command_usage(&c, "one account at most");
    struct account_entry me;
    if (identity(&me) < 0) {
        command_error(&c, -EIO, "can't tell which account this is");
        return command_end(&c);
    }
    const char *name = argc == 2 ? argv[1] : me.name;
    bool root = me.uid == 0;
    int there = account_exists(name);
    if (there < 0) {
        command_error(&c, there, "can't list the accounts: %s", error_name(there));
        return command_end(&c);
    }
    if (there == 0) {
        command_error(&c, -ENOENT, "no account '%s'", name);
        return command_end(&c);
    }
    if (!root && strcmp(name, me.name) != 0) {
        command_error(&c, -EPERM, "only root sets someone else's password (sudo passwd %s)",
                      name);
        return command_end(&c);
    }
    if (c.preview) {
        if (c.json) {
            json_string(&c, "would", "change the password");
            json_string(&c, "account", name);
        } else {
            command_print(&c, "Would ask for %s and change the password of %s.\n",
                          root ? "the new password" : "the current and the new password",
                          name);
        }
        return command_end(&c);
    }
    /* An agent is refused by the kernel; say so before asking anything. */
    struct account_status status;
    if (account_status_get(&status) == -EACCES) {
        command_error(&c, -EACCES, "refused: an agent never changes a password "
                                   "(docs/AGENTS.md)");
        return command_end(&c);
    }
    command_flush(&c);

    char current[ACCOUNT_REQUEST_PASSWORD_MAX];
    char fresh[ACCOUNT_REQUEST_PASSWORD_MAX];
    current[0] = '\0';
    if (!root) {
        int err = command_read_password("Current password: ", current, sizeof current);
        if (err < 0) {
            if (err == -ENOTTY)
                command_error(&c, err, "a password is typed at the keyboard; it can't come "
                                       "from a pipe or a file");
            else
                command_error(&c, err, "no password given; nothing was changed");
            return command_end(&c);
        }
    }
    if (command_read_new_password(&c, fresh, sizeof fresh) != 0) {
        command_wipe(current, sizeof current);
        return command_end(&c);
    }
    /* K1481: the rule the kernel and accountk apply, checked before
     * anything is sent (the kernel checks it again). */
    if (!password_rule_met(fresh)) {
        command_wipe(current, sizeof current);
        command_wipe(fresh, sizeof fresh);
        command_error(&c, -EINVAL, "that new password can't be used: %s; nothing was changed",
                      PASSWORD_RULE_TEXT);
        return command_end(&c);
    }
    int err = root ? account_password_set(name, fresh) : login_password(current, fresh);
    command_wipe(current, sizeof current);
    command_wipe(fresh, sizeof fresh);
    if (err == 0)
        changed(name);
    else if (err == -EACCES)
        command_error(&c, err, "the current password is not right; nothing was changed");
    else if (err == -EAGAIN)
        command_error(&c, err, "too many wrong passwords; wait a little and try again");
    else if (err == -EINVAL)
        command_error(&c, err, "that new password can't be used: %s, no control "
                               "characters, and not the built-in one", PASSWORD_RULE_TEXT);
    else if (err == -EPERM)
        command_error(&c, err, "only the person logged in changes their own password here "
                               "(or root, anyone's)");
    else if (err == -EHOSTDOWN || err == -ETIMEDOUT)
        command_error(&c, err, "the account service isn't answering; try again");
    else if (err == -EROFS)
        command_error(&c, err, "the accounts can't be saved now (the homes are released - "
                               "'sudo homes attach' or log in again); nothing was changed");
    else
        command_error(&c, err, "can't change the password of %s", name);
    return command_end(&c);
}
