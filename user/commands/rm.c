/*
 * rm - delete files, and with -r folders with everything in them (G8d:
 * the kernel shell's `rm`, as a program).
 *
 *   rm [-r] [-f] PATH...
 *     -r   folders too, with everything in them
 *     -f   no failure for a PATH that isn't there
 *
 * A link is deleted itself, never what it points to: rm -r never reaches
 * outside the tree, and refuses a tree with another volume mounted inside
 * it (audit 13: unmount that first) or holding the folder a bind mount
 * shows (/vault/alice for /home/alice), judged by the REAL path (links on
 * the way resolved); the walk never enters a mount even if one comes
 * after that check (fileops' tree_remove; review r3, findings 4-6). A
 * part that can't go is said with its reason, and
 * the rest still goes; the summary says how much went. --preview counts
 * what would go and deletes nothing.
 */
#include "command.h"
#include "fileops/fileops.h"
#include "lib/errno.h"

#define MAX_DEPTH 64

static struct command c = {
    .name = "rm",
    .group = HELP_GROUP_FILES,
    .usage = "rm [-r] [-f] PATH...",
    .about = "Deletes files. There is no undo: deleted files don't go to the Trash.\n"
             "  -r   folders too, with everything in them (links go themselves,\n"
             "       never what they point to)\n"
             "  -f   no failure for a PATH that isn't there",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static bool recursive, force;

/* tree_remove's failures, said with their reason. */
static void walk_failed(void *arg, const char *verb, const char *path, int err)
{
    (void)arg;
    if (err == -EXDEV)
        command_error(&c, err, "%s is another volume mounted there: it was left (unmount "
                      "it first)", path);
    else if (err == -ENAMETOOLONG)
        command_error(&c, err, "%s is nested more than %d folders deep; it was left", path,
                      MAX_DEPTH);
    else
        command_fail(&c, verb, path, err);
}

/* Delete the folder at the real path `path` and everything in it
 * (fileops' tree_remove: never through a link, never into another
 * mount). Counts what went; every failure is said. 0, or the first error. */
static int remove_tree(const char *path, uint64_t *removed)
{
    struct tree_remove t = { .failure = walk_failed, .max_depth = MAX_DEPTH };
    int err = tree_remove(path, &t);
    *removed = t.files + t.folders;
    return err;
}

static void said(const char *path, const char *result, uint64_t items)
{
    json_object(&c, NULL);
    json_string(&c, "path", path);
    json_string(&c, "result", result);
    json_uint(&c, "items", items);
    json_end_object(&c);
}

static void remove_path(const char *typed)
{
    char path[FILE_PATH_MAX];
    struct file_info info;
    if (command_path(&c, typed, path) < 0)
        return;
    int err = file_lstat(path, &info);          /* a link goes, not what it names */
    if (err == -ENOENT && force)
        return;
    if (err < 0) {
        command_fail(&c, "delete", path, err);
        return;
    }
    /* The real path (review r3, finding 4): links on the way resolved, the
     * last part not followed - what is checked below is what goes. */
    err = path_real(path, path);
    if (err < 0) {
        command_fail(&c, "delete", path, err);
        return;
    }
    if (info.type == FILE_TYPE_DIR && !recursive) {
        command_error(&c, -EISDIR, "%s is a folder: use rmdir (an empty one), or rm -r "
                      "(with everything in it)", path);
        return;
    }
    if (info.type == FILE_TYPE_DIR && (path_is_root(path) || path_is_top_level(path))) {
        command_error(&c, -EBUSY, "%s is a volume (or the root): it can't be deleted", path);
        return;
    }
    if (info.type == FILE_TYPE_DIR) {
        /* Audit 13: never into another volume mounted inside the tree (a
         * stick at /home/root/stick): refused before anything goes. */
        char mounted[FILE_PATH_MAX];
        int held = path_holds_mount(path, mounted);
        if (held < 0) {
            command_error(&c, held, "can't tell what is mounted inside %s (%s); nothing was "
                          "deleted", path, error_name(held));
            return;
        }
        if (held > 0) {
            command_error(&c, -EBUSY, "%s holds a mounted volume (%s): unmount it first "
                          "('umount %s'); nothing was deleted", path, mounted, mounted);
            return;
        }
    }
    if (c.preview) {
        struct tree_count count = { 0, 0, 0 };
        if (info.type == FILE_TYPE_DIR)
            err = tree_count(path, &count, NULL);
        else
            count.files = 1;
        char size[24];
        command_size_text(count.bytes, size, sizeof size);
        if (c.json)
            said(path, "would delete", count.files + count.folders);
        else if (info.type == FILE_TYPE_DIR)
            command_print(&c, "Would delete the folder %s and everything in it: %u file(s), "
                          "%u folder(s), %s%s\n", path, count.files,
                          count.folders > 0 ? count.folders - 1 : 0, size,   /* nit: no wrap */
                          err < 0 ? " (or more: a part couldn't be read)" : "");
        else
            command_print(&c, "Would delete %s\n", path);
        return;
    }
    if (info.type != FILE_TYPE_DIR) {
        err = file_delete(path);
        if (err < 0)
            command_fail(&c, "delete", path, err);
        else if (c.json)
            said(path, "deleted", 1);
        else
            command_print(&c, "Deleted %s\n", path);
        return;
    }
    uint64_t removed = 0;
    err = remove_tree(path, &removed);
    if (c.json)
        said(path, err == 0 ? "deleted" : removed > 0 ? "partly deleted" : "not deleted",
             removed);
    else if (err == 0 && removed <= 1)
        command_print(&c, "Deleted the folder %s (it was empty)\n", path);
    else if (err == 0)
        command_print(&c, "Deleted the folder %s and everything in it (%lu item%s)\n", path,
                      (unsigned long)(removed - 1), removed == 2 ? "" : "s");
    else if (removed > 0)
        command_print(&c, "rm: %s is not deleted whole: %lu item%s in it went\n", path,
                      (unsigned long)removed, removed == 1 ? "" : "s");
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], tree[FILE_PATH_MAX], path[FILE_PATH_MAX], out[2048];
    struct file_info info;
    COMMAND_CHECK(failures, command_scratch("rm", dir) == 0, "make the test folder");
    snprintf(tree, sizeof tree, "%s/tree", dir);
    COMMAND_CHECK(failures, dir_create(tree) == 0, "make tree/");
    snprintf(path, sizeof path, "%s/tree/sub", dir);
    COMMAND_CHECK(failures, dir_create(path) == 0, "make tree/sub/");
    snprintf(path, sizeof path, "%s/tree/sub/f", dir);
    COMMAND_CHECK(failures, file_save_atomic(path, "abc", 3) == 0, "write tree/sub/f");
    snprintf(path, sizeof path, "%s/tree/g", dir);
    COMMAND_CHECK(failures, file_save_atomic(path, "d", 1) == 0, "write tree/g");

