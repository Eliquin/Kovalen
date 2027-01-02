/*
 * install.c - installing apps: `install`, `uninstall`, `apps`, `pack`
 * (PLAN.md "After Stage F", items 2-6; the kernel's half is
 * src/security/apps.h).
 *
 *   kondensar install FILE.kapp [--yes]       (the shell: install FILE.kapp)
 *   kondensar install --path-file LIST [--expect NAME] [--sha256 HEX]
 *                    [--progress] [--yes]     the same, for a window (below)
 *   kondensar uninstall NAME [--delete-data] [--yes]   (uninstall NAME)
 *   kondensar apps                            the installed apps  (apps)
 *   kondensar apps check NAME                 every file of NAME that is not
 *                                             as installed  (apps check NAME)
 *   kondensar pack FOLDER [FILE.kapp]         an app's folder -> NAME.kapp
 *
 * They live in Kondensar's program because a .kapp is an archive and
 * Kondensar's library is what reads it safely - and because the boot
 * entry has no room for another program file (PLAN.md K216).
 *
 * NAME.kapp
 * A zip: the app's folder packed, its files at the top (app.conf, the
 * program, its pictures...). Zip and not tar because zip has a central
 * directory: every entry's name, type and size is known before a byte is
 * unpacked, so the whole package is judged first (names, links, sizes,
 * the zip bomb limits, app.conf) and every entry's CRC-32 is checked
 * (kz_test) before anything is written; a tar would have to be read
 * through twice for that, and a tar.gz unpacked twice. Made by `kondensar
 * pack FOLDER`, or by any zip tool: `cd FOLDER && zip -r ../NAME.kapp .`.
 *
 * WHAT A PACKAGE MAY HOLD is checked before anything is unpacked
 * (apppackage.h: kapp_check, shared with the install window), and no
 * entry may unpack to more than 1000 times its packed size (past 1 MiB).
 * Then: every CRC checked, the name, version and size shown, the person
 * asked (--yes: no question, for scripts and tests), and as root:
 * SECURITY_APP_BEGIN (a hidden folder in /InstalledApps), the unpacking
 * into it (Kondensar's extraction, names refused rather than renamed),
 * SECURITY_APP_COMMIT (the kernel hashes every file into the list and
 * renames the folder into place in one step).
 *
 * FOR A WINDOW (debt K228: Settings' install window, `settings
 * --install-app`, runs this in a hidden shell, as `sudo` asks root's
 * password there)
 *   --path-file LIST  the package's path is the whole of the file LIST
 *                     (its bytes, no newline added or taken): a path
 *                     never goes through a shell line, so any name works
 *                     - quotes, control characters. LIST must be a plain
 *                     file that only its owner can write.
 *   --expect NAME     refuse a package that is not the app NAME (the
 *                     window showed NAME; the file may have changed since)
 *   --sha256 HEX      refuse a package whose bytes are not the ones the
 *                     window (or the root dialog) read and showed: their
 *                     SHA-256, 64 lowercase hex digits (K487)
 *
 * THE PACKAGE IS READ ONCE (K487): whole, into memory (apppackage.h,
 * kapp_image_load), and everything - the SHA-256, the checks, what is
 * shown, the CRCs, the unpacking - is done on those bytes. A program
 * that can write the file can't swap it between the check and the
 * unpacking any more.
 *   --progress        lines "Progress: checking|unpacking N%" and
 *                     "Progress: installing" while it works
 *
 * EXIT CODES: 0 done; 1 not done (the answer was no, or cancelled);
 * 2 a wrong command line; 3 not root; 4 no persistent partition; 5 the
 * package is refused; 6 it failed while installing (nothing changed);
 * 7 no such app; 8 `apps check`: the app has changed; 9 uninstalled, but
 * --delete-data left some data (each place said, with why).
 */
#include "kovalen.h"
#include "kondensar.h"
#include "appconf.h"
#include "security.h"
#include "apppackage.h"
#include "kapp.h"
#include "fileops/fileops.h"
#include "lib/safe_name.h"

