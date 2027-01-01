/*
 * find - the files and folders below PATHs whose name, type, depth or
 * time match (K1787; a POSIX-like subset, find_rules.h):
 *
 *   find [PATH...] [-name PATTERN] [-type f|d|l] [-maxdepth N]
 *        [-mindepth N] [-newer FILE]
 *
 * SAFE BY DESIGN:
 *   - It never follows a symbolic link: a link is listed (as type l),
 *     never entered, and a PATH that is a link is listed, not followed.
 *     Each folder below a PATH is opened by its name inside the folder
 *     holding it (FILE_BENEATH_OPEN with FILE_NOFOLLOW), so a folder
 *     swapped for a link while find runs is refused, not followed.
 *   - It stays on the volume of each PATH (-xdev, always): a folder where
 *     another volume or a bind mount is mounted is listed but not
 *     entered (the confined open says -EXDEV). Give that folder as a
 *     PATH to search it.
 *   - Depth is capped at FIND_DEPTH_MAX (64) below each PATH, whatever
 *     -maxdepth says: a deeper folder is reported and counted, not
 *     entered.
 *   - Names are printed as text (command_print: terminal codes escaped,
 *     K1445), one per line.
 *   - A folder that can't be read (permission, a failing disk) is said on
 *     standard error and counted; the walk goes on, and find ends with
 *     exit 1.
 * -newer compares modified times in whole seconds (what a folder listing
 * carries), following FILE if it is a link, as POSIX says.
 */
#include "command.h"
#include "find_rules.h"
#include "lib/errno.h"

/* A printed path: the PATH as typed and the names below it. An absolute
 * path is at most FILE_PATH_MAX, so a relative one typed short is too. */
#define SHOWN_MAX (FILE_PATH_MAX * 2)

static struct command c = {
    .name = "find",
    .group = HELP_GROUP_FILES,
    .usage = "find [PATH...] [-name PATTERN] [-type f|d|l] [-maxdepth N] [-mindepth N]\n"
             "     [-newer FILE]",
    .about = "Lists the files and folders below each PATH (the working folder when none)\n"
             "that pass every test given. Links are listed, never followed; another volume\n"
             "mounted below a PATH is not entered (give it as a PATH); at most 64 levels.\n"
             "  -name PATTERN   the name matches: * any characters, ? one, [abc] [a-z]\n"
             "                  [!abc] one of a set (quote it: -name '*.txt')\n"
             "  -type f|d|l     a file, a folder or a link (a list: -type f,d)\n"
             "  -maxdepth N     no deeper than N levels below a PATH (0: the PATH only)\n"
             "  -mindepth N     at least N levels below (1: not the PATH itself)\n"
             "  -newer FILE     changed more recently than FILE",
    .options = 0,
};

static struct find_rules rules;
static int64_t newer_than;              /* -newer's time, seconds          */
static unsigned problems;               /* folders or paths not read       */
static char shown[SHOWN_MAX];

static unsigned type_bit(uint32_t type)
{
    return type == FILE_TYPE_FILE ? FIND_TYPE_FILE : type == FILE_TYPE_DIR ? FIND_TYPE_DIR
         : type == FILE_TYPE_LINK ? FIND_TYPE_LINK : 0;
}

/* Print the path now in `shown` if the thing at `depth` passes every test. */
static void consider(const char *name, uint32_t type, int64_t modified, int depth)
{
    if (depth < rules.min_depth)
        return;
    unsigned bit = type_bit(type);
    if (bit != 0 ? !(rules.types & bit) : !rules.other_types)
        return;
    if (rules.newer != NULL && !(modified > newer_than))
        return;
    for (unsigned i = 0; i < rules.name_count; i++)
        if (!find_name_matches(rules.names[i], name))
            return;
    command_print(&c, "%s\n", shown);
}

static void problem(const char *action, int err)
{
    problems++;
    command_fail(&c, action, shown, err);
}

/* Everything inside the open folder `dir`, which is at `depth`; its path
 * is shown[0..length). */
