/*
 * cp - copy files, and with -r folders (G8d: the kernel shell's `cp`, as
 * a program).
 *
 *   cp [-r] FROM... TO       TO a folder: the copies go into it
 *
 * A file is copied safely (command_copy_file): a failure, Ctrl+C or a
 * power cut leaves TO as it was, never half written. A link is copied as
 * what it points to. -r copies a folder with everything in it, into a
 * folder that isn't there yet (fileops: copy_tree never overwrites).
 */
#include "command.h"
#include "fileops/fileops.h"
#include "lib/errno.h"

static struct command c = {
    .name = "cp",
    .group = HELP_GROUP_FILES,
    .usage = "cp [-r] FROM TO\n       cp [-r] FROM... FOLDER",
    .about = "Copies files. A file that is there already is replaced, safely: until the\n"
             "copy is whole, the old one stays.\n"
             "  -r   folders too, with everything in them (into a new folder: an\n"
             "       existing one is never written over)",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static bool recursive;

static void said(const char *from, const char *to, const char *result, uint64_t bytes)
{
    json_object(&c, NULL);
    json_string(&c, "from", from);
    json_string(&c, "to", to);
    json_string(&c, "result", result);
    json_uint(&c, "bytes", bytes);
    json_end_object(&c);
}

/* A copy that failed for want of room: how much there is and how much it
 * needs ("no room on /disk3 for /disk3/a (2.1 MiB free, 5 MiB needed)"). */
static void say_no_room(const char *to, uint64_t needed)
{
    char folder[FILE_PATH_MAX], free_text[24], needed_text[24];
    struct fs_info info;
    path_parent(to, folder);
    if (fs_info(folder, &info) < 0) {
        command_fail(&c, "write", to, -ENOSPC);
        return;
    }
    command_size_text(info.free_bytes, free_text, sizeof free_text);
    command_size_text(needed, needed_text, sizeof needed_text);
    command_error(&c, -ENOSPC, "no room for %s (%s free, %s needed)", to, free_text,
                  needed_text);
}

static void copy_folder(const char *from, const char *to)
{
    struct file_info info;
    if (file_lstat(to, &info) == 0) {
        command_error(&c, -EEXIST, "%s already exists; cp -r copies a folder only into a "
                      "new one", to);
        return;
    }
    if (path_is_within(to, from)) {
        command_error(&c, -EINVAL, "can't copy the folder %s into itself", from);
        return;
    }
    if (c.preview) {
        struct tree_count count = { 0, 0, 0 };
        int err = tree_count(from, &count, NULL);
        char size[24];
        command_size_text(count.bytes, size, sizeof size);
        if (c.json)
            said(from, to, "would copy", count.bytes);
        else
            command_print(&c, "Would copy the folder %s to %s: %u file(s), %u folder(s), "
                          "%s%s\n", from, to, count.files, count.folders, size,
                          err < 0 ? " (or more: a part couldn't be read)" : "");
        return;
    }
    struct op_report report;
    report_init(&report);
    int err = copy_tree(from, to, &report, NULL);
    for (unsigned i = 0; i < report.failures && i < REPORT_LINES; i++)
        command_error(&c, err, "%s", report.lines[i]);
    if (report.failures > REPORT_LINES)
        command_error(&c, 0, "... and %u more failure(s)", report.failures - REPORT_LINES);
    if (err < 0 && report.failures == 0)
        command_fail(&c, "copy", from, err);
    char size[24];
    command_size_text(report.bytes, size, sizeof size);
    if (c.json)
        said(from, to, err == 0 ? "copied" : "partly copied", report.bytes);
    else if (err == 0)
        command_print(&c, "Copied the folder %s to %s (%u file(s), %u folder(s), %s)\n", from,
                      to, report.files, report.folders, size);
}

static void copy_one(const char *typed_from, const char *typed_to)
{
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    struct file_info info;
    if (command_path(&c, typed_from, from) < 0)
        return;
    int err = file_stat(from, &info);           /* a link: what it points to */
    if (err < 0) {
        command_fail(&c, "copy", from, err);
        return;
    }
    if (command_destination(&c, from, typed_to, to) < 0)
        return;
    if (strcmp(from, to) == 0) {
        command_error(&c, -EINVAL, "%s and %s are the same file", from, to);
        return;
    }
    if (info.type == FILE_TYPE_DIR) {
        if (!recursive)
            command_error(&c, -EISDIR, "%s is a folder: cp -r copies it with everything in it",
                          from);
        else
            copy_folder(from, to);
        return;
    }
    if (c.preview) {
        struct file_info old;
        char size[24];
        command_size_text(info.size, size, sizeof size);
        if (c.json)
            said(from, to, "would copy", info.size);
        else
            command_print(&c, "Would copy %s to %s (%s)%s\n", from, to, size,
                          file_stat(to, &old) == 0 ? ", replacing the file there" : "");
        return;
    }
    uint64_t copied;
    bool reading;
    err = command_copy_file(from, to, &copied, &reading);
    if (err == -ENOSPC && !reading)
        say_no_room(to, info.size);
    else if (err < 0)
        command_fail(&c, reading ? "read" : "write", reading ? from : to, err);
    else if (c.json)
        said(from, to, "copied", copied);
    else {
        char size[24];
        command_size_text(copied, size, sizeof size);
        command_print(&c, "Copied %s to %s (%s)\n", from, to, size);
    }
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], a[FILE_PATH_MAX], b[FILE_PATH_MAX], sub[FILE_PATH_MAX];
    char path[FILE_PATH_MAX], out[2048], data[16];
    struct file_info info;
    COMMAND_CHECK(failures, command_scratch("cp", dir) == 0, "make the test folder");
    snprintf(a, sizeof a, "%s/a", dir);
    snprintf(b, sizeof b, "%s/b", dir);
    snprintf(sub, sizeof sub, "%s/sub", dir);
    COMMAND_CHECK(failures, file_save_atomic(a, "12345", 5) == 0 && dir_create(sub) == 0,
                  "make a and sub/");
    const char *ab[] = { "cp", a, b };
    COMMAND_CHECK(failures, command_run_capture(ab, 3, out, sizeof out) == 0 &&
                            command_contains(out, "Copied ") &&
                            file_stat(b, &info) == 0 && info.size == 5, "copies a file");
    COMMAND_CHECK(failures, file_save_atomic(b, "x", 1) == 0, "change b");
    COMMAND_CHECK(failures, command_run_capture(ab, 3, out, sizeof out) == 0 &&
                            file_stat(b, &info) == 0 && info.size == 5, "replaces a file");
    const char *same[] = { "cp", a, a };
    int h = -1;
    COMMAND_CHECK(failures, command_run_capture(same, 3, out, sizeof out) == 1 &&
                            command_contains(out, "the same file") &&
                            (h = file_open(a, FILE_READ)) >= 0 &&
                            file_read(h, data, sizeof data) == 5, "never empties itself");
    if (h >= 0)
        handle_close(h);
    const char *into[] = { "cp", a, b, sub };
    snprintf(path, sizeof path, "%s/sub/b", dir);
    COMMAND_CHECK(failures, command_run_capture(into, 4, out, sizeof out) == 0 &&
                            file_stat(path, &info) == 0, "copies into a folder");
    const char *folder[] = { "cp", sub, b };
    COMMAND_CHECK(failures, command_run_capture(folder, 3, out, sizeof out) == 1 &&
                            command_contains(out, "cp -r copies it"), "a folder needs -r");
    snprintf(path, sizeof path, "%s/copy", dir);
    const char *preview[] = { "cp", "--preview", "-r", sub, path };
    COMMAND_CHECK(failures, command_run_capture(preview, 5, out, sizeof out) == 0 &&
                            command_contains(out, "Would copy the folder") &&
                            file_stat(path, &info) == -ENOENT, "--preview copies nothing");
    const char *tree[] = { "cp", "-r", sub, path };
    COMMAND_CHECK(failures, command_run_capture(tree, 4, out, sizeof out) == 0 &&
                            command_contains(out, "2 file(s)"), "-r copies the tree");
    /* Again: "copy" is a folder now, so the copy goes into it (copy/sub);
     * a third time copy/sub is there, and nothing is written over. */
    char inner[FILE_PATH_MAX];
    snprintf(inner, sizeof inner, "%s/copy/sub", dir);
    COMMAND_CHECK(failures, command_run_capture(tree, 4, out, sizeof out) == 0 &&
                            file_stat(inner, &info) == 0, "-r into an existing folder");
    COMMAND_CHECK(failures, command_run_capture(tree, 4, out, sizeof out) == 1 &&
                            command_contains(out, "already exists"), "-r never overwrites");
    const char *self[] = { "cp", "-r", dir, sub };
    COMMAND_CHECK(failures, command_run_capture(self, 4, out, sizeof out) == 1 &&
                            command_contains(out, "into itself"), "not into itself");
    command_scratch_remove(dir);
    printf("cp selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        if (!command_flags(argv[first], "rR", &flags))
            return command_usage(&c, "no option %s", argv[first]);
    }
    recursive = flags != 0;
    int count = argc - first;
    if (count < 2)
        return command_usage(&c, count == 0 ? "what should be copied?" : "copied where?");
    const char *to = argv[argc - 1];
    if (count > 2) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        if (command_path(&c, to, path) < 0)
            return command_end(&c);
        if (file_stat(path, &info) < 0 || info.type != FILE_TYPE_DIR) {
            command_error(&c, -ENOTDIR, "%s is not a folder: several things are copied "
                          "into a folder", path);
            return command_end(&c);
        }
    }
    if (c.json)
        json_array(&c, "copies");
    for (int i = first; i < argc - 1; i++)
        copy_one(argv[i], to);
    return command_end(&c);
}
