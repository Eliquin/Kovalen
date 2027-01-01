/*
 * ln - a second name for a file, or a symbolic link (G8d: the kernel
 * shell's `ln`, as a program).
 *
 *   ln TARGET NAME       a hard link: one file, two names
 *   ln -s TARGET NAME    a symbolic link: NAME points to TARGET (kept as
 *                        typed, so a relative one is relative to NAME's
 *                        folder)
 *
 * NAME a folder: the link goes into it under TARGET's name.
 */
#include "command.h"
#include "fileops/fileops.h"
#include "lib/errno.h"

static struct command c = {
    .name = "ln",
    .group = HELP_GROUP_FILES,
    .usage = "ln [-s] TARGET NAME",
    .about = "ln TARGET NAME makes a second name for a file (a hard link).\n"
             "  -s   a symbolic link instead: NAME points to TARGET",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], a[FILE_PATH_MAX], b[FILE_PATH_MAX], s[FILE_PATH_MAX];
    char out[1024], target[FILE_PATH_MAX];
    struct file_info info;
    COMMAND_CHECK(failures, command_scratch("ln", dir) == 0, "make the test folder");
    snprintf(a, sizeof a, "%s/a", dir);
    snprintf(b, sizeof b, "%s/b", dir);
    snprintf(s, sizeof s, "%s/s", dir);
    COMMAND_CHECK(failures, file_save_atomic(a, "x", 1) == 0, "make a");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "ln", "--preview", "--json", a, b };
    COMMAND_CHECK(failures, command_run_capture(pj, 5, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":") &&
                            file_stat(b, &info) == -ENOENT, "--preview --json");
    /* /tmp is a memory volume with links (fs/ramfs). */
    const char *hard[] = { "ln", a, b };
    COMMAND_CHECK(failures, command_run_capture(hard, 3, out, sizeof out) == 0 &&
                            command_contains(out, "one file, two names") &&
                            file_stat(a, &info) == 0 && info.links == 2, "a hard link");
    const char *sym[] = { "ln", "-s", "a", s };
    COMMAND_CHECK(failures, command_run_capture(sym, 4, out, sizeof out) == 0 &&
                            file_readlink(s, target, sizeof target) == 1 &&
                            strcmp(target, "a") == 0, "a symbolic link, kept as typed");
    COMMAND_CHECK(failures, command_run_capture(sym, 4, out, sizeof out) == 1 &&
                            command_contains(out, "already exists"), "never over a name");
    const char *folder[] = { "ln", dir, b };
    COMMAND_CHECK(failures, command_run_capture(folder, 3, out, sizeof out) == 1,
                  "no hard link to a folder");
    command_scratch_remove(dir);
    printf("ln selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    int first = 1;
    bool symbolic = false;
    if (first < argc && strcmp(argv[first], "-s") == 0) {
        symbolic = true;
        first++;
    }
    if (first < argc && strcmp(argv[first], "--") == 0)
        first++;
    else if (first < argc && argv[first][0] == '-' && argv[first][1] != '\0')
        return command_usage(&c, "no option %s", argv[first]);
    if (argc - first != 2)
        return command_usage(&c, "it takes a TARGET and a NAME");
    const char *typed_target = argv[first];
    char name[FILE_PATH_MAX], existing[FILE_PATH_MAX] = "";
    if (command_destination(&c, typed_target, argv[first + 1], name) < 0)
        return command_end(&c);
    if (!symbolic && command_path(&c, typed_target, existing) < 0)
        return command_end(&c);
    struct file_info info;
    int err = 0;
    if (c.preview) {
        command_would(&c, "Would link %s %s %s", name, symbolic ? "->" : "to",
                      symbolic ? typed_target : existing);
    } else if (symbolic) {
        err = file_symlink(typed_target, name);
    } else {
        err = file_link(existing, name);
        if (err < 0 && file_stat(existing, &info) == 0 && info.type == FILE_TYPE_DIR) {
            command_error(&c, err, "%s is a folder: only files get hard links (ln -s makes "
                          "a symbolic one)", existing);
            return command_end(&c);
        }
        if (err < 0 && err != -EPERM && file_stat(existing, &info) < 0) {
            command_fail(&c, "link to", existing, err);
            return command_end(&c);
        }
    }
    if (err == -EPERM)
        command_error(&c, err, "%s: not allowed (this volume may have no links, or the file "
                      "isn't yours)", name);
    else if (err < 0)
        command_fail(&c, "make", name, err);
    else if (c.preview)
        ;
    else if (c.json) {
        json_string(&c, "path", name);
        json_string(&c, "kind", symbolic ? "symbolic" : "hard");
        json_string(&c, "target", symbolic ? typed_target : existing);
    } else if (symbolic)
        command_print(&c, "Linked %s -> %s (a symbolic link)\n", name, typed_target);
    else
        command_print(&c, "Linked %s to %s: one file, two names now\n", name, existing);
    return command_end(&c);
}
