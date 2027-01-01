/*
 * touch - make empty files (G8d: the kernel shell's `touch`, as a
 * program). One that exists is left as it is: the file systems keep no
 * separate "touched" time to set, and touch never empties a file.
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "touch",
    .group = HELP_GROUP_FILES,
    .usage = "touch FILE...",
    .about = "Makes each FILE as an empty file. One that exists is left as it is.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static void touch(const char *typed)
{
    char path[FILE_PATH_MAX];
    struct file_info info;
    if (command_path(&c, typed, path) < 0)
        return;
    if (file_stat(path, &info) == 0) {
        if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "path", path);
            json_string(&c, "result", "exists");
            json_end_object(&c);
        } else {
            command_print(&c, "%s already exists%s; it was left as it is\n", path,
                          info.type == FILE_TYPE_DIR ? " (a folder)" : "");
        }
        return;
    }
    if (c.preview) {
        command_would(&c, "Would create %s", path);
        return;
    }
    int file = file_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    if (file < 0) {
        command_fail(&c, "create", path, file);
        return;
    }
    handle_close(file);
    if (c.json) {
        json_object(&c, NULL);
        json_string(&c, "path", path);
        json_string(&c, "result", "created");
        json_end_object(&c);
    } else {
        command_print(&c, "Created %s\n", path);
    }
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], path[FILE_PATH_MAX], out[1024];
    struct file_info info;
    COMMAND_CHECK(failures, command_scratch("touch", dir) == 0, "make the test folder");
    snprintf(path, sizeof path, "%s/new.txt", dir);
    const char *preview[] = { "touch", "--preview", path };
    COMMAND_CHECK(failures, command_run_capture(preview, 3, out, sizeof out) == 0 &&
                            command_contains(out, "Would create") &&
                            file_stat(path, &info) == -ENOENT, "--preview makes nothing");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "touch", "--preview", "--json", path };
    COMMAND_CHECK(failures, command_run_capture(pj, 4, out, sizeof out) == 0 &&
                            command_json_whole(out) &&
                            command_contains(out, "\"would\":\"Would create") &&
                            file_stat(path, &info) == -ENOENT, "--preview --json");
    const char *make[] = { "touch", path };
    COMMAND_CHECK(failures, command_run_capture(make, 2, out, sizeof out) == 0 &&
                            command_contains(out, "Created") &&
                            file_stat(path, &info) == 0 && info.size == 0, "made empty");
    COMMAND_CHECK(failures, file_save_atomic(path, "keep", 4) == 0, "write it");
    COMMAND_CHECK(failures, command_run_capture(make, 2, out, sizeof out) == 0 &&
                            command_contains(out, "left as it is") &&
                            file_stat(path, &info) == 0 && info.size == 4, "never emptied");
    /* A name with terminal codes (ESC, BEL, a C1 CSI): every line about
     * it - the preview, the done line, the error - shows them as text,
     * never as codes (K1445, audit 16 L3). */
    snprintf(path, sizeof path, "%s/\x1b]0;kt\x07\xc2\x9b" "2Jx", dir);
    const char *hostile[] = { "touch", path };
    const char *hostile_preview[] = { "touch", "--preview", path };
    COMMAND_CHECK(failures, command_run_capture(hostile_preview, 3, out, sizeof out) == 0 &&
                            strchr(out, 0x1b) == NULL && strchr(out, 0x07) == NULL &&
                            !command_contains(out, "\xc2\x9b") &&
                            command_contains(out, "Would create") &&
                            command_contains(out, "\\x1b]0;kt\\x07\\u009b2Jx"),
                  "a preview's name shown as text");
    COMMAND_CHECK(failures, command_run_capture(hostile, 2, out, sizeof out) == 0 &&
                            strchr(out, 0x1b) == NULL && strchr(out, 0x07) == NULL &&
                            !command_contains(out, "\xc2\x9b") &&
                            command_contains(out, "Created") &&
                            command_contains(out, "\\x1b]0;kt\\x07\\u009b2Jx"),
                  "a done line's name shown as text");
    file_delete(path);
    snprintf(path, sizeof path, "%s/\x1b[2J/x", dir);
    const char *hostile_missing[] = { "touch", path };
    COMMAND_CHECK(failures, command_run_capture(hostile_missing, 2, out, sizeof out) == 1 &&
                            strchr(out, 0x1b) == NULL && command_contains(out, "\\x1b[2J"),
                  "an error line's name shown as text");
    /* A name with a carriage return and a line break (review of K1430,
     * L1): shown as \x0d and \x0a, so it can't go back over its line
     * ("Created 0 files") or forge another; the line's own end stays. */
    snprintf(path, sizeof path, "%s/a\rCreated nothing\nfake", dir);
    const char *line_name[] = { "touch", path };
    COMMAND_CHECK(failures, command_run_capture(line_name, 2, out, sizeof out) == 0 &&
                            strchr(out, '\r') == NULL && strchr(out, '\n') != NULL &&
                            strchr(out, '\n')[1] == '\0' &&
                            command_contains(out, "a\\x0dCreated nothing\\x0afake"),
                  "a done line's CR and LF shown as text");
    file_delete(path);
    snprintf(path, sizeof path, "%s/b\rno\n/x", dir);
    const char *line_missing[] = { "touch", path };
    COMMAND_CHECK(failures, command_run_capture(line_missing, 2, out, sizeof out) == 1 &&
                            strchr(out, '\r') == NULL && command_contains(out, "b\\x0dno\\x0a/x"),
                  "an error line's CR and LF shown as text");
    snprintf(path, sizeof path, "%s/no/such", dir);
    const char *deep[] = { "touch", path };
    COMMAND_CHECK(failures, command_run_capture(deep, 2, out, sizeof out) == 1 &&
                            command_contains(out, "there is no "), "a missing folder named");
    command_scratch_remove(dir);
    printf("touch selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "which file?");
    if (c.json)
        json_array(&c, "files");
    for (int i = first; i < argc; i++)
        touch(argv[i]);
    return command_end(&c);
}