enum {
    EXIT_DONE = 0, EXIT_NOT_DONE = 1, EXIT_BAD_USAGE = 2, EXIT_NOT_ROOT = 3,
    EXIT_NO_PARTITION = 4, EXIT_REFUSED = 5, EXIT_FAILED = 6, EXIT_NO_APP = 7,
    EXIT_CHANGED = 8, EXIT_PARTLY = 9,
};

static const char *const no_partition_text =
    "Installing apps needs your files kept on this stick, and they are not:\n"
    "apps go next to them, on the stick's own encrypted partition - never into\n"
    "memory, where they would be gone at the next start. Set it up first:\n"
    "Settings > Storage > \"Keep your files on this stick\" (or, as root in the\n"
    "Terminal: homes stick setup), then log in again.\n";

static volatile int interrupted;

static void on_interrupt(int signal, struct signal_info *info, struct signal_context *context)
{
    (void)signal; (void)info; (void)context;
    interrupted = 1;
}

/* --progress: what is being done ("checking", "unpacking"), and the last
 * percent said (a line only when it moved by 5 or more). */
static const char *progress_stage;
static int progress_said = -1;

static void progress_line(const char *stage, int percent)
{
    if (progress_stage == NULL)
        return;
    if (percent < 0)
        printf("Progress: %s\n", stage);
    else
        printf("Progress: %s %d%%\n", stage, percent);
    progress_said = percent;
}

static bool on_progress(const struct kz_progress *p, void *user)
{
    (void)user;
    if (progress_stage != NULL) {
        int percent = 0;
        if (p->total_bytes > 0)
            percent = (int)(p->done_bytes >= p->total_bytes ? 100
                            : p->done_bytes * 100 / p->total_bytes);
        else if (p->total_entries > 0)
            percent = (int)(p->done_entries >= p->total_entries ? 100
                            : p->done_entries * 100 / p->total_entries);
        if (percent >= progress_said + 5 || (percent == 100 && progress_said != 100))
            progress_line(progress_stage, percent);
    }
    return !interrupted;
}

static void on_report(enum kz_severity severity, const char *name, int status,
                      const char *message, void *user)
{
    (void)status; (void)user;
    printf("%s: %s%s%s\n", severity == KZ_NOTE ? "note" : "refused", name ? name : "",
           name ? ": " : "", message);
}

static bool am_root(void)
{
    struct account_entry me;
    return identity(&me) == 0 && me.uid == 0;
}

static void package_size(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024)
        snprintf(out, size, "%lu bytes", (unsigned long)bytes);
    else if (bytes < (1u << 20))
        snprintf(out, size, "%lu KiB", (unsigned long)((bytes + 1023) / 1024));
    else
        snprintf(out, size, "%lu.%lu MiB", (unsigned long)(bytes >> 20),
                 (unsigned long)((bytes & 0xFFFFF) * 10 >> 20));
}

static bool ask(const char *question)
{
    printf("%s [y/N] ", question);
    char line[16] = "";
    long n = readline(line, sizeof line);
    if (n < 0 || interrupted) {
        printf("\n");
        return false;
    }
    return line[0] == 'y' || line[0] == 'Y';
}

/* `path` as it may be printed: a control character (a path can hold any
 * byte but '/' and NUL) becomes '?', so it can't move the cursor or
 * colour the terminal. */
static const char *shown(const char *path)
{
    /* Two buffers, used in turn: one printf may show two names. */
    static char buffers[2][FILE_PATH_MAX];
    static int turn;
    char *out = buffers[turn];
    turn ^= 1;
    size_t i = 0;
    for (; path[i] != '\0' && i + 1 < FILE_PATH_MAX; i++)
        out[i] = (unsigned char)path[i] < 0x20 || path[i] == 0x7f ? '?' : path[i];
    out[i] = '\0';
    return out;
}

/* --path-file LIST: the package's path is LIST's bytes, all of them. 0,
 * or a message (exit EXIT_BAD_USAGE). */