static void walk(int dir, size_t length, int depth)
{
    struct file_entry entry;
    int r;
    while ((r = dir_read(dir, &entry)) > 0) {
        entry.name[FILE_NAME_MAX - 1] = '\0';
        if (entry.name[0] == '\0' || strcmp(entry.name, ".") == 0 ||
            strcmp(entry.name, "..") == 0)
            continue;
        size_t name_length = strlen(entry.name);
        bool slash = length > 0 && shown[length - 1] == '/';
        if (length + !slash + name_length + 1 > sizeof shown) {
            problems++;
            command_error(&c, -ENAMETOOLONG, "%s/%s: the path is too long to show; left out",
                          shown, entry.name);
            continue;
        }
        size_t at = length;
        if (!slash)
            shown[at++] = '/';
        memcpy(shown + at, entry.name, name_length + 1);
        int here = depth + 1;
        consider(entry.name, entry.type, entry.modified, here);
        if (entry.type == FILE_TYPE_DIR &&
            (rules.max_depth < 0 || here < rules.max_depth)) {
            if (here >= FIND_DEPTH_MAX) {
                problems++;
                command_error(&c, -ELOOP, "%s is more than %d folders deep below its PATH; "
                              "not entered (give it as a PATH)", shown, FIND_DEPTH_MAX);
            } else {
                int sub = file_open_beneath(dir, entry.name,
                                            FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
                if (sub >= 0) {
                    walk(sub, at + name_length, here);
                    handle_close(sub);
                } else if (sub != -EXDEV) {
                    /* -EXDEV: another volume is mounted there (-xdev). */
                    problem("read the folder", sub);
                }
            }
        }
        shown[length] = '\0';
    }
    if (r < 0) {
        shown[length] = '\0';
        problem("read all of the folder", r);
    }
}

/* One PATH as typed. */
static void search(const char *typed)
{
    char path[FILE_PATH_MAX];
    if (command_path(&c, typed, path) < 0) {
        problems++;
        return;
    }
    if (strlen(typed) >= sizeof shown) {
        problems++;
        command_error(&c, -ENAMETOOLONG, "a PATH is at most %d bytes", SHOWN_MAX - 1);
        return;
    }
    strlcpy(shown, typed, sizeof shown);
    struct file_info info;
    int err = file_lstat(path, &info);          /* a link is listed, not followed */
    if (err < 0) {
        problem("search", err);
        return;
    }
    /* The PATH's own name, for -name: its last part as typed ("." stays
     * "."; trailing slashes don't count; "/" is "/"). */
    char name[FILE_NAME_MAX];
    size_t end = strlen(typed);
    while (end > 1 && typed[end - 1] == '/')
        end--;
    size_t start = end;
    while (start > 0 && typed[start - 1] != '/')
        start--;
    if (start == end)                           /* "/" (or "//") */
        strlcpy(name, "/", sizeof name);
    else
        snprintf(name, sizeof name, "%.*s", (int)(end - start), typed + start);
    consider(name, info.type, info.modified, 0);
    if (info.type != FILE_TYPE_DIR || rules.max_depth == 0)
        return;
    int dir = file_open(path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
    if (dir < 0) {
        problem("read the folder", dir);
        return;
    }
    walk(dir, strlen(shown), 0);
    handle_close(dir);
}

/* ---------------------------------------------------------- selftest -- */

static int failures;

static bool make_file(const char *path)
{
    return file_save_atomic(path, "x", 1) == 0;
}

/* find run as a person would, its output (and errors) in `out`. */
static int run(const char *const *argv, size_t argc, char *out, size_t size)
{
    return command_run_capture(argv, argc, out, size);
}

static int selftest(void)
{
    static char out[8192];
    char dir[FILE_PATH_MAX], p[FILE_PATH_MAX];
    COMMAND_CHECK(failures, command_scratch("find", dir) == 0, "make the test folder");
    /* dir/a.txt  dir/b.log  dir/sub/c.txt  dir/sub/deep/d.TXT
     * dir/link -> sub (a link to a folder: listed, never entered)
     * dir/esc<ESC>[2J.txt (a name with a terminal code) */
    snprintf(p, sizeof p, "%s/a.txt", dir);
    COMMAND_CHECK(failures, make_file(p), "a.txt");
    snprintf(p, sizeof p, "%s/b.log", dir);
    COMMAND_CHECK(failures, make_file(p), "b.log");
    snprintf(p, sizeof p, "%s/sub", dir);
    COMMAND_CHECK(failures, dir_create(p) == 0, "sub");
    snprintf(p, sizeof p, "%s/sub/c.txt", dir);
    COMMAND_CHECK(failures, make_file(p), "sub/c.txt");
    snprintf(p, sizeof p, "%s/sub/deep", dir);
    COMMAND_CHECK(failures, dir_create(p) == 0, "sub/deep");
    snprintf(p, sizeof p, "%s/sub/deep/d.TXT", dir);
    COMMAND_CHECK(failures, make_file(p), "sub/deep/d.TXT");
    snprintf(p, sizeof p, "%s/link", dir);
    COMMAND_CHECK(failures, file_symlink("sub", p) == 0, "link -> sub");
    snprintf(p, sizeof p, "%s/esc\x1b[2J.txt", dir);
    COMMAND_CHECK(failures, make_file(p), "a name with a terminal code");

    char expect[FILE_PATH_MAX * 2];
    const char *txt[] = { "find", dir, "-name", "*.txt" };
    COMMAND_CHECK(failures, run(txt, 4, out, sizeof out) == 0, "-name: exit 0");
    snprintf(expect, sizeof expect, "%s/a.txt\n", dir);
    COMMAND_CHECK(failures, command_contains(out, expect), "-name: a.txt");
    snprintf(expect, sizeof expect, "%s/sub/c.txt\n", dir);
    COMMAND_CHECK(failures, command_contains(out, expect), "-name: sub/c.txt");
    COMMAND_CHECK(failures, !command_contains(out, "d.TXT") && !command_contains(out, "b.log"),
                  "-name: case matters, other names left out");
    COMMAND_CHECK(failures, !command_contains(out, "/link/"), "the link is never entered");
    COMMAND_CHECK(failures, strchr(out, 0x1b) == NULL &&
                            command_contains(out, "esc\\x1b[2J.txt"),
                  "a name's terminal code printed as text");

    const char *links[] = { "find", dir, "-type", "l" };
    snprintf(expect, sizeof expect, "%s/link\n", dir);
    COMMAND_CHECK(failures, run(links, 4, out, sizeof out) == 0 && strcmp(out, expect) == 0,
                  "-type l: the link only");
    const char *folders[] = { "find", dir, "-type", "d", "-mindepth", "1" };
    COMMAND_CHECK(failures, run(folders, 6, out, sizeof out) == 0 &&
                            command_contains(out, "/sub\n") &&
                            command_contains(out, "/sub/deep\n") &&
                            !command_contains(out, "a.txt"),
                  "-type d -mindepth 1: the folders below");
    const char *shallow[] = { "find", dir, "-maxdepth", "1", "-type", "f" };
    COMMAND_CHECK(failures, run(shallow, 6, out, sizeof out) == 0 &&
                            command_contains(out, "/a.txt\n") &&
                            !command_contains(out, "c.txt"), "-maxdepth 1");
    const char *only[] = { "find", dir, "-maxdepth", "0" };
    snprintf(expect, sizeof expect, "%s\n", dir);
    COMMAND_CHECK(failures, run(only, 4, out, sizeof out) == 0 && strcmp(out, expect) == 0,
                  "-maxdepth 0: the PATH itself");
    const char *set[] = { "find", dir, "-name", "[cd].[tT]??" };
    COMMAND_CHECK(failures, run(set, 4, out, sizeof out) == 0 &&
                            command_contains(out, "/sub/c.txt\n") &&
                            command_contains(out, "/sub/deep/d.TXT\n") &&
                            !command_contains(out, "a.txt"), "-name with a set and ?");
    snprintf(p, sizeof p, "%s/sub/c.txt", dir);
    const char *newer[] = { "find", dir, "-newer", p };
    COMMAND_CHECK(failures, run(newer, 4, out, sizeof out) == 0, "-newer: exit 0");
    const char *newer_missing[] = { "find", dir, "-newer", "/find-no-such-file" };
    COMMAND_CHECK(failures, run(newer_missing, 4, out, sizeof out) == 1 &&
                            command_contains(out, "find-no-such-file"),
                  "-newer: a missing FILE said, exit 1");
    /* A missing PATH is said and counted; the next PATH is still searched. */
    const char *two[] = { "find", "/find-no-such-path", dir, "-name", "b.log" };
    snprintf(expect, sizeof expect, "%s/b.log\n", dir);
    COMMAND_CHECK(failures, run(two, 5, out, sizeof out) == 1 &&
                            command_contains(out, "find-no-such-path") &&
                            command_contains(out, expect), "a missing PATH: exit 1, walk goes on");
    /* A PATH that is a link is listed, not followed. */
    snprintf(p, sizeof p, "%s/link", dir);
    const char *at_link[] = { "find", p };
    snprintf(expect, sizeof expect, "%s\n", p);
    COMMAND_CHECK(failures, run(at_link, 2, out, sizeof out) == 0 && strcmp(out, expect) == 0,
                  "a PATH that is a link is not followed");
    /* Wrong command lines: the usage, exit 2. */
    const char *bad_type[] = { "find", ".", "-type", "x" };
    COMMAND_CHECK(failures, run(bad_type, 4, out, sizeof out) == 2 &&
                            command_contains(out, "-type takes f"), "-type x refused");
    const char *bad_depth[] = { "find", "-maxdepth", "-1" };
    COMMAND_CHECK(failures, run(bad_depth, 3, out, sizeof out) == 2, "-maxdepth -1 refused");
    const char *late_path[] = { "find", "-name", "x", "here" };
    COMMAND_CHECK(failures, run(late_path, 4, out, sizeof out) == 2 &&
                            command_contains(out, "the paths come first"),
                  "a path after the tests refused");
    const char *no_value[] = { "find", "-name" };
    COMMAND_CHECK(failures, run(no_value, 2, out, sizeof out) == 2, "-name without a value");
    command_scratch_remove(dir);
    printf("find selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    char why[160];
    if (find_parse(argc, argv, &rules, why, sizeof why) < 0)
        return command_usage(&c, "%s", why);
    if (rules.newer != NULL) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        if (command_path(&c, rules.newer, path) < 0)
            return command_end(&c);
        int err = file_stat(path, &info);       /* FILE followed, as POSIX says */
        if (err < 0) {
            command_fail(&c, "read the time of", path, err);
            return command_end(&c);
        }
        newer_than = info.modified;
    }
    for (unsigned i = 0; i < rules.path_count; i++)
        search(rules.paths[i]);
    if (problems > 0)
        command_error(&c, 0, "%u problem%s above; everything else was searched", problems,
                      problems == 1 ? "" : "s");
    return command_end(&c);
}
