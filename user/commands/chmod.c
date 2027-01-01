/*
 * chmod - change permissions (G8d: the kernel shell's `chmod`, as a
 * program).
 *
 *   chmod MODE PATH...     MODE: 644, 755, 1777 or u+x, go-w, a=r, +t
 *
 * Only the owner or root may; the kernel decides. On a FAT or exFAT
 * volume only "may be written" is kept, and the line says so.
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "chmod",
    .group = HELP_GROUP_FILES,
    .usage = "chmod MODE PATH...",
    .about = "Changes who may read, write and run files and folders.\n"
             "MODE is octal (644, 755, 1777) or symbolic (u+x, go-w, a=r, +t; joined by ',').\n"
             "On a FAT or exFAT disk only w matters: no w bits makes a file read-only.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static void change(const char *spec, const char *typed)
{
    char path[FILE_PATH_MAX], user[ACCOUNT_NAME_MAX + 8];
    struct file_info info;
    if (command_path(&c, typed, path) < 0)
        return;
    int err = file_stat(path, &info);
    if (err < 0) {
        command_fail(&c, "change the permissions of", path, err);
        return;
    }
    uint32_t mode;
    if (command_mode_parse(spec, info.mode, &mode) < 0) {
        command_error(&c, -EINVAL, "'%s' is not a mode: try 644, 755, u+x or go-w", spec);
        return;
    }
    char was[11], asked[11], now_text[11];
    command_mode_text(info.type, info.mode, was);
    command_mode_text(info.type, mode, asked);
    if (c.preview) {
        command_would(&c, "Would change the permissions of %s from %s to %s", path, was + 1,
                      asked + 1);
        return;
    }
    err = file_chmod(path, mode);
    struct account_entry me;
    if (err == -ENOSYS) {
        command_error(&c, err, "%s: this file system can't store that mode", path);
    } else if (err == -EPERM) {
        bool root = identity(&me) == 0 && me.uid == 0;
        command_error(&c, err, "%s is %s's: only its owner or root may change it%s", path,
                      command_user_name(info.uid, user, sizeof user),
                      root ? "" : " (try 'sudo chmod ...')");
    } else if (err < 0) {
        command_fail(&c, "change the permissions of", path, err);
    } else {
        /* What it has now: a FAT disk keeps only "may be written". */
        struct file_info now;
        if (file_stat(path, &now) < 0) {
            now = info;
            now.mode = mode;
        }
        command_mode_text(now.type, now.mode, now_text);
        if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "path", path);
            json_string(&c, "mode", now_text);
            json_uint(&c, "mode_bits", now.mode);
            json_bool(&c, "kept_as_asked", strcmp(now_text, asked) == 0);
            json_end_object(&c);
        } else {
            command_print(&c, "Changed the permissions of %s to %s%s\n", path, now_text + 1,
                          strcmp(now_text, asked) == 0 ? ""
                              : " (this disk keeps only whether it may be written)");
        }
    }
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], a[FILE_PATH_MAX], out[1024];
    struct file_info info;
    uint32_t mode;
    /* The parser. */
    COMMAND_CHECK(failures, command_mode_parse("755", 0, &mode) == 0 && mode == 0755, "755");
    COMMAND_CHECK(failures, command_mode_parse("1777", 0, &mode) == 0 && mode == 01777, "1777");
    COMMAND_CHECK(failures, command_mode_parse("4755", 0, &mode) == -EINVAL, "no setuid");
    COMMAND_CHECK(failures, command_mode_parse("8", 0, &mode) == -EINVAL, "8 is no digit");
    COMMAND_CHECK(failures, command_mode_parse("u+x", 0644, &mode) == 0 && mode == 0744, "u+x");
    COMMAND_CHECK(failures, command_mode_parse("go-w", 0666, &mode) == 0 && mode == 0644,
                  "go-w");
    COMMAND_CHECK(failures, command_mode_parse("a=r,u+w", 0777, &mode) == 0 && mode == 0644,
                  "a=r,u+w");
    COMMAND_CHECK(failures, command_mode_parse("+t", 0777, &mode) == 0 && mode == 01777, "+t");
    COMMAND_CHECK(failures, command_mode_parse("u", 0, &mode) == -EINVAL, "no operator");
    COMMAND_CHECK(failures, command_mode_parse("u+x,", 0, &mode) == -EINVAL, "a trailing ,");
    /* The program. */
    COMMAND_CHECK(failures, command_scratch("chmod", dir) == 0, "make the test folder");
    snprintf(a, sizeof a, "%s/a", dir);
    COMMAND_CHECK(failures, file_save_atomic(a, "x", 1) == 0 && file_chmod(a, 0644) == 0,
                  "make a");
    const char *preview[] = { "chmod", "--preview", "600", a };
    COMMAND_CHECK(failures, command_run_capture(preview, 4, out, sizeof out) == 0 &&
                            command_contains(out, "from rw-r--r-- to rw-------") &&
                            file_stat(a, &info) == 0 && (info.mode & 0777) == 0644,
                  "--preview changes nothing");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "chmod", "--preview", "--json", "600", a };
    COMMAND_CHECK(failures, command_run_capture(pj, 5, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":") &&
                            file_stat(a, &info) == 0 && (info.mode & 0777) == 0644,
                  "--preview --json");
    const char *x[] = { "chmod", "u+x", a };
    COMMAND_CHECK(failures, command_run_capture(x, 3, out, sizeof out) == 0 &&
                            command_contains(out, "to rwxr--r--") &&
                            file_stat(a, &info) == 0 && (info.mode & 0777) == 0744, "u+x");
    const char *bad[] = { "chmod", "u", a };
    COMMAND_CHECK(failures, command_run_capture(bad, 3, out, sizeof out) == 1 &&
                            command_contains(out, "is not a mode"), "a bad mode is refused");
    command_scratch_remove(dir);
    printf("chmod selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "it takes a MODE and at least one PATH");
    if (c.json)
        json_array(&c, "changed");
    for (int i = first + 1; i < argc; i++)
        change(argv[first], argv[i]);
    return command_end(&c);
}
