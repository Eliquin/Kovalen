/*
 * chown - give files to another account (G8d: the kernel shell's
 * `chown`, as a program).
 *
 *   chown USER[:GROUP] PATH...    also ":GROUP", and "USER:" (the user's
 *                                 own group)
 *
 * Only root may give a file away; the kernel decides (EPERM otherwise).
 * FAT and exFAT keep no owners: there the place decides (a home is its
 * account's), and the line says so.
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "chown",
    .group = HELP_GROUP_FILES,
    .usage = "chown USER[:GROUP] PATH...",
    .about = "Gives files and folders to another account (and group). Only root may.\n"
             "\"alice\", \"alice:users\", \":users\", or \"alice:\" (alice's own group).",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* "user", "user:group", ":group" or "user:" applied to uid/gid. */
static int parse_owner(const char *spec, uint32_t *uid, uint32_t *gid)
{
    char user[ACCOUNT_NAME_MAX], group[ACCOUNT_NAME_MAX];
    const char *colon = strchr(spec, ':');
    size_t user_length = colon ? (size_t)(colon - spec) : strlen(spec);
    if (spec[0] == '\0' || user_length >= sizeof user ||
        (colon && strlen(colon + 1) >= sizeof group))
        return -EINVAL;
    memcpy(user, spec, user_length);
    user[user_length] = '\0';
    strlcpy(group, colon ? colon + 1 : "", sizeof group);
    if (user[0] == '\0' && group[0] == '\0')
        return -EINVAL;                         /* ":" alone */
    uint32_t new_uid = *uid, new_gid = *gid, own_gid;
    if (user[0] != '\0') {
        if (command_user_id(user, &new_uid, &own_gid) < 0)
            return -ENOENT;
        if (colon && group[0] == '\0')
            new_gid = own_gid;                  /* "user:" - the user's group */
    }
    if (group[0] != '\0' && command_group_id(group, &new_gid) < 0)
        return -ENOENT;
    *uid = new_uid;
    *gid = new_gid;
    return 0;
}

static void change(const char *spec, const char *typed)
{
    char path[FILE_PATH_MAX], user[ACCOUNT_NAME_MAX + 8], group[ACCOUNT_NAME_MAX + 8];
    struct file_info info;
    if (command_path(&c, typed, path) < 0)
        return;
    int err = file_stat(path, &info);
    if (err < 0) {
        command_fail(&c, "change the owner of", path, err);
        return;
    }
    uint32_t uid = info.uid, gid = info.gid;
    if (parse_owner(spec, &uid, &gid) < 0) {
        command_error(&c, -EINVAL, "'%s': no such account or group ('users' lists them)",
                      spec);
        return;
    }
    command_user_name(uid, user, sizeof user);
    command_group_name(gid, group, sizeof group);
    if (c.preview) {
        command_would(&c, "Would give %s to %s:%s", path, user, group);
        return;
    }
    err = file_chown(path, uid, gid);
    if (err == -ENOSYS)
        command_error(&c, err, "%s: this file system has no owners to change (on a FAT disk "
                      "the place decides: a home is its account's)", path);
    else if (err == -EPERM)
        command_error(&c, err, "%s: only root may give a file away (try 'sudo chown')", path);
    else if (err < 0)
        command_fail(&c, "change the owner of", path, err);
    else if (c.json) {
        json_object(&c, NULL);
        json_string(&c, "path", path);
        json_string(&c, "owner", user);
        json_string(&c, "group", group);
        json_end_object(&c);
    } else
        command_print(&c, "%s belongs to %s:%s now\n", path, user, group);
}

static int selftest(void)
{
    int failures = 0;
    uint32_t uid = 5, gid = 6;
    COMMAND_CHECK(failures, parse_owner("root", &uid, &gid) == 0 && uid == 0 && gid == 6,
                  "a user keeps the group");
    uid = 5, gid = 6;
    COMMAND_CHECK(failures, parse_owner("root:", &uid, &gid) == 0 && uid == 0 && gid == 0,
                  "user: takes the user's group");
    uid = 5, gid = 6;
    COMMAND_CHECK(failures, parse_owner(":root", &uid, &gid) == 0 && uid == 5 && gid == 0,
                  ":group keeps the user");
    COMMAND_CHECK(failures, parse_owner(":", &uid, &gid) == -EINVAL, "':' alone");
    COMMAND_CHECK(failures, parse_owner("no-such-account-x", &uid, &gid) == -ENOENT,
                  "an unknown account");
    char dir[FILE_PATH_MAX], a[FILE_PATH_MAX], out[1024];
    struct file_info info;
    struct account_entry me;
    COMMAND_CHECK(failures, identity(&me) == 0, "who am I");
    COMMAND_CHECK(failures, command_scratch("chown", dir) == 0, "make the test folder");
    snprintf(a, sizeof a, "%s/a", dir);
    COMMAND_CHECK(failures, file_save_atomic(a, "x", 1) == 0, "make a");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "chown", "--preview", "--json", "root:root", a };
    COMMAND_CHECK(failures, command_run_capture(pj, 5, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":"),
                  "--preview --json");
    const char *bad[] = { "chown", "no-such-account-x", a };
    COMMAND_CHECK(failures, command_run_capture(bad, 3, out, sizeof out) == 1 &&
                            command_contains(out, "no such account"), "names the problem");
    const char *give[] = { "chown", "root:root", a };
    int code = command_run_capture(give, 3, out, sizeof out);
    if (me.uid == 0)
        COMMAND_CHECK(failures, code == 0 && file_stat(a, &info) == 0 && info.uid == 0,
                      "root gives a file away");
    else
        COMMAND_CHECK(failures, code == 1 && command_contains(out, "only root may"),
                      "others may not");
    command_scratch_remove(dir);
    printf("chown selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    int first = argc > 1 && strcmp(argv[1], "--") == 0 ? 2 : 1;
    if (argc - first < 2)
        return command_usage(&c, "it takes an owner and at least one PATH");
    if (c.json)
        json_array(&c, "changed");
    for (int i = first + 1; i < argc; i++)
        change(argv[first], argv[i]);
    return command_end(&c);
}
