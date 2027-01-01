/*
 * ls - list a folder, or show a file (G8d: the kernel shell's `ls`, as a
 * program).
 *
 *   ls [-l] [PATH...]
 *
 * Folders first, then files, by name ignoring case; a summary line at the
 * end ("3 file(s), 12 KiB; 2 dir(s)"). -l adds the permissions and the
 * owner, as on Unix:
 *
 *   drwxr-xr-x  user      users        <DIR>  2026-12-04 10:31  docs/
 *   -rw-r--r--  user      users          120  2026-12-04 10:30  notes.txt
 *   lrwxrwxrwx  user      users            9  2026-12-04 10:32  todo -> notes.txt
 *
 * A link to a folder lists the folder; any other link shows as itself.
 * --json gives every entry with all its fields (the -l ones always).
 */
#include "command.h"
#include "fileops/fileops.h"
#include "lib/errno.h"
#include "lib/safe_name.h"

#define MAX_LISTED 65536u               /* entries one folder may show     */

static struct command c = {
    .name = "ls",
    .group = HELP_GROUP_FILES,
    .usage = "ls [-l] [PATH...]",
    .about = "Lists a folder (the working folder when none is given), folders first.\n"
             "  -l   the permissions, owner and group too",
    .options = COMMAND_JSON,
};

static bool long_format;

static const char *type_word(uint32_t type)
{
    switch (type) {
    case FILE_TYPE_DIR:    return "folder";
    case FILE_TYPE_LINK:   return "link";
    case FILE_TYPE_DEVICE: return "device";
    default:               return "file";
    }
}

/* One entry. `path` is where it is (for a link's target), or NULL. */
static void show_entry(const struct file_entry *e, const char *path)
{
    char target[FILE_PATH_MAX];
    bool has_target = e->type == FILE_TYPE_LINK && path != NULL &&
                      file_readlink(path, target, sizeof target) >= 0;
    char mode[11], user[ACCOUNT_NAME_MAX + 8], group[ACCOUNT_NAME_MAX + 8];
    command_mode_text(e->type, e->mode, mode);
    command_user_name(e->uid, user, sizeof user);
    command_group_name(e->gid, group, sizeof group);
    if (c.json) {
        json_object(&c, NULL);
        json_string(&c, "name", e->name);
        json_string(&c, "type", type_word(e->type));
        json_uint(&c, "size", e->type == FILE_TYPE_DIR ? 0 : e->size);
        json_int(&c, "modified", e->modified);
        json_string(&c, "mode", mode);
        json_uint(&c, "mode_bits", e->mode);
        json_string(&c, "owner", user);
        json_string(&c, "group", group);
        if (has_target)
            json_string(&c, "target", target);
        json_end_object(&c);
        return;
    }
    char date[20], size[24];
    command_date_text(e->modified, date);
    if (e->type == FILE_TYPE_DIR)
        strlcpy(size, "<DIR>", sizeof size);
    else
        snprintf(size, sizeof size, "%lu", (unsigned long)e->size);
    if (long_format)
        command_print(&c, "  %s  %-9s %-9s ", mode, user, group);
    /* Names and link targets come from a disk: control bytes in them are
     * shown as text, never sent to the terminal (audit 13, lib/safe_name.h:
     * an ext4 name could set the Terminal's title and working folder, or
     * draw a fake prompt). --json escapes them itself. */
    static char name[SAFE_NAME_SIZE(FILE_NAME_MAX)], shown[SAFE_NAME_SIZE(FILE_PATH_MAX)];
    safe_name(e->name, name, sizeof name);
    if (has_target) {
        safe_name(target, shown, sizeof shown);
        command_print(&c, "  %12s  %s  %s -> %s\n", size, date, name, shown);
    } else {
        command_print(&c, "  %12s  %s  %s%s\n", size, date, name,
                      e->type == FILE_TYPE_DIR ? "/" : "");
    }
}