static int read_path_file(const char *list, char *out)
{
    struct file_info info;
    int err = file_lstat(list, &info);
    if (err < 0) {
        printf("install: the path file %s: %s\n", shown(list), error_name(err));
        return err;
    }
    /* Whoever may write it decides what root installs: only its owner. */
    if (info.type != FILE_TYPE_FILE || (info.mode & 022) != 0) {
        printf("install: the path file %s must be a plain file only its owner can write\n",
               shown(list));
        return -EPERM;
    }
    int h = file_open(list, FILE_READ | FILE_NOFOLLOW);
    if (h < 0) {
        printf("install: the path file %s: %s\n", shown(list), error_name(h));
        return h;
    }
    long n = file_read(h, out, FILE_PATH_MAX);
    handle_close(h);
    if (n <= 0 || n >= FILE_PATH_MAX || memchr(out, '\0', (size_t)n) != NULL) {
        printf("install: the path file %s holds no path (1-%d bytes, no NUL)\n", shown(list),
               FILE_PATH_MAX - 1);
        return -EINVAL;
    }
    out[n] = '\0';
    return 0;
}

static int cmd_install(int argc, char **argv)
{
    static const char usage[] =
        "Usage: install FILE.kapp [--yes]   (an app packed as one file)\n"
        "       install --path-file LIST [--expect NAME] [--sha256 HEX] [--progress] [--yes]\n";
    const char *file = NULL, *list = NULL, *expect = NULL, *sha = NULL;
    bool yes = false, progress = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--yes") == 0 || strcmp(argv[i], "-y") == 0) {
            yes = true;
        } else if (strcmp(argv[i], "--progress") == 0) {
            progress = true;
        } else if (strcmp(argv[i], "--path-file") == 0 && i + 1 < argc && list == NULL) {
            list = argv[++i];
        } else if (strcmp(argv[i], "--expect") == 0 && i + 1 < argc && expect == NULL) {
            expect = argv[++i];
        } else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc && sha == NULL) {
            sha = argv[++i];
        } else if (argv[i][0] == '-' || file != NULL) {
            printf("%s", usage);
            return EXIT_BAD_USAGE;
        } else {
            file = argv[i];
        }
    }
    uint8_t want[32];
    if ((file == NULL) == (list == NULL) || (sha != NULL && !kapp_sha256_parse(sha, want))) {
        printf("%s", usage);
        return EXIT_BAD_USAGE;
    }
    static char from_list[FILE_PATH_MAX];
    if (list != NULL) {
        if (read_path_file(list, from_list) < 0)
            return EXIT_BAD_USAGE;
        file = from_list;
    }
    if (!am_root()) {
        printf("install: only root installs apps (try: sudo install %s)\n", shown(file));
        return EXIT_NOT_ROOT;
    }
    struct security_app none;
    if (security_apps(&none, 0) == -ENODEV) {
        printf("install: %s", no_partition_text);
        return EXIT_NO_PARTITION;
    }
    if (progress)
        progress_stage = "checking";

    kz_archive *archive;
    struct appconf conf;
    uint64_t bytes = 0;
    size_t files = 0;
    char why[KZ_MESSAGE_MAX];
    bool not_found;
    static struct kapp_image image;     /* freed at every end below */
    if (kapp_image_load(file, &image, why, sizeof why, &not_found) < 0) {
        if (not_found)
            printf("install: %s: %s\n", shown(file), why);
        else
            printf("install: %s is refused: %s\n", shown(file), why);
        return not_found ? EXIT_FAILED : EXIT_REFUSED;
    }
    if (sha != NULL && memcmp(image.sha256, want, sizeof want) != 0) {
        printf("install: %s is refused: it is not the package that was shown (it changed "
               "since)\n", shown(file));
        kapp_image_free(&image);
        return EXIT_REFUSED;
    }
    if (kapp_image_open(&image, file, &archive, &conf, &bytes, &files, why, sizeof why) < 0) {
        printf("install: %s is refused: %s\n", shown(file), why);
        kapp_image_free(&image);
        return EXIT_REFUSED;
    }
    if (expect != NULL && strcmp(conf.name, expect) != 0) {
        printf("install: %s is refused: it is the app %s now, not %s\n", shown(file), conf.name,
               shown(expect));
        kz_close(archive);
        kapp_image_free(&image);
        return EXIT_REFUSED;
    }
    struct kz_limits l;
    kapp_limits(&l);
    struct kz_callbacks callbacks = { .progress = on_progress, .report = on_report };
    struct kz_result r;
    progress_line("checking", 0);
    if (kz_test(archive, NULL, 0, &l, &callbacks, &r) != KZ_OK) {
        printf("install: %s is refused: %s\n", shown(file), r.message);
        kz_close(archive);
        kapp_image_free(&image);
        return EXIT_REFUSED;
    }
    if (progress_said != 100)
        progress_line("checking", 100);

    char size[32], old[APPCONF_VERSION_MAX + 1];
    package_size(bytes, size, sizeof size);
    kapp_installed_version(conf.name, old, sizeof old);
    printf("App:     %s (%s)\nVersion: %s%s%s%s\nSize:    %s in %lu file%s\n", conf.title,
           conf.name, conf.version, old[0] ? " - replaces version " : "", old,
           old[0] ? " (an update: people's data stays)" : "", size, (unsigned long)files,
           files == 1 ? "" : "s");
    if (conf.description[0])
        printf("         %s\n", conf.description);
    /* What the kernel will hold it to (net/netaccess.h, G7). */
    printf("Network: %s\n", conf.network == APPCONF_NETWORK_YES ? "uses the network"
                           : conf.network == APPCONF_NETWORK_NO ? "never (refused by the system)"
                           : "not declared (allowed for now)");
    if (!yes && !ask(old[0] ? "Update it?" : "Install it?")) {
        printf("Not installed.\n");
        kz_close(archive);
        kapp_image_free(&image);
        return EXIT_NOT_DONE;
    }

    char staging[FILE_PATH_MAX];
    int err = security_app_begin(conf.name, staging);
    if (err < 0) {
        if (err == -ENODEV)
            printf("install: %s", no_partition_text);
        else if (err == -EEXIST)
            printf("install: %s is the name of a system program or a shell command; an app "
                   "can't have it\n", conf.name);
        else
            printf("install: can't start: %s\n", error_name(err));
        kz_close(archive);
        kapp_image_free(&image);
        return err == -ENODEV ? EXIT_NO_PARTITION : err == -EEXIST ? EXIT_REFUSED : EXIT_FAILED;
    }
    struct kz_extract_options o;
    kz_extract_options_default(&o);
    o.existing = KZ_EXISTING_OVERWRITE;
    o.names = KZ_NAME_REFUSE;
    o.skip_problems = false;
    o.keep_folders = true;
    o.limits = l;
    o.callbacks = callbacks;
    if (progress)
        progress_stage = "unpacking";
    progress_line("unpacking", 0);
    int status = kz_extract(archive, staging, NULL, 0, &o, &r);
    kz_close(archive);
    kapp_image_free(&image);
    if (status != KZ_OK || interrupted) {
        security_app_abort(staging);
        printf("install: %s - nothing was installed\n",
               interrupted ? "cancelled" : r.message);
        return interrupted ? EXIT_NOT_DONE : EXIT_FAILED;
    }
    if (progress_said != 100)
        progress_line("unpacking", 100);
    progress_line("installing", -1);
    err = security_app_commit(conf.name, staging, conf.program);
    if (err < 0) {
        printf("install: %s was not installed: %s%s\n", conf.name, error_name(err),
               err == -EINVAL ? " (the kernel refused what was unpacked)" : "");
        return EXIT_FAILED;
    }
    printf("%s %s %s. Start it from the menu, or: run %s\n", conf.title, conf.version,
           old[0] ? "updated" : "installed", conf.name);
    return EXIT_DONE;
}

