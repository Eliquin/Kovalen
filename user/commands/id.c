/*
 * id - an account's numbers (G8d: the kernel shell's `id`, as a program).
 *
 *   id [ACCOUNT]     yours, or ACCOUNT's: uid=1000(ana) gid=100(users)
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "id",
    .group = HELP_GROUP_USERS,
    .usage = "id [ACCOUNT]",
    .about = "Prints the numbers of your account (or ACCOUNT) and its group.",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    char out[256];
    const char *root[] = { "id", "root" };
    COMMAND_CHECK(failures, command_run_capture(root, 2, out, sizeof out) == 0 &&
                            strcmp(out, "uid=0(root) gid=0(root)\n") == 0, "root's numbers");
    const char *nobody[] = { "id", "no-such-account-x" };
    COMMAND_CHECK(failures, command_run_capture(nobody, 2, out, sizeof out) == 1 &&
                            command_contains(out, "no account 'no-such-account-x'"),
                  "an unknown account");
    const char *json[] = { "id", "--json", "root" };
    COMMAND_CHECK(failures, command_run_capture(json, 3, out, sizeof out) == 0 &&
                            command_contains(out, "\"uid\":0,\"user\":\"root\",\"gid\":0"),
                  "--json");
    printf("id selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 2)
        return command_usage(&c, "one account at a time");
    uint32_t uid, gid;
    if (argc == 2) {
        struct account_entry list[ACCOUNT_LIST_MAX];
        long n = account_list(list, ACCOUNT_LIST_MAX);
        if (n < 0) {
            /* The list's own failure, not "no account" (audit 16, L8). */
            command_error(&c, (int)n, "can't list the accounts: %s", error_name((int)n));
            return command_end(&c);
        }
        long i = 0;
        while (i < n && strcmp(list[i].name, argv[1]) != 0)
            i++;
        if (i >= n) {
            command_error(&c, -ENOENT, "no account '%s' ('users' lists them)", argv[1]);
            return command_end(&c);
        }
        uid = list[i].uid;
        gid = list[i].gid;
    } else {
        struct account_entry me;
        int err = identity(&me);
        if (err < 0) {
            command_error(&c, err, "can't tell who you are");
            return command_end(&c);
        }
        uid = me.uid;
        gid = me.gid;
    }
    char user[ACCOUNT_NAME_MAX + 8], group[ACCOUNT_NAME_MAX + 8];
    command_user_name(uid, user, sizeof user);
    command_group_name(gid, group, sizeof group);
    if (c.json) {
        json_uint(&c, "uid", uid);
        json_string(&c, "user", user);
        json_uint(&c, "gid", gid);
        json_string(&c, "group", group);
    } else {
        command_print(&c, "uid=%u(%s) gid=%u(%s)\n", uid, user, gid, group);
    }
    return command_end(&c);
}
