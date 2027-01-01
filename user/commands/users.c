/*
 * users - the accounts of this computer: list them, and (root) create or
 * delete one (G8d stage 4: the kernel shell's `users`, as a program;
 * SYS_ACCOUNT_LIST and SYS_ACCOUNT).
 *
 *   users [list]                       the accounts, where they are kept
 *   users create NAME                  a new account and its home,
 *                                      /home/NAME; the password is typed
 *                                      twice (never an argument)
 *   users delete NAME [--delete-home]  without --delete-home root keeps
 *                                      its files, as /home/NAME.old
 *
 * The kernel decides: root only for changes, never an agent, root and
 * the account logged in now can't be deleted; accountk writes each change
 * to the security log.
 */
#include "command.h"

static struct command c = {
    .name = "users",
    .group = HELP_GROUP_USERS,
    .usage = "users [list]\n"
             "users create NAME\n"
             "users delete NAME [--delete-home]",
    .about = "Lists the accounts; root creates one (with its home) or deletes one (its "
             "files kept for root as /home/NAME.old unless --delete-home).",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static int selftest(void)
{
    int failures = 0;
    char out[4096];
    const char *list[] = { "users", "--json" };
    COMMAND_CHECK(failures, command_run_capture(list, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"name\":\"root\"") &&
                            command_contains(out, "\"uid\":0"),
                  "list");
    const char *preview[] = { "users", "--preview", "--json", "create", "ktselftestx" };
    COMMAND_CHECK(failures, command_run_capture(preview, 5, out, sizeof out) == 0 &&
                            command_contains(out, "\"would\":\"create\""),
                  "--preview create");
    const char *root[] = { "users", "delete", "root" };
    COMMAND_CHECK(failures, command_run_capture(root, 3, out, sizeof out) == 1 &&
                            command_contains(out, "root can't be deleted"),
                  "root is never deleted");
    const char *bad[] = { "users", "create", "Not A Name" };
    COMMAND_CHECK(failures, command_run_capture(bad, 3, out, sizeof out) == 1 &&
                            command_contains(out, "can't be a name"),
                  "a bad name");
    const char *opt[] = { "users", "create", "x", "--delete-home" };
    COMMAND_CHECK(failures, command_run_capture(opt, 4, out, sizeof out) == 2, "usage");
    const char *missing[] = { "users", "delete", "ktno-such-account" };
    COMMAND_CHECK(failures, command_run_capture(missing, 3, out, sizeof out) == 1 &&
                            command_contains(out, "no account"),
                  "delete: no such account");
    printf("users selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

static int list(void)
{
    struct account_entry accounts[ACCOUNT_LIST_MAX];
    long n = account_list(accounts, ACCOUNT_LIST_MAX);
    if (n < 0) {
        command_error(&c, (int)n, "can't list the accounts");
        return command_end(&c);
    }
    struct account_status st;
    bool have_status = account_status_get(&st) == 0;
    if (c.json) {
        json_array(&c, "accounts");
        for (long i = 0; i < n; i++) {
            json_object(&c, NULL);
            json_uint(&c, "uid", accounts[i].uid);
            json_string(&c, "name", accounts[i].name);
            json_string(&c, "group", accounts[i].group);
            json_string(&c, "description", accounts[i].description);
            json_end_object(&c);
        }
        json_end_array(&c);
        if (have_status) {
            json_bool(&c, "persistent", st.flags & ACCOUNT_STATUS_PERSISTENT);
            if (st.flags & ACCOUNT_STATUS_HOMES_KEPT)
                json_string(&c, "homes", st.homes);
            else
                json_null(&c, "homes");
            json_bool(&c, "root_builtin_password", st.flags & ACCOUNT_STATUS_ROOT_DEFAULT);
        }
        return command_end(&c);
    }
    command_print(&c, "  uid    name\n");
    for (long i = 0; i < n; i++)
        command_print(&c, "  %-6u %s%s\n", accounts[i].uid, accounts[i].name,
                      accounts[i].uid == 0 && have_status &&
                              (st.flags & ACCOUNT_STATUS_ROOT_DEFAULT)
                          ? "   (built-in password: change it with 'passwd')" : "");
    if (have_status) {
        if (st.flags & ACCOUNT_STATUS_HOMES_KEPT)
            command_print(&c, "Homes: %s\n", st.homes);
        else
            command_print(&c, "Homes: /home, in memory (no system disk): forgotten at "
                              "shutdown\n");
        if (!(st.flags & ACCOUNT_STATUS_PERSISTENT))
            command_print(&c, "Accounts: in memory only (no system disk), until shutdown\n");
    }
    return command_end(&c);
}

/* 1: there is an account `name`; 0: there isn't; or the list's error,
 * said (never folded into "no account": audit 16, L8). */
static int exists(const char *name)
{
    struct account_entry accounts[ACCOUNT_LIST_MAX];
    long n = account_list(accounts, ACCOUNT_LIST_MAX);
    if (n < 0) {
        command_error(&c, (int)n, "can't list the accounts: %s", error_name((int)n));
        return (int)n;
    }
    for (long i = 0; i < n; i++)
        if (strcmp(accounts[i].name, name) == 0)
            return 1;
    return 0;
}

/* The kernel's refusals, in words (a change needs root; never an agent). */
static void refused(int err, const char *doing, const char *name)
{
    if (err == -EPERM)
        command_error(&c, err, "only root may %s accounts (sudo users ...)", doing);
    else if (err == -EACCES)
        command_error(&c, err, "refused: an agent never changes accounts (docs/AGENTS.md)");
    else if (err == -EHOSTDOWN || err == -ETIMEDOUT)
        command_error(&c, err, "the account service isn't answering; try again");
    else if (err == -EROFS)
        command_error(&c, err, "the accounts can't be saved now (the homes are released - "
                               "'sudo homes attach' or log in again - or the system disk is "
                               "read-only); nothing was changed");
    else
        command_error(&c, err, "can't %s '%s'", doing, name);
}

/* The shape of a name (the kernel and accountk have the full rules, the
 * reserved names too): said early, before a password is typed. */
static bool name_shaped(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n > 31 || !((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
        return false;
    for (size_t i = 0; i < n; i++) {
        char ch = name[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
            return false;
    }
    return true;
}

static int create(const char *name)
{
    if (!name_shaped(name)) {
        command_error(&c, -EINVAL, "'%s' can't be a name: 1-31 of a-z 0-9 _ -, starting with "
                                   "a letter or _", name);
        return command_end(&c);
    }
    int there = exists(name);
    if (there != 0) {
        if (there > 0)
            command_error(&c, -EEXIST, "'%s' exists already", name);
        return command_end(&c);
    }
    if (c.preview) {
        if (c.json) {
            json_string(&c, "would", "create");
            json_string(&c, "account", name);
        } else {
            command_print(&c, "Would ask for a password and create the account '%s', with "
                              "its home /home/%s.\n", name, name);
        }
        return command_end(&c);
    }
    /* Root's call: refused for anyone else before a password is typed. */
    struct account_entry me;
    if (identity(&me) == 0 && me.uid != 0) {
        refused(-EPERM, "create", name);
        return command_end(&c);
    }
    command_flush(&c);
    char password[ACCOUNT_REQUEST_PASSWORD_MAX];
    if (command_read_new_password(&c, password, sizeof password) != 0)
        return command_end(&c);
    uint32_t flags = 0;
    int64_t uid = account_make(name, password, &flags);
    command_wipe(password, sizeof password);
    if (uid == -EINVAL) {
        command_error(&c, (int)uid, "'%s' can't be a name, or that password can't be used: a "
                                    "name is 1-31 of a-z 0-9 _ -, starting with a letter, not "
                                    "a reserved one; a password has no control characters",
                      name);
    } else if (uid == -ENOSPC) {
        command_error(&c, (int)uid, "%d accounts is the most there can be", ACCOUNT_LIST_MAX);
    } else if (uid == -EEXIST) {
        command_error(&c, (int)uid, "'%s' exists already", name);
    } else if (uid < 0) {
        refused((int)uid, "create", name);
    } else if (c.json) {
        json_string(&c, "account", name);
        json_uint(&c, "uid", (uint64_t)uid);
        json_bool(&c, "home_at_first_login", flags & ACCOUNT_STATUS_HOME_LATER);
    } else {
        command_print(&c, "Account '%s' created (uid %lld). Home: /home/%s%s\n", name,
                      (long long)uid, name,
                      flags & ACCOUNT_STATUS_HOME_LATER
                          ? " - which could not be made now; it will be at the first login"
                          : "");
    }
    return command_end(&c);
}

static int delete(const char *name, bool delete_home)
{
    if (strcmp(name, "root") == 0) {
        command_error(&c, -EPERM, "root can't be deleted");
        return command_end(&c);
    }
    int there = exists(name);
    if (there <= 0) {
        if (there == 0)
            command_error(&c, -ENOENT, "no account '%s'", name);
        return command_end(&c);
    }
    if (c.preview) {
        if (c.json) {
            json_string(&c, "would", "delete");
            json_string(&c, "account", name);
            json_bool(&c, "delete_home", delete_home);
        } else if (delete_home) {
            command_print(&c, "Would delete the account '%s' and its home.\n", name);
        } else {
            command_print(&c, "Would delete the account '%s'; root would keep its files as "
                              "/home/%s.old.\n", name, name);
        }
        return command_end(&c);
    }
    struct account_deleted done;
    int err = account_remove(name, delete_home ? ACCOUNT_DELETE_HOME : 0, &done);
    if (err == -EBUSY) {
        command_error(&c, err, "'%s' is logged in now", name);
    } else if (err == -ENOENT) {
        command_error(&c, err, "no account '%s'", name);
    } else if (err < 0) {
        refused(err, "delete", name);
    } else if (done.home_error != 0) {
        /* The account is gone; its home could not be moved or deleted. */
        command_error(&c, done.home_error, "account '%s' deleted; its home could not be %s",
                      name, delete_home ? "deleted" : "kept");
    } else if (c.json) {
        json_string(&c, "account", name);
        json_bool(&c, "deleted", true);
        if (done.kept[0] != '\0')
            json_string(&c, "kept", done.kept);
        else
            json_null(&c, "kept");
    } else if (delete_home) {
        command_print(&c, "Account '%s' and its home deleted.\n", name);
    } else if (done.kept[0] != '\0') {
        command_print(&c, "Account '%s' deleted. Its files are root's now, in %s\n", name,
                      done.kept);
    } else {
        command_print(&c, "Account '%s' deleted.\n", name);
    }
    return command_end(&c);
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "list") == 0)) {
        if (c.preview)
            return command_usage(&c, "listing changes nothing; --preview is for create and "
                                     "delete");
        return list();
    }
    if (strcmp(argv[1], "create") == 0 && argc == 3)
        return create(argv[2]);
    if (strcmp(argv[1], "delete") == 0 &&
        (argc == 3 || (argc == 4 && strcmp(argv[3], "--delete-home") == 0)))
        return delete(argv[2], argc == 4);
    return command_usage(&c, "list, create NAME or delete NAME [--delete-home]");
}