/* ------------------------------------------------------------- uninstall -- */

/*
 * --delete-data: every home's AppData/NAME. Root deletes in trees that
 * each account owns and can change while this runs, so nothing is done by
 * a full path (audit 18 H2, K1871): /home is opened once FILE_NO_LINKS,
 * and everything below it is looked up BENEATH that handle, where a link
 * on any part is refused (-ELOOP) - "AppData" or a folder inside the tree
 * swapped for a link to another account's files, or to /config, leads
 * nowhere. The tree walk is fileops' tree_remove_beneath (the same as rm
 * and Files' delete): a link inside the tree is deleted itself, never
 * followed, and a mount point is never entered. What couldn't be deleted
 * is said, path and reason, and counted: the summary never says "deleted"
 * for data that is still there.
 */
struct data_delete {
    const char *shown;              /* the folder being deleted            */
    unsigned    failures;
};

static void data_failure(void *arg, const char *verb, const char *path, int err)
{
    struct data_delete *d = arg;
    d->failures++;
    char safe[FILE_PATH_MAX * 2];
    safe_name(path, safe, sizeof safe);
    printf("  couldn't %s %s: %s\n", verb, safe,
           err == -ELOOP ? "a link is in the way (never followed)" : error_name(err));
}

/* 1 deleted, 0 nothing there, -1 not (or not all) deleted (said). */
static int delete_one_home(int homes, const char *home, const char *name)
{
    char rel[FILE_PATH_MAX], shown[FILE_PATH_MAX];
    if ((size_t)snprintf(rel, sizeof rel, "%s/AppData/%s", home, name) >= sizeof rel ||
        (size_t)snprintf(shown, sizeof shown, "/home/%s", rel) >= sizeof shown) {
        printf("Skipped a home: its name is too long\n");
        return -1;
    }
    char safe[FILE_PATH_MAX * 2];
    safe_name(shown, safe, sizeof safe);
    struct file_info info;
    int err = file_stat_beneath(homes, rel, false, &info);
    if (err == -ENOENT || err == -ENOTDIR)
        return 0;                           /* no data of it in this home */
    if (err < 0) {
        printf("Skipped %s: %s\n", safe,
               err == -ELOOP ? "a link is on the way there (never followed)"
               : err == -EXDEV ? "another volume is mounted on the way"
               : error_name(err));
        return -1;
    }
    if (info.type != FILE_TYPE_DIR) {
        /* A file or a link by that name: it goes, a link's target never. */
        err = file_delete_beneath(homes, rel);
        if (err < 0) {
            printf("Couldn't delete %s: %s\n", safe, error_name(err));
            return -1;
        }
        printf("Deleted %s\n", safe);
        return 1;
    }
    struct data_delete d = { shown, 0 };
    struct tree_remove t = { .failure = data_failure, .arg = &d };
    err = tree_remove_beneath(homes, rel, shown, &t);
    if (err < 0 || d.failures > 0) {
        printf("Not all of %s was deleted (%llu files and %llu folders were)\n", safe,
               (unsigned long long)t.files, (unsigned long long)t.folders);
        return -1;
    }
    printf("Deleted %s (%llu files, %llu folders)\n", safe, (unsigned long long)t.files,
           (unsigned long long)t.folders);
    return 1;
}

