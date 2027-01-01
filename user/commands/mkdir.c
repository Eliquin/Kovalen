/*
 * mkdir - make folders (G8d: the kernel shell's `mkdir`, as a program).
 *
 *   mkdir [-p] FOLDER...     -p: the folders on the way too, and no
 *                            failure when it is there already
 */
#include "command.h"
#include "fileops/fileops.h"
#include "lib/errno.h"

static struct command c = {
    .name = "mkdir",
    .group = HELP_GROUP_FILES,
    .usage = "mkdir [-p] FOLDER...",
    .about = "Makes each FOLDER.\n"
             "  -p   make the folders on the way too; one that is there already is fine",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static bool parents;

static void said(const char *path, const char *result)
{
    if (c.json) {
        json_object(&c, NULL);
        json_string(&c, "path", path);
        json_string(&c, "result", result);
        json_end_object(&c);
    } else if (strcmp(result, "created") == 0) {
        command_print(&c, "Created the folder %s\n", path);
    } else if (strcmp(result, "would create") == 0) {
        command_print(&c, "Would create the folder %s\n", path);
    }
}

/* Make `path`; with -p its parents first. 0 or the error (said). */
static int make(const char *path)
{
    struct file_info info;
    if (parents && file_stat(path, &info) == 0) {
        if (info.type == FILE_TYPE_DIR)
            return 0;
        command_fail(&c, "create", path, -EEXIST);
        return -EEXIST;
    }
    if (parents && !path_is_root(path)) {
        char parent[FILE_PATH_MAX];
        path_parent(path, parent);
        int err = make(parent);
        if (err < 0)
            return err;
    }
    if (c.preview) {
        said(path, "would create");
        return 0;
    }
    int err = dir_create(path);
    if (err == -EEXIST && parents) {
        /* There after all: made meanwhile by another program (fine, if a
         * folder), or a name that stat didn't follow - a link to nothing
         * (not fine). Every -EEXIST is said, the parents' too: it used to
         * end the walk without a word, exit 0, nothing made (audit 16,
         * M3). */
        if (file_stat(path, &info) == 0 && info.type == FILE_TYPE_DIR)
            return 0;
        command_fail(&c, "create", path, err);
        return err;
    }
    if (err < 0) {
        command_fail(&c, "create", path, err);
        return err;
    }
    said(path, "created");
    return 0;
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], path[FILE_PATH_MAX], out[1024];
    struct file_info info;
    COMMAND_CHECK(failures, command_scratch("mkdir", dir) == 0, "make the test folder");
    snprintf(path, sizeof path, "%s/a", dir);
    const char *one[] = { "mkdir", path };
    COMMAND_CHECK(failures, command_run_capture(one, 2, out, sizeof out) == 0 &&
                            file_stat(path, &info) == 0 && info.type == FILE_TYPE_DIR,
                  "makes a folder");
    COMMAND_CHECK(failures, command_run_capture(one, 2, out, sizeof out) == 1 &&
                            command_contains(out, "already exists"), "one that exists fails");
    snprintf(path, sizeof path, "%s/b/c/d", dir);
    const char *deep[] = { "mkdir", path };
    COMMAND_CHECK(failures, command_run_capture(deep, 2, out, sizeof out) == 1 &&
                            command_contains(out, "there is no "), "the missing part is named");
    const char *preview[] = { "mkdir", "--preview", "-p", path };
    COMMAND_CHECK(failures, command_run_capture(preview, 4, out, sizeof out) == 0 &&
                            command_contains(out, "Would create the folder") &&
                            file_stat(path, &info) == -ENOENT, "--preview makes nothing");
    const char *p[] = { "mkdir", "-p", path };
    COMMAND_CHECK(failures, command_run_capture(p, 3, out, sizeof out) == 0 &&
                            file_stat(path, &info) == 0, "-p makes the way");
    COMMAND_CHECK(failures, command_run_capture(p, 3, out, sizeof out) == 0,
                  "-p: one that exists is fine");
    /* Audit 16, M3: a link to nothing on the way - stat can't follow it,
     * the folder can't be made: exit 1 and said, never a silent 0. */
    char link[FILE_PATH_MAX];
    snprintf(link, sizeof link, "%s/dangling", dir);
    snprintf(path, sizeof path, "%s/dangling/x/y", dir);
    const char *through[] = { "mkdir", "-p", path };
    COMMAND_CHECK(failures, file_symlink("/no-such-folder-here", link) == 0 &&
                            command_run_capture(through, 3, out, sizeof out) == 1 &&
                            command_contains(out, "dangling") &&
                            file_stat(path, &info) < 0, "-p through a link to nothing fails");
    const char *at_link[] = { "mkdir", "-p", link };
    COMMAND_CHECK(failures, command_run_capture(at_link, 3, out, sizeof out) == 1,
                  "-p onto a link to nothing fails");
    command_scratch_remove(dir);
    printf("mkdir selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
    unsigned flags = 0;
    for (; first < argc && argv[first][0] == '-' && argv[first][1] != '\0'; first++) {
        if (strcmp(argv[first], "--") == 0) {
            first++;
            break;
        }
        if (!command_flags(argv[first], "p", &flags))
            return command_usage(&c, "no option %s", argv[first]);
    }
    parents = flags & 1;
    if (first == argc)
        return command_usage(&c, "which folder?");
    if (c.json)
        json_array(&c, "folders");
    for (int i = first; i < argc; i++) {
        char path[FILE_PATH_MAX];
        if (command_path(&c, argv[i], path) == 0)
            make(path);
    }
    return command_end(&c);
}
