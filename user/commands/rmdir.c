/*
 * rmdir - remove empty folders (G8d: the kernel shell's `rmdir`, as a
 * program). A full one is refused with the way to delete it anyway.
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "rmdir",
    .group = HELP_GROUP_FILES,
    .usage = "rmdir FOLDER...",
    .about = "Removes each FOLDER, which must be empty ('rm -r' deletes a full one).",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static void remove_folder(const char *typed)
{
    char path[FILE_PATH_MAX];
    struct file_info info;
    if (command_path(&c, typed, path) < 0)
        return;
    int err = file_lstat(path, &info);
    if (err == 0 && info.type != FILE_TYPE_DIR) {
        command_error(&c, -ENOTDIR, "%s is a %s, not a folder: use rm", path,
                      info.type == FILE_TYPE_LINK ? "link" : "file");
        return;
    }
    if (err == 0 && c.preview) {
        command_would(&c, "Would remove the folder %s (if it is empty)", path);
        return;
    }
    if (err == 0)
        err = dir_delete(path);
    if (err == -ENOTEMPTY)
        command_error(&c, err, "%s is not empty ('rm -r %s' deletes it with everything in it)",
                      path, typed);
    else if (err < 0)
        command_fail(&c, "remove", path, err);
    else if (c.json) {
        json_object(&c, NULL);
        json_string(&c, "path", path);
        json_string(&c, "result", "removed");
        json_end_object(&c);
    } else {
        command_print(&c, "Removed the folder %s\n", path);
    }
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], path[FILE_PATH_MAX], inner[FILE_PATH_MAX], out[1024];
    struct file_info info;
    COMMAND_CHECK(failures, command_scratch("rmdir", dir) == 0, "make the test folder");
    snprintf(path, sizeof path, "%s/full", dir);
    snprintf(inner, sizeof inner, "%s/full/x", dir);
    COMMAND_CHECK(failures, dir_create(path) == 0 && file_save_atomic(inner, "x", 1) == 0,
                  "make full/x");
    const char *full[] = { "rmdir", path };
    COMMAND_CHECK(failures, command_run_capture(full, 2, out, sizeof out) == 1 &&
                            command_contains(out, "is not empty ('rm -r"), "a full one refused");
    const char *file[] = { "rmdir", inner };
    COMMAND_CHECK(failures, command_run_capture(file, 2, out, sizeof out) == 1 &&
                            command_contains(out, "not a folder: use rm"), "a file refused");
    COMMAND_CHECK(failures, file_delete(inner) == 0, "empty it");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "rmdir", "--preview", "--json", path };
    COMMAND_CHECK(failures, command_run_capture(pj, 4, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":") &&
                            file_stat(path, &info) == 0, "--preview --json");
    COMMAND_CHECK(failures, command_run_capture(full, 2, out, sizeof out) == 0 &&
                            file_stat(path, &info) == -ENOENT, "an empty one goes");
    command_scratch_remove(dir);
    printf("rmdir selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
    if (first == argc)
        return command_usage(&c, "which folder?");
    if (c.json)
        json_array(&c, "folders");
    for (int i = first; i < argc; i++)
        remove_folder(argv[i]);
    return command_end(&c);
}