/* Every home's AppData/NAME (root sees them all). 0 when everything there
 * was is gone, else how many homes kept some of it. */
static int delete_data(const char *name)
{
    int homes = file_open("/home", FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW | FILE_NO_LINKS);
    if (homes < 0) {
        printf("No data was deleted: /home couldn't be read (%s)\n", error_name(homes));
        return 1;
    }
    /* The homes' names first, then the deleting: no listing of /home
     * is held open while trees change under it. */
    char *names = NULL;
    size_t used = 0, capacity = 0;
    int r;
    struct file_entry entry;
    while ((r = dir_read(homes, &entry)) == 1) {
        entry.name[FILE_NAME_MAX - 1] = '\0';
        size_t length = strlen(entry.name) + 1;
        if (entry.type != FILE_TYPE_DIR || length == 1 || strchr(entry.name, '/') != NULL)
            continue;
        if (used + length > capacity) {
            size_t bigger = capacity ? capacity * 2 : 1024;
            while (bigger < used + length)
                bigger *= 2;
            char *grown = realloc(names, bigger);
            if (grown == NULL) {
                r = -ENOMEM;
                break;
            }
            names = grown;
            capacity = bigger;
        }
        memcpy(names + used, entry.name, length);
        used += length;
    }
    int kept = 0, gone = 0;
    if (r < 0) {
        printf("Not every home could be listed (%s): data in the rest is kept\n",
               error_name(r));
        kept++;
    }
    for (size_t at = 0; at < used; at += strlen(names + at) + 1) {
        int result = delete_one_home(homes, names + at, name);
        gone += result > 0;
        kept += result < 0;
    }
    free(names);
    handle_close(homes);
    if (kept > 0)
        printf("%d home%s still hold%s data of %s (said above); %d had it deleted.\n", kept,
               kept == 1 ? "" : "s", kept == 1 ? "s" : "", name, gone);
    else
        printf("%s's data: deleted from %d home%s.\n", name, gone, gone == 1 ? "" : "s");
    return kept;
}

