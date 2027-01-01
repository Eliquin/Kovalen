/*
 * sync - write everything still cached to the disks (G8d: the kernel
 * shell's `sync`, as a program; SYS_FS_SYNC). Anyone may: it only makes
 * the disks hold what the files already say.
 *
 *   sync          every file system
 *   sync PATH...  only the file systems these are on, each checked: one
 *                 whose data did not all reach its disk is named (-EIO)
 */
#include "command.h"

static struct command c = {
    .name = "sync",
    .group = HELP_GROUP_STORAGE,
    .usage = "sync [PATH...]",
    .about = "Writes everything still cached to the disks (all of them, or the ones the "
             "paths are on).",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    char out[1024];
    const char *all[] = { "sync" };
    COMMAND_CHECK(failures, command_run_capture(all, 1, out, sizeof out) == 0 &&
                            command_contains(out, "written to the disks"),
                  "everything");
    const char *one[] = { "sync", "/tmp", "--json" };
    COMMAND_CHECK(failures, command_run_capture(one, 3, out, sizeof out) == 0 &&
                            command_contains(out, "\"synced\":[\"/tmp\"]"),
                  "one path, --json");
    const char *missing[] = { "sync", "/sync-test-nowhere" };
    COMMAND_CHECK(failures, command_run_capture(missing, 2, out, sizeof out) == 1 &&
                            command_contains(out, "sync-test-nowhere"),
                  "a missing path");
    printf("sync selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '-')
            return command_usage(&c, "no option %s", argv[i]);
    if (argc == 1) {
        int err = fs_sync();
        if (err < 0)
            command_error(&c, err, "some data could not be written");
        else if (c.json)
            json_bool(&c, "all", true);
        else
            command_print(&c, "All data written to the disks.\n");
        return command_end(&c);
    }
    if (c.json)
        json_array(&c, "synced");
    for (int i = 1; i < argc; i++) {
        char path[FILE_PATH_MAX];
        if (command_path(&c, argv[i], path) < 0)
            continue;
        /* The kernel syncs the file system a path would be on even when
         * nothing is there; a mistyped path is said, not "written". */
        struct file_info info;
        int err = file_lstat(path, &info);
        if (err == 0)
            err = fs_sync_path(path);
        if (err < 0) {
            command_fail(&c, "write out", path, err);
            continue;
        }
        if (c.json)
            json_string(&c, NULL, path);
        else
            command_print(&c, "Written to the disk: %s\n", path);
    }
    if (c.json)
        json_end_array(&c);
    return command_end(&c);
}
