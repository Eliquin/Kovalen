/*
 * mv - move or rename (G8d: the kernel shell's `mv`, as a program).
 *
 *   mv FROM TO               TO a folder: FROM goes into it
 *   mv FROM... FOLDER
 *
 * On one volume it is a rename, done in one step. To another volume a
 * file is copied safely beside TO, the original deleted, and only then
 * does the copy take TO's place (if the delete fails the copy goes again
 * and a file already at TO is untouched: never two copies, never none;
 * audit 16 H1); a folder is moved the way Files moves one (fileops
 * move_tree: copied whole, then deleted).
 */
#include "command.h"
#include "fileops/fileops.h"
#include "lib/errno.h"

static struct command c = {
    .name = "mv",
    .group = HELP_GROUP_FILES,
    .usage = "mv FROM TO\n       mv FROM... FOLDER",
    .about = "Moves or renames. To another volume, files and folders are copied and the\n"
             "originals deleted once the copy is whole.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* "Renamed a.txt to b.txt in /disk3" when the folder stays the same,
 * else "Moved /disk3/a.txt to /disk1/a.txt". */
static void say_moved(const char *from, const char *to)
{
    if (c.json) {
        json_object(&c, NULL);
        json_string(&c, "from", from);
        json_string(&c, "to", to);
        json_string(&c, "result", c.preview ? "would move" : "moved");
        json_end_object(&c);
        return;
    }
    char a[FILE_PATH_MAX], b[FILE_PATH_MAX];
    path_parent(from, a);
    path_parent(to, b);
    if (strcmp(a, b) == 0)
        command_print(&c, "%s %s to %s in %s\n", c.preview ? "Would rename" : "Renamed",
                      path_name(from), path_name(to), a);
    else
        command_print(&c, "%s %s to %s\n", c.preview ? "Would move" : "Moved", from, to);
}

/* Another volume, a link: made anew at `to` (which must not be there:
 * file_symlink never replaces), then the original deleted - or, if that
 * fails, the new link deleted again. 0, or the error (said). */
static int link_across(const char *from, const char *to)
{
    char target[FILE_PATH_MAX];
    long n = file_readlink(from, target, sizeof target);
    int err = n < 0 ? (int)n : file_symlink(target, to);
    if (err < 0) {
        command_fail(&c, "make the link", to, err);
        return err;
    }
    err = file_delete(from);
    if (err < 0) {
        file_delete(to);                /* ours: made just now */
        command_fail(&c, "delete", from, err);
        command_error(&c, 0, "so the new link %s was deleted again: nothing moved", to);
    }
    return err;
}

/* Another volume, a file. The order keeps every byte somewhere whatever
 * fails (audit 16, H1: the copy used to replace `to` first, and a failed
 * delete of the original - a read-only stick, a folder without write
 * permission - then deleted `to` too: the file that was there before was
 * gone, and mv said nothing moved):
 *   1. the copy, whole and synced, beside `to` under a temporary name;
 *   2. the original deleted - failing, the copy goes and `to` is as it
 *      was: nothing moved, truly;
 *   3. the copy takes `to`'s place in one step - failing, it stays under
 *      its temporary name, and the message says where.
 * 0, or the error (said). */
static int file_across(const char *from, const char *to)
{
    struct file_save staged;
    uint64_t copied;
    bool reading;
    int err = command_copy_file_staged(from, to, &staged, &copied, &reading);
    if (err < 0) {
        command_fail(&c, reading ? "read" : "write", reading ? from : to, err);
        return err;
    }
    err = file_delete(from);
    if (err < 0) {
        file_save_abort(&staged);       /* the copy only: `to` untouched */
        command_fail(&c, "delete", from, err);
        command_error(&c, 0, "so nothing moved: %s is as it was", to);
        return err;
    }
    err = file_save_put_in_place(&staged);
    if (err < 0) {
        command_fail(&c, "name the moved file", to, err);
        command_error(&c, 0, "%s is now at %s (the original is deleted): rename it", from,
                      staged.temp);
    }
    return err;
}

/* Another volume: a file or a link. 0, or the error (said). */
static int move_across(const char *from, const char *to, const struct file_info *info)
{
    return info->type == FILE_TYPE_LINK ? link_across(from, to) : file_across(from, to);
}

static void move_one(const char *typed_from, const char *typed_to)
{
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    struct file_info info;
    if (command_path(&c, typed_from, from) < 0)
        return;
    int err = file_lstat(from, &info);          /* a link moves itself */
    if (err < 0) {
        command_fail(&c, "move", from, err);
        return;
    }
    if (command_destination(&c, from, typed_to, to) < 0)
        return;
    if (strcmp(from, to) == 0) {
        command_error(&c, -EINVAL, "%s and %s are the same", from, to);
        return;
    }
    if (info.type == FILE_TYPE_DIR && path_is_within(to, from)) {
        command_error(&c, -EINVAL, "can't move the folder %s into itself", from);
        return;
    }
    if (c.preview) {
        struct file_info old;
        if (file_lstat(to, &old) == 0 && !c.json)
            command_print(&c, "(%s is there already: the move would %s)\n", to,
                          old.type == FILE_TYPE_DIR ? "fail unless it is an empty folder"
                                                    : "replace it");
        say_moved(from, to);
        return;
    }
    err = file_rename(from, to);
    if (err == -EXDEV && info.type == FILE_TYPE_DIR) {
        struct op_report report;
        report_init(&report);
        err = move_tree(from, to, &report, NULL);
        for (unsigned i = 0; i < report.failures && i < REPORT_LINES; i++)
            command_error(&c, err, "%s", report.lines[i]);
        if (err < 0 && report.failures == 0)
            command_fail(&c, "move", from, err);
        if (err < 0)
            return;
    } else if (err == -EXDEV) {
        if (move_across(from, to, &info) < 0)
            return;
        err = 0;
    }
    if (err == 0) {
        say_moved(from, to);
        return;
    }
    /* Which of the two is in the way. */
    struct fs_info volume;
    bool from_read_only = fs_info(from, &volume) == 0 && volume.read_only;
    if (err == -ENOENT || err == -ENOTDIR || err == -EEXIST || err == -ENOTEMPTY ||
        err == -EISDIR || (err == -EROFS && !from_read_only))
        command_fail(&c, "move to", to, err);
    else
        command_fail(&c, "move", from, err);
}

/* The entries in `dir` ("." and ".." are never listed), or an error. */
static int entries_in(const char *dir)
{
    int h = file_open(dir, FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return h;
    struct file_entry e;
    int n = 0, r;
    while ((r = dir_read(h, &e)) == 1)
        if (strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0)
            n++;
    handle_close(h);
    return r < 0 ? r : n;
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], a[FILE_PATH_MAX], b[FILE_PATH_MAX], sub[FILE_PATH_MAX];
    char path[FILE_PATH_MAX], out[2048];
    struct file_info info;
    COMMAND_CHECK(failures, command_scratch("mv", dir) == 0, "make the test folder");
    snprintf(a, sizeof a, "%s/a", dir);
    snprintf(b, sizeof b, "%s/b", dir);
    snprintf(sub, sizeof sub, "%s/sub", dir);
    COMMAND_CHECK(failures, file_save_atomic(a, "123", 3) == 0 && dir_create(sub) == 0,
                  "make a and sub/");
    const char *preview[] = { "mv", "--preview", a, b };
    COMMAND_CHECK(failures, command_run_capture(preview, 4, out, sizeof out) == 0 &&
                            command_contains(out, "Would rename a to b") &&
                            file_stat(a, &info) == 0, "--preview moves nothing");
    const char *ab[] = { "mv", a, b };
    COMMAND_CHECK(failures, command_run_capture(ab, 3, out, sizeof out) == 0 &&
                            command_contains(out, "Renamed a to b in ") &&
                            file_stat(a, &info) == -ENOENT && file_stat(b, &info) == 0,
                  "renames");
    snprintf(path, sizeof path, "%s/sub/b", dir);
    const char *into[] = { "mv", b, sub };
    COMMAND_CHECK(failures, command_run_capture(into, 3, out, sizeof out) == 0 &&
                            command_contains(out, "Moved ") && file_stat(path, &info) == 0,
                  "moves into a folder");
    const char *self[] = { "mv", dir, sub };
    COMMAND_CHECK(failures, command_run_capture(self, 3, out, sizeof out) == 1 &&
                            command_contains(out, "into itself"), "not into itself");
    COMMAND_CHECK(failures, command_run_capture(ab, 3, out, sizeof out) == 1 &&
                            command_contains(out, "there is no "), "a missing one is named");
    /* Audit 16, H1: across volumes from a place the original can't be
     * deleted from (the read-only boot image), onto a file that is there:
     * refused, and that file keeps its content - it was deleted once. */
    static const char ro_source[] = "/res/login-k.png";
    char old[8] = { 0 };
    int h = -1;
    COMMAND_CHECK(failures, file_stat(ro_source, &info) == 0 &&
                            file_save_atomic(b, "old", 3) == 0, "make b");
    const char *ro[] = { "mv", ro_source, b };
    COMMAND_CHECK(failures, command_run_capture(ro, 3, out, sizeof out) == 1 &&
                            command_contains(out, "nothing moved") &&
                            file_stat(ro_source, &info) == 0 &&
                            (h = file_open(b, FILE_READ)) >= 0 &&
                            file_read(h, old, sizeof old) == 3 && memcmp(old, "old", 3) == 0,
                  "a failed delete keeps the file that was at TO");
    if (h >= 0)
        handle_close(h);
    /* ...and no copy is left beside it. */
    COMMAND_CHECK(failures, entries_in(dir) == 2, "no copy left behind");
    command_scratch_remove(dir);
    printf("mv selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
    if (first < argc && argv[first][0] == '-' && argv[first][1] != '\0' && first == 1)
        return command_usage(&c, "no option %s", argv[first]);
    int count = argc - first;
    if (count < 2)
        return command_usage(&c, count == 0 ? "what should be moved?" : "moved where?");
    const char *to = argv[argc - 1];
    if (count > 2) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        if (command_path(&c, to, path) < 0)
            return command_end(&c);
        if (file_stat(path, &info) < 0 || info.type != FILE_TYPE_DIR) {
            command_error(&c, -ENOTDIR, "%s is not a folder: several things are moved "
                          "into a folder", path);
            return command_end(&c);
        }
    }
    if (c.json)
        json_array(&c, "moves");
    for (int i = first; i < argc - 1; i++)
        move_one(argv[i], to);
    return command_end(&c);
}