static int cmd_uninstall(int argc, char **argv)
{
    const char *name = NULL;
    bool yes = false, data = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--yes") == 0 || strcmp(argv[i], "-y") == 0)
            yes = true;
        else if (strcmp(argv[i], "--delete-data") == 0)
            data = true;
        else if (argv[i][0] == '-' || name != NULL)
            name = NULL, argc = 0;
        else
            name = argv[i];
    }
    if (name == NULL) {
        printf("Usage: uninstall NAME [--delete-data] [--yes]   ('apps' lists them)\n");
        return EXIT_BAD_USAGE;
    }
    if (!am_root()) {
        printf("uninstall: only root removes apps (try: sudo uninstall %s)\n", name);
        return EXIT_NOT_ROOT;
    }
    char version[APPCONF_VERSION_MAX + 1];
    kapp_installed_version(name, version, sizeof version);
    printf("Uninstall %s%s%s. %s\n", name, version[0] ? " " : "", version,
           data ? "Everyone's data of it (~/AppData/" : "People's data (~/AppData/");
    printf("%s) %s.\n", name, data ? "is deleted too, where it can be (what can't is said)"
                                    : "is kept (--delete-data deletes it)");
    if (!yes && !ask("Uninstall it?")) {
        printf("Not uninstalled.\n");
        return EXIT_NOT_DONE;
    }
    int err = security_app_remove(name);
    if (err < 0) {
        printf("uninstall: %s\n", err == -ENOENT ? "no app of that name is installed"
                                 : err == -ENODEV ? "no apps here (files not kept on the stick)"
                                 : error_name(err));
        return err == -ENOENT || err == -ENODEV ? EXIT_NO_APP : EXIT_FAILED;
    }
    printf("%s uninstalled.\n", name);
    if (data && delete_data(name) > 0)
        return EXIT_PARTLY;
    return EXIT_DONE;
}

/* ------------------------------------------------------------ apps, pack -- */

/* `apps check NAME` (debt K226): every file of the app that is not as
 * installed - the kernel compares (security/apps.c, THE RECORD), this
 * says it in words. Exit 0 as installed, 8 changed, 7 no such app. */
static int cmd_apps_check(const char *name)
{
    static char text[SECURITY_APP_CHECK_MAX];
    long n = security_app_check(name, text, sizeof text);
    if (n == -ENOENT || n == -EINVAL) {
        printf("apps check: no app called '%s' is installed ('apps' lists them)\n", name);
        return EXIT_NO_APP;
    }
    if (n == -ENODEV) {
        printf("apps check: no apps here: your files are not kept on this stick\n");
        return EXIT_NO_APP;
    }
    if (n == -EFBIG) {
        printf("apps check: %s's folder holds more files or bytes than an app may: it is\n"
               "not as installed. Install it again, as root: install FILE.kapp\n", name);
        return EXIT_CHANGED;
    }
    if (n == -EAGAIN) {
        /* Each account may have apps checked a few times, then one every
         * 2 s (the kernel's budget: security/check_budget.c). */
        printf("apps check: checked too often just now; try again in a few seconds\n");
        return EXIT_FAILED;
    }
    if (n < 0) {
        printf("apps check: %s\n", error_name((int)n));
        return EXIT_FAILED;
    }
    if (n == 0) {
        printf("%s is exactly as it was installed: every file checked.\n", name);
        return EXIT_DONE;
    }
    printf("%s has changed since it was installed (%ld difference%s):\n", name, n,
           n == 1 ? "" : "s");
    /* The kernel's kinds (abi/security.h, SECURITY_APP_CHECK) in words. */
    static const struct { const char *kind, *words; } kinds[] = {
        { "changed",    "changed:" },
        { "missing",    "missing:" },
        { "added",      "added:  " },
        { "link",       "a link or special file (only files and folders may be there):" },
        { "owner",      "not root's and read-only:" },
        { "hardlink",   "a file with a second name (hard link):" },
        { "deep",       "folders too deep below:" },
        { "badname",    "a name no app may have, in:" },
        { "unreadable", "can't be read:" },
        { "unknown",    "something in it changed, but which file can't be told: the record "
                        "of what was installed is missing or older than the install" },
    };
    long shown = 0;
    for (char *line = text; *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end == NULL)
            break;
        *end = '\0';
        char *tab = strchr(line, '\t');
        if (tab != NULL) {
            *tab = '\0';
            const char *words = line;
            for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++)
                if (strcmp(kinds[k].kind, line) == 0)
                    words = kinds[k].words;
            if (strcmp(line, "unknown") == 0)
                printf("  %s\n", words);
            else
                printf("  %s %s\n", words, strcmp(tab + 1, ".") == 0 ? "(the app's folder)"
                                                                  : tab + 1);
            shown++;
        }
        line = end + 1;
    }
    if (shown < n)
        printf("  ... and %ld more\n", n - shown);
    printf("It can't run like this. To fix it, install it again from its package, as root:\n"
           "  install FILE.kapp   (the same or a newer version; people's data in ~/AppData "
           "stays)\n");
    return EXIT_CHANGED;
}