    const char *folder[] = { "rm", tree };
    COMMAND_CHECK(failures, command_run_capture(folder, 2, out, sizeof out) == 1 &&
                            command_contains(out, "is a folder: use rmdir"),
                  "a folder needs -r");
    const char *preview[] = { "rm", "--preview", "-r", tree };
    COMMAND_CHECK(failures, command_run_capture(preview, 4, out, sizeof out) == 0 &&
                            command_contains(out, "2 file(s), 1 folder(s), 4 B") &&
                            file_stat(path, &info) == 0, "--preview counts, deletes nothing");
    const char *one[] = { "rm", path };
    COMMAND_CHECK(failures, command_run_capture(one, 2, out, sizeof out) == 0 &&
                            command_contains(out, "Deleted ") &&
                            file_stat(path, &info) == -ENOENT, "deletes a file");
    COMMAND_CHECK(failures, command_run_capture(one, 2, out, sizeof out) == 1 &&
                            command_contains(out, "there is no "), "a missing one fails");
    const char *f[] = { "rm", "-f", path };
    COMMAND_CHECK(failures, command_run_capture(f, 3, out, sizeof out) == 0, "-f: no failure");
    const char *r[] = { "rm", "-r", "--json", tree };
    COMMAND_CHECK(failures, command_run_capture(r, 4, out, sizeof out) == 0 &&
                            command_contains(out, "\"result\":\"deleted\",\"items\":3") &&
                            file_stat(tree, &info) == -ENOENT, "-r deletes the tree");
    const char *top[] = { "rm", "-r", "/tmp" };
    COMMAND_CHECK(failures, command_run_capture(top, 3, out, sizeof out) == 1 &&
                            command_contains(out, "is a volume"), "a volume is refused");
    command_scratch_remove(dir);
    printf("rm selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        if (!command_flags(argv[first], "rRf", &flags))
            return command_usage(&c, "no option %s", argv[first]);
    }
    recursive = flags & 3;
    force = flags & 4;
    if (first == argc)
        return command_usage(&c, "what should be deleted?");
    if (c.json)
        json_array(&c, "paths");
    for (int i = first; i < argc; i++)
        remove_path(argv[i]);
    return command_end(&c);
}
