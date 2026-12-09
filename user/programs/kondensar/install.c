/*
 * install.c - installing apps: `install`, `uninstall`, `apps`, `pack`
 * (PLAN.md "After Stage F", items 2-6; the kernel's half is
 * src/security/apps.h).
 *
 *   kondensar install FILE.kapp [--yes]       (the shell: install FILE.kapp)
 *   kondensar uninstall NAME [--delete-data] [--yes]   (uninstall NAME)
 *   kondensar apps                            the installed apps  (apps)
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
 * WHAT A PACKAGE MAY HOLD (checked before anything is unpacked)
 *   - files and folders only: a link, a device, an encrypted entry, a
 *     compression method Kondensar lacks - refused;
 *   - names Kondensar's safety rules accept (nothing absolute, no "..",
 *     no drive letter, no '\'), no control characters, each name once,
 *     paths of at most 255 bytes, at most 8 folders deep;
 *   - at most KAPP_MAX_FILES entries and KAPP_MAX_BYTES of data, no entry
 *     unpacking to more than 1000 times its packed size (past 1 MiB);
 *   - app.conf at the top, valid (appconf.h), its program and icon files
 *     in the package.
 * Then: every CRC checked, the name, version and size shown, the person
 * asked (--yes: no question, for scripts and tests), and as root:
 * SECURITY_APP_BEGIN (a hidden folder in /InstalledApps), the unpacking
 * into it (Kondensar's extraction, names refused rather than renamed),
 * SECURITY_APP_COMMIT (the kernel hashes every file into the list and
 * renames the folder into place in one step).
 *
 * EXIT CODES: 0 done; 1 not done (the answer was no, or cancelled);
 * 2 a wrong command line; 3 not root; 4 no persistent partition; 5 the
 * package is refused; 6 it failed while installing (nothing changed);
 * 7 no such app.
 */
#include "kovalen.h"
#include "kondensar.h"
#include "appconf.h"
#include "security.h"
#include "kapp.h"

#define KAPP_MAX_FILES    4096
#define KAPP_MAX_BYTES    (256ull << 20)
#define KAPP_PATH_MAX     255
#define KAPP_DEPTH_MAX    8