static int cmd_apps(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[2], "check") == 0) {
        if (argc != 4) {
            printf("Usage: apps check NAME   (every file of the app that changed)\n");
            return EXIT_BAD_USAGE;
        }
        return cmd_apps_check(argv[3]);
    }
    if (argc != 2) {
        printf("Usage: apps [check NAME]\n");
        return EXIT_BAD_USAGE;
    }
    static struct security_app list[SECURITY_APPS_MAX];
    long n = security_apps(list, SECURITY_APPS_MAX);
    if (n == -ENODEV) {
        printf("No apps can be installed here: your files are not kept on this stick.\n");
        return EXIT_DONE;
    }
    if (n < 0) {
        printf("apps: %s\n", error_name((int)n));
        return EXIT_FAILED;
    }
    if (n == 0)
        printf("No apps installed. Install one with: install FILE.kapp\n");
    for (long i = 0; i < n && i < SECURITY_APPS_MAX; i++) {
        char conf_path[FILE_PATH_MAX], program[FILE_PATH_MAX];
        snprintf(conf_path, sizeof conf_path, "%s/app.conf", list[i].path);
        snprintf(program, sizeof program, "%s/%s", list[i].path, list[i].program);
        struct appconf conf;
        bool have = kapp_read_conf(conf_path, &conf, NULL, 0) == 0;
        int ok = security_check_exec(program);
        printf("%-20s %-10s %s%s\n", list[i].name, have ? conf.version : "?",
               have ? conf.title : "", ok == 0 ? "" : "  [changed: install it again]");
        if (ok != 0)
            printf("%-20s (what changed: apps check %s)\n", "", list[i].name);
    }
    return EXIT_DONE;
}

/* `path` as the real path it names (fileops' path_real), from the
 * working folder when it is relative. 0 or an error. */
static int real_path_of(const char *path, char *out)
{
    char absolute[FILE_PATH_MAX];
    if (path[0] == '/') {
        snprintf(absolute, sizeof absolute, "%s", path);
    } else {
        char cwd[FILE_PATH_MAX];
        if (getcwd(cwd, sizeof cwd) < 0)
            return -EINVAL;
        if ((size_t)snprintf(absolute, sizeof absolute, "%s/%s", strcmp(cwd, "/") ? cwd : "",
                             path) >= sizeof absolute)
            return -ENAMETOOLONG;
    }
    return path_real(absolute, out);
}

