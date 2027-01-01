/*
 * du - how big each folder is (G8d: the kernel shell's `du`, as a
 * program).
 *
 *   du [FOLDER]      each folder in FOLDER (the working folder when none)
 *                    with its size and file count, the loose files, and
 *                    the whole
 *
 * Sizes are the files' lengths. Symbolic links are neither followed nor
 * counted: what a link points to is counted where it is, and a link to a
 * folder above would count it forever. What can't be read is said, and
 * the total is then "at least".
 */
#include "command.h"
#include "fileops/fileops.h"
#include "lib/errno.h"

#define MAX_DEPTH 64

static struct command c = {
    .name = "du",
    .group = HELP_GROUP_FILES,
    .usage = "du [FOLDER]",
    .about = "Shows how big each folder in FOLDER is (the working folder when none), and\n"
             "the whole. Links are not followed.",
    .options = COMMAND_JSON,
};

struct size {
    uint64_t bytes, files;
    bool missed;                        /* a part could not be read */
};

static void tree_size(const char *path, int depth, struct size *s)
{
    struct listing l;
    if (depth > MAX_DEPTH || listing_load(&l, path) < 0) {
        s->missed = true;
        return;
    }
    for (size_t i = 0; i < l.count; i++) {
        char child[FILE_PATH_MAX];
        struct file_info info;
        if (path_join(path, item_name(&l, &l.items[i]), child) < 0 ||
            file_lstat(child, &info) < 0) {
            s->missed = true;
            continue;
        }
        if (info.type == FILE_TYPE_DIR)
            tree_size(child, depth + 1, s);
        else if (info.type == FILE_TYPE_FILE) {
            s->bytes += info.size;
            s->files++;
        }
    }
    listing_free(&l);
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], path[FILE_PATH_MAX], out[2048];
    COMMAND_CHECK(failures, command_scratch("du", dir) == 0, "make the test folder");
    snprintf(path, sizeof path, "%s/sub", dir);
    COMMAND_CHECK(failures, dir_create(path) == 0, "make sub/");
    snprintf(path, sizeof path, "%s/sub/f", dir);
    COMMAND_CHECK(failures, file_save_atomic(path, "1234567890", 10) == 0, "sub/f");
    snprintf(path, sizeof path, "%s/loose", dir);
    COMMAND_CHECK(failures, file_save_atomic(path, "12", 2) == 0, "loose");
    snprintf(path, sizeof path, "%s/link", dir);
    COMMAND_CHECK(failures, file_symlink("..", path) == 0, "a link up");
    const char *plain[] = { "du", dir };
    COMMAND_CHECK(failures, command_run_capture(plain, 2, out, sizeof out) == 0 &&
                            command_contains(out, "10 B       1 files  sub/") &&
                            command_contains(out, "12 B       2 files  in all"),
                  "folders, loose files and the whole; the link not followed");
    const char *json[] = { "du", "--json", dir };
    COMMAND_CHECK(failures, command_run_capture(json, 3, out, sizeof out) == 0 &&
                            command_contains(out, "\"name\":\"sub\",\"bytes\":10,\"files\":1") &&
                            command_contains(out, "\"bytes\":12,\"files\":2,\"complete\":true"),
                  "--json");
    command_scratch_remove(dir);
    printf("du selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
    if (argc - first > 1)
        return command_usage(&c, "one folder at a time");
    char path[FILE_PATH_MAX];
    if (command_path(&c, first < argc ? argv[first] : ".", path) < 0)
        return command_end(&c);
    struct listing l;
    int err = listing_load(&l, path);
    if (err < 0) {
        command_fail(&c, "measure", path, err);
        return command_end(&c);
    }
    struct size all = { 0, 0, false };
    uint64_t loose = 0;
    if (c.json) {
        json_string(&c, "path", path);
        json_array(&c, "folders");
    }
    for (size_t i = 0; i < l.count; i++) {
        const char *name = item_name(&l, &l.items[i]);
        char child[FILE_PATH_MAX];
        struct file_info info;
        if (path_join(path, name, child) < 0 || file_lstat(child, &info) < 0) {
            all.missed = true;
            continue;
        }
        if (info.type == FILE_TYPE_FILE) {
            loose += info.size;
            all.files++;
            continue;
        }
        if (info.type != FILE_TYPE_DIR)
            continue;
        struct size s = { 0, 0, false };
        tree_size(child, 1, &s);
        if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "name", name);
            json_uint(&c, "bytes", s.bytes);
            json_uint(&c, "files", s.files);
            json_bool(&c, "complete", !s.missed);
            json_end_object(&c);
        } else {
            char text[24];
            command_size_text(s.bytes, text, sizeof text);
            command_print(&c, "%10s  %6lu files  %s/%s\n", text, (unsigned long)s.files, name,
                          s.missed ? "  (not all of it could be read)" : "");
        }
        all.bytes += s.bytes;
        all.files += s.files;
        all.missed |= s.missed;
    }
    size_t entries = l.count;
    listing_free(&l);
    all.bytes += loose;
    if (c.json) {
        json_end_array(&c);
        json_uint(&c, "loose_bytes", loose);
        json_uint(&c, "bytes", all.bytes);
        json_uint(&c, "files", all.files);
        json_bool(&c, "complete", !all.missed);
        return command_end(&c);
    }
    char text[24];
    if (entries == 0) {
        command_print(&c, "The folder %s is empty.\n", path);
        return command_end(&c);
    }
    if (loose > 0) {
        command_size_text(loose, text, sizeof text);
        command_print(&c, "%10s  (the files directly in %s)\n", text, path);
    }
    command_size_text(all.bytes, text, sizeof text);
    command_print(&c, "%10s  %6lu files  in all%s\n", text, (unsigned long)all.files,
                  all.missed ? " (not all could be read: at least this much)" : "");
    return command_end(&c);
}