enum {
    EXIT_DONE = 0, EXIT_NOT_DONE = 1, EXIT_BAD_USAGE = 2, EXIT_NOT_ROOT = 3,
    EXIT_NO_PARTITION = 4, EXIT_REFUSED = 5, EXIT_FAILED = 6, EXIT_NO_APP = 7,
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

static bool on_progress(const struct kz_progress *p, void *user)
{
    (void)p; (void)user;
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

static void format_size(uint64_t bytes, char *out, size_t size)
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

/* ------------------------------------------------------ checking a .kapp -- */

int kapp_check(kz_archive *archive, struct appconf *conf, uint64_t *bytes_out,
               size_t *files_out, char *why, size_t why_size)
{
    if (kz_archive_format(archive) != KZ_FORMAT_ZIP) {
        snprintf(why, why_size, "not a .kapp: a .kapp is a zip, this is a %s",
                 kz_format_name(kz_archive_format(archive)));
        return -1;
    }
    size_t count = kz_entry_count(archive);
    if (count > KAPP_MAX_FILES) {
        snprintf(why, why_size, "more than %d entries", KAPP_MAX_FILES);
        return -1;
    }
    uint64_t bytes = 0;
    size_t files = 0;
    long conf_index = -1;
    for (size_t i = 0; i < count; i++) {
        const struct kz_entry *e = kz_entry_at(archive, i);
        const char *name = e->name;
        if (e->type != KZ_ENTRY_FILE && e->type != KZ_ENTRY_FOLDER) {
            snprintf(why, why_size, "%s is a link or a special file: an app holds only files "
                     "and folders", name);
            return -1;
        }
        if (e->flags & (KZ_ENTRY_ENCRYPTED | KZ_ENTRY_UNSUPPORTED | KZ_ENTRY_UNSAFE)) {
            snprintf(why, why_size, "%s is %s", name,
                     (e->flags & KZ_ENTRY_UNSAFE) ? "an unsafe name (outside the app's folder)"
                     : (e->flags & KZ_ENTRY_ENCRYPTED) ? "encrypted"
                     : "packed in a way Kondensar can't read");
            return -1;
        }
        char reason[96];
        if (kz_check_name(name, reason, sizeof reason) != KZ_OK) {
            snprintf(why, why_size, "%s: %s", name, reason);
            return -1;
        }
        size_t length = strlen(name);
        int depth = 1;
        for (size_t k = 0; k < length; k++) {
            unsigned char c = (unsigned char)name[k];
            if (c < 0x20 || c == 0x7f || c == '\\') {
                snprintf(why, why_size, "an entry's name holds a control character");
                return -1;
            }
            depth += c == '/';
        }
        if (length == 0 || length > KAPP_PATH_MAX || depth > KAPP_DEPTH_MAX) {
            snprintf(why, why_size, "%s: a name too long or too deep", name);
            return -1;
        }
        for (size_t j = 0; j < i; j++)
            if (strcmp(kz_entry_at(archive, j)->name, name) == 0) {
                snprintf(why, why_size, "%s is in the package twice", name);
                return -1;
            }
        if (e->type == KZ_ENTRY_FILE) {
            files++;
            bytes += e->size;
            if (bytes > KAPP_MAX_BYTES) {
                snprintf(why, why_size, "more than %llu MiB of files",
                         (unsigned long long)(KAPP_MAX_BYTES >> 20));
                return -1;
            }
            if (strcmp(name, "app.conf") == 0)
                conf_index = (long)i;
        }
    }
    if (conf_index < 0) {
        snprintf(why, why_size, "no app.conf at the top of the package");
        return -1;
    }
    static char text[APPCONF_MAX + 1];
    size_t length = 0;
    struct kz_result r;
    if (kz_entry_at(archive, (size_t)conf_index)->size > APPCONF_MAX ||
        kz_read_entry(archive, (size_t)conf_index, text, APPCONF_MAX, false, &length, &r) !=
            KZ_OK) {
        snprintf(why, why_size, "app.conf can't be read (or is over %d bytes)", APPCONF_MAX);
        return -1;
    }
    if (appconf_parse(text, length, conf, why, why_size) < 0)
        return -1;
    long program = kz_find(archive, conf->program);
    if (program < 0 || kz_entry_at(archive, (size_t)program)->type != KZ_ENTRY_FILE) {
        snprintf(why, why_size, "its program %s is not in the package", conf->program);
        return -1;
    }
    if (conf->icon[0] != '\0') {
        long icon = kz_find(archive, conf->icon);
        if (icon < 0 || kz_entry_at(archive, (size_t)icon)->type != KZ_ENTRY_FILE) {
            snprintf(why, why_size, "its icon %s is not in the package", conf->icon);
            return -1;
        }
    }
    *bytes_out = bytes;
    *files_out = files;
    return 0;
}

static void limits(struct kz_limits *l)
{
    kz_limits_default(l);
    l->max_total_bytes = KAPP_MAX_BYTES;
    l->max_entries = KAPP_MAX_FILES;
}

/* The installed version of NAME ("" if none). */
static void installed_version(const char *name, char *out, size_t size)
{
    out[0] = '\0';
    static struct security_app list[64];
    long n = security_apps(list, 64);
    for (long i = 0; i < n && i < 64; i++) {
        if (strcmp(list[i].name, name) != 0)
            continue;
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, "%s/app.conf", list[i].path);
        struct appconf conf;
        if (kapp_read_conf(path, &conf, NULL, 0) == 0)
            snprintf(out, size, "%s", conf.version);
    }
}

int kapp_read_conf(const char *path, struct appconf *conf, char *why, size_t why_size)
{
    static char text[APPCONF_MAX + 1];
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return h;
    long n = file_read(h, text, sizeof text);
    handle_close(h);
    if (n < 0)
        return (int)n;
    if ((size_t)n > APPCONF_MAX)
        return -EFBIG;
    return appconf_parse(text, (size_t)n, conf, why, why_size) < 0 ? -EINVAL : 0;
}

static int cmd_install(int argc, char **argv)
{
    const char *file = NULL;
    bool yes = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--yes") == 0 || strcmp(argv[i], "-y") == 0)
            yes = true;
        else if (argv[i][0] == '-' || file != NULL) {
            printf("Usage: install FILE.kapp [--yes]\n");
            return EXIT_BAD_USAGE;
        } else
            file = argv[i];
    }
    if (file == NULL) {
        printf("Usage: install FILE.kapp [--yes]   (an app packed as one file)\n");
        return EXIT_BAD_USAGE;
    }
    if (!am_root()) {
        printf("install: only root installs apps (try: sudo install %s)\n", file);
        return EXIT_NOT_ROOT;
    }
    struct security_app none;
    if (security_apps(&none, 0) == -ENODEV) {
        printf("install: %s", no_partition_text);
        return EXIT_NO_PARTITION;
    }