/* Folders first, then by name ignoring case. */
static int compare_entries(const struct file_entry *a, const struct file_entry *b)
{
    bool a_dir = a->type == FILE_TYPE_DIR, b_dir = b->type == FILE_TYPE_DIR;
    if (a_dir != b_dir)
        return a_dir ? -1 : 1;
    for (size_t i = 0;; i++) {
        char x = a->name[i], y = b->name[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y || x == '\0')
            return (unsigned char)x - (unsigned char)y;
    }
}

static void sort_entries(struct file_entry *list, size_t count)
{
    /* Shell sort: no recursion, no extra memory, fast enough for a folder. */
    for (size_t gap = count / 2; gap > 0; gap /= 2)
        for (size_t i = gap; i < count; i++) {
            struct file_entry t = list[i];
            size_t j = i;
            while (j >= gap && compare_entries(&list[j - gap], &t) > 0) {
                list[j] = list[j - gap];
                j -= gap;
            }
            list[j] = t;
        }
}

static void list_folder(const char *path)
{
    int dir = file_open(path, FILE_READ | FILE_DIRECTORY);
    if (dir < 0) {
        command_fail(&c, "list", path, dir);
        return;
    }
    size_t count = 0, capacity = 64;
    struct file_entry *list = malloc(capacity * sizeof *list);
    bool cut = false;
    int r = list != NULL ? 1 : -ENOMEM;
    while (r == 1) {
        if (count == capacity) {
            struct file_entry *grown = capacity < MAX_LISTED
                ? realloc(list, capacity * 2 * sizeof *list) : NULL;
            if (grown == NULL) {
                cut = true;
                break;
            }
            list = grown;
            capacity *= 2;
        }
        r = dir_read(dir, &list[count]);
        if (r == 1)
            count++;
    }
    handle_close(dir);
    if (r < 0) {
        command_fail(&c, "list", path, r);
        if (list == NULL)
            return;
    }
    sort_entries(list, count);

    if (c.json) {
        json_object(&c, NULL);
        json_string(&c, "path", path);
        json_string(&c, "type", "folder");
        json_array(&c, "entries");
    } else if (count == 0 && r >= 0) {
        command_print(&c, "  The folder is empty.\n");
        free(list);
        return;
    }
    uint64_t total = 0;
    size_t files = 0;
    char entry_path[FILE_PATH_MAX];
    for (size_t i = 0; i < count; i++) {
        bool named = path_join(path, list[i].name, entry_path) == 0;
        show_entry(&list[i], named ? entry_path : NULL);
        if (list[i].type != FILE_TYPE_DIR) {            /* files and links */
            files++;
            total += list[i].type == FILE_TYPE_FILE ? list[i].size : 0;
        }
    }
    if (c.json) {
        json_end_array(&c);
        json_uint(&c, "files", files);
        json_uint(&c, "folders", count - files);
        json_uint(&c, "bytes", total);
        json_bool(&c, "complete", !cut && r >= 0);
        json_end_object(&c);
    } else {
        char size[24];
        command_size_text(total, size, sizeof size);
        command_print(&c, "  %lu file(s), %s; %lu dir(s)%s\n", (unsigned long)files, size,
                      (unsigned long)(count - files), cut ? " (list cut short)" : "");
    }
    free(list);
}

static void list_path(const char *path, bool several)
{
    struct file_info info, followed;
    int err = file_lstat(path, &info);
    if (err < 0) {
        command_fail(&c, "list", path, err);
        return;
    }
    if (info.type == FILE_TYPE_LINK && file_stat(path, &followed) == 0 &&
        followed.type == FILE_TYPE_DIR)
        info = followed;
    if (info.type == FILE_TYPE_DIR) {
        if (several && !c.json)
            command_print(&c, "%s:\n", path);
        list_folder(path);
        return;
    }
    struct file_entry e = { .type = info.type, .size = info.size, .modified = info.modified,
                            .mode = info.mode, .uid = info.uid, .gid = info.gid };
    strlcpy(e.name, path_name(path), sizeof e.name);
    if (c.json) {
        json_object(&c, NULL);
        json_string(&c, "path", path);
        json_string(&c, "type", type_word(info.type));
        json_array(&c, "entries");
        show_entry(&e, path);
        json_end_array(&c);
        json_end_object(&c);
    } else {
        if (several)
            command_print(&c, "%s:\n", path);
        show_entry(&e, path);
    }
}