static int cmd_pack(int argc, char **argv)
{
    if (argc < 3 || argc > 4) {
        printf("Usage: kondensar pack FOLDER [FILE.kapp]   (FOLDER holds app.conf)\n");
        return EXIT_BAD_USAGE;
    }
    const char *folder = argv[2];
    char conf_path[FILE_PATH_MAX], why[160], out[FILE_PATH_MAX];
    snprintf(conf_path, sizeof conf_path, "%s/app.conf", folder);
    struct appconf conf;
    int err = kapp_read_conf(conf_path, &conf, why, sizeof why);
    if (err < 0) {
        printf("pack: %s\n", err == -EINVAL ? why : "no app.conf in that folder");
        return EXIT_REFUSED;
    }
    if (argc == 4)
        snprintf(out, sizeof out, "%s", argv[3]);
    else
        snprintf(out, sizeof out, "%s.kapp", conf.name);
    /* Everything at the top of FOLDER (audit 18 L5, K1877: only the
     * first 256 went, silently, and an earlier package in the folder was
     * packed into the new one): every entry up to what a package may
     * hold, refused with words above that, and never the package being
     * written - FOLDER/OUT itself, judged by the real paths. */
    char real_out[FILE_PATH_MAX];
    bool know_out = real_path_of(out, real_out) == 0;
    int dir = file_open(folder, FILE_READ | FILE_DIRECTORY);
    if (dir < 0) {
        printf("pack: %s: %s\n", folder, error_name(dir));
        return EXIT_FAILED;
    }
    char **sources = NULL;
    size_t count = 0, capacity = 0;
    struct file_entry entry;
    int r_read;
    err = 0;
    while ((r_read = dir_read(dir, &entry)) == 1) {
        entry.name[FILE_NAME_MAX - 1] = '\0';
        if (entry.name[0] == '\0')
            continue;
        char path[FILE_PATH_MAX], real[FILE_PATH_MAX];
        if ((size_t)snprintf(path, sizeof path, "%s/%s", folder, entry.name) >= sizeof path) {
            err = -ENAMETOOLONG;
            break;
        }
        if (know_out && real_path_of(path, real) == 0 && strcmp(real, real_out) == 0)
            continue;                       /* the package itself */
        if (count == KAPP_MAX_FILES) {
            err = -EFBIG;
            break;
        }
        if (count == capacity) {
            size_t bigger = capacity ? capacity * 2 : 64;
            char **grown = realloc(sources, bigger * sizeof *grown);
            if (grown == NULL) {
                err = -ENOMEM;
                break;
            }
            sources = grown;
            capacity = bigger;
        }
        size_t length = strlen(path) + 1;
        if ((sources[count] = malloc(length)) == NULL) {
            err = -ENOMEM;
            break;
        }
        memcpy(sources[count], path, length);
        count++;
    }
    handle_close(dir);
    if (err == 0 && r_read < 0)
        err = r_read;
    if (err < 0) {
        for (size_t i = 0; i < count; i++)
            free(sources[i]);
        free(sources);
        if (err == -EFBIG)
            printf("pack: %s holds more than %u things at its top; a package holds at most %u "
                   "files: nothing was packed\n", folder, KAPP_MAX_FILES, KAPP_MAX_FILES);
        else
            printf("pack: %s couldn't be read whole (%s): nothing was packed\n", folder,
                   error_name(err));
        return EXIT_FAILED;
    }
    struct kz_create_options o;
    kz_create_options_default(&o);
    o.format = KZ_FORMAT_ZIP;
    o.replace = true;
    struct kz_result r;
    int status = kz_create(out, (const char *const *)sources, count, &o, &r);
    for (size_t i = 0; i < count; i++)
        free(sources[i]);
    free(sources);
    if (status != KZ_OK && status != KZ_SKIPPED) {
        printf("pack: %s\n", r.message);
        return EXIT_FAILED;
    }
    printf("packed %s %s into %s\n", conf.name, conf.version, out);
    return EXIT_DONE;
}

int kapp_main(int argc, char **argv)
{
    signal_handle(SIGINT, on_interrupt, 0);
    const char *command = argv[1];
    if (strcmp(command, "install") == 0)
        return cmd_install(argc, argv);
    if (strcmp(command, "uninstall") == 0)
        return cmd_uninstall(argc, argv);
    if (strcmp(command, "apps") == 0)
        return cmd_apps(argc, argv);
    return cmd_pack(argc, argv);
}