    struct kz_open_options open_options;
    kz_open_options_default(&open_options);
    limits(&open_options.limits);
    kz_archive *archive;
    struct kz_result r;
    if (kz_open(file, &open_options, &archive, &r) != KZ_OK) {
        printf("install: %s\n", r.message);
        return r.status == KZ_ERR_NOT_FOUND || r.status == KZ_ERR_IO ? EXIT_FAILED : EXIT_REFUSED;
    }
    struct appconf conf;
    uint64_t bytes = 0;
    size_t files = 0;
    char why[KZ_MESSAGE_MAX];
    if (kapp_check(archive, &conf, &bytes, &files, why, sizeof why) < 0) {
        printf("install: %s is refused: %s\n", file, why);
        kz_close(archive);
        return EXIT_REFUSED;
    }
    struct kz_limits l;
    limits(&l);
    struct kz_callbacks callbacks = { .progress = on_progress, .report = on_report };
    if (kz_test(archive, NULL, 0, &l, &callbacks, &r) != KZ_OK) {
        printf("install: %s is refused: %s\n", file, r.message);
        kz_close(archive);
        return EXIT_REFUSED;
    }

    char size[32], old[APPCONF_VERSION_MAX + 1];
    format_size(bytes, size, sizeof size);
    installed_version(conf.name, old, sizeof old);
    printf("App:     %s (%s)\nVersion: %s%s%s%s\nSize:    %s in %lu file%s\n", conf.title,
           conf.name, conf.version, old[0] ? " - replaces version " : "", old,
           old[0] ? " (an update: people's data stays)" : "", size, (unsigned long)files,
           files == 1 ? "" : "s");
    if (conf.description[0])
        printf("         %s\n", conf.description);
    if (!yes && !ask(old[0] ? "Update it?" : "Install it?")) {
        printf("Not installed.\n");
        kz_close(archive);
        return EXIT_NOT_DONE;
    }