/* ---------------------------------------------------------- selftest -- */

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], path[FILE_PATH_MAX], out[4096];
    COMMAND_CHECK(failures, command_scratch("ls", dir) == 0, "make the test folder");
    snprintf(path, sizeof path, "%s/Beta.txt", dir);
    COMMAND_CHECK(failures, file_save_atomic(path, "hello\n", 6) == 0, "write Beta.txt");
    snprintf(path, sizeof path, "%s/alpha", dir);
    COMMAND_CHECK(failures, dir_create(path) == 0, "make alpha/");

    const char *plain[] = { "ls", dir };
    COMMAND_CHECK(failures, command_run_capture(plain, 2, out, sizeof out) == 0, "ls runs");
    char *a = strstr(out, "alpha/"), *b = strstr(out, "Beta.txt");
    COMMAND_CHECK(failures, a != NULL && b != NULL && a < b, "folders first, by name");
    COMMAND_CHECK(failures, command_contains(out, "1 file(s), 6 B; 1 dir(s)"), "the summary");

    const char *json[] = { "ls", "--json", dir };
    COMMAND_CHECK(failures, command_run_capture(json, 3, out, sizeof out) == 0, "ls --json");
    COMMAND_CHECK(failures, command_contains(out, "{\"command\":\"ls\",\"version\":1,"),
                  "the JSON header");
    COMMAND_CHECK(failures, command_contains(out, "\"name\":\"Beta.txt\",\"type\":\"file\","
                                                  "\"size\":6"), "an entry in JSON");
    COMMAND_CHECK(failures, command_contains(out, "\"errors\":[],\"ok\":true}"), "ok JSON");

    snprintf(path, sizeof path, "%s/none/x", dir);
    const char *missing[] = { "ls", "--json", path };
    COMMAND_CHECK(failures, command_run_capture(missing, 3, out, sizeof out) == 1,
                  "a missing path fails with 1");
    COMMAND_CHECK(failures, command_contains(out, "there is no ") &&
                            command_contains(out, "/none"), "the missing part is named");
    COMMAND_CHECK(failures, command_contains(out, "\"errno\":2") &&
                            command_contains(out, "\"ok\":false"), "the failure in JSON");

    /* A name with terminal control bytes (ext4 allows any byte but '/'):
     * shown as text, never sent to the terminal (audit 13). */
    snprintf(path, sizeof path, "%s/\x1b]0;kt\x07x", dir);
    COMMAND_CHECK(failures, file_save_atomic(path, "e", 1) == 0, "write a name with ESC");
    COMMAND_CHECK(failures, command_run_capture(plain, 2, out, sizeof out) == 0 &&
                            strchr(out, 0x1b) == NULL && strchr(out, 0x07) == NULL &&
                            command_contains(out, "\\x1b]0;kt\\x07x"),
                  "control bytes in a name shown as text");
    file_delete(path);

    const char *bad[] = { "ls", "-q" };
    COMMAND_CHECK(failures, command_run_capture(bad, 2, out, sizeof out) == COMMAND_USAGE_EXIT,
                  "an unknown option is a usage error");
    COMMAND_CHECK(failures, command_contains(out, "Usage: ls"), "the usage is shown");

    command_scratch_remove(dir);
    printf("ls selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        if (!command_flags(argv[first], "l", &flags))
            return command_usage(&c, "no option %s", argv[first]);
    }
    long_format = flags & 1;
    if (c.json)
        json_array(&c, "listings");
    if (first == argc)
        list_path(c.cwd, false);
    for (int i = first; i < argc; i++) {
        char path[FILE_PATH_MAX];
        if (command_path(&c, argv[i], path) == 0)
            list_path(path, argc - first > 1);
    }
    if (c.json)
        json_end_array(&c);
    return command_end(&c);
}