    char staging[FILE_PATH_MAX];
    int err = security_app_begin(conf.name, staging);
    if (err < 0) {
        if (err == -ENODEV)
            printf("install: %s", no_partition_text);
        else if (err == -EEXIST)
            printf("install: %s is the name of a system program; an app can't have it\n",
                   conf.name);
        else
            printf("install: can't start: %s\n", error_name(err));
        kz_close(archive);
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
    int status = kz_extract(archive, staging, NULL, 0, &o, &r);
    kz_close(archive);
    if (status != KZ_OK || interrupted) {
        security_app_abort(staging);
        printf("install: %s - nothing was installed\n",
               interrupted ? "cancelled" : r.message);
        return interrupted ? EXIT_NOT_DONE : EXIT_FAILED;
    }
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

static int delete_tree(const char *path, int depth)
{
    struct file_info info;
    int err = file_lstat(path, &info);
    if (err < 0)
        return err;
    if (info.type != FILE_TYPE_DIR)
        return file_delete(path);
    if (depth > 32)
        return -ENAMETOOLONG;
    for (;;) {
        int dir = file_open(path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
        if (dir < 0)
            return dir;
        struct file_entry entry;
        int r = dir_read(dir, &entry);
        handle_close(dir);
        if (r < 0)
            return r;
        if (r == 0)
            break;
        char child[FILE_PATH_MAX];
        if ((size_t)snprintf(child, sizeof child, "%s/%s", path, entry.name) >= sizeof child)
            return -ENAMETOOLONG;
        if ((err = delete_tree(child, depth + 1)) < 0)
            return err;
    }
    return dir_delete(path);
}

/* Every home's AppData/NAME (root sees them all). How many went. */
static int delete_data(const char *name)
{
    int dir = file_open("/home", FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return 0;
    static char homes[64][FILE_NAME_MAX];
    int count = 0;
    struct file_entry entry;
    while (count < 64 && dir_read(dir, &entry) == 1)
        if (entry.type == FILE_TYPE_DIR)
            snprintf(homes[count++], FILE_NAME_MAX, "%s", entry.name);
    handle_close(dir);
    int gone = 0;
    for (int i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, "/home/%s/AppData/%s", homes[i], name);
        if (delete_tree(path, 0) == 0) {
            printf("Deleted %s\n", path);
            gone++;
        }
    }
    return gone;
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
    installed_version(name, version, sizeof version);
    printf("Uninstall %s%s%s. %s\n", name, version[0] ? " " : "", version,
           data ? "Everyone's data of it (~/AppData/" : "People's data (~/AppData/");
    printf("%s) %s.\n", name, data ? "is deleted too" : "is kept (--delete-data deletes it)");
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
    if (data)
        delete_data(name);
    return EXIT_DONE;
}

/* ------------------------------------------------------------ apps, pack -- */

static int cmd_apps(void)
{
    static struct security_app list[64];
    long n = security_apps(list, 64);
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
    for (long i = 0; i < n && i < 64; i++) {
        char conf_path[FILE_PATH_MAX], program[FILE_PATH_MAX];
        snprintf(conf_path, sizeof conf_path, "%s/app.conf", list[i].path);
        snprintf(program, sizeof program, "%s/%s", list[i].path, list[i].program);
        struct appconf conf;
        bool have = kapp_read_conf(conf_path, &conf, NULL, 0) == 0;
        int ok = security_check_exec(program);
        printf("%-20s %-10s %s%s\n", list[i].name, have ? conf.version : "?",
               have ? conf.title : "", ok == 0 ? "" : "  [changed: install it again]");
    }
    return EXIT_DONE;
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
    static char sources[KAPP_MAX_FILES > 256 ? 256 : KAPP_MAX_FILES][FILE_PATH_MAX];
    static const char *pointers[256];
    size_t count = 0;
    int dir = file_open(folder, FILE_READ | FILE_DIRECTORY);
    if (dir < 0) {
        printf("pack: %s: %s\n", folder, error_name(dir));
        return EXIT_FAILED;
    }
    struct file_entry entry;
    while (count < 256 && dir_read(dir, &entry) == 1) {
        snprintf(sources[count], FILE_PATH_MAX, "%s/%s", folder, entry.name);
        pointers[count] = sources[count];
        count++;
    }
    handle_close(dir);
    struct kz_create_options o;
    kz_create_options_default(&o);
    o.format = KZ_FORMAT_ZIP;
    o.replace = true;
    struct kz_result r;
    int status = kz_create(out, pointers, count, &o, &r);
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
        return cmd_apps();
    return cmd_pack(argc, argv);
}
