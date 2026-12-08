/*
 * startup - your startup apps, from the console (startup.h): the same
 * list the Task Manager's Startup apps page edits.
 *
 *   startup                     the list: on/off, the command, last login's result
 *   startup add COMMAND...      start COMMAND after each login: 'startup add notepad'
 *   startup remove ID           take it off the list
 *   startup enable|disable ID   keep it on the list, but start it or not
 *   startup apps                the apps that come with Kovalen, to add
 *
 * The list is the person's own (/config/startup.conf, in their home while
 * they are logged in): nobody can put a program into another's list, and
 * the programs start with exactly the person's rights. Root's list is
 * never started (startup_run refuses uid 0).
 *
 * Exit code 0; 1 for a wrong argument or an error.
 */
#include "kovalen.h"
#include "startup.h"
#include "security.h"

static struct settings *prefs;
static struct startup_entry entries[STARTUP_MAX];
static size_t count;

static int usage(void)
{
    printf("usage: startup [list | apps | add COMMAND... | remove ID | enable ID | disable ID]\n");
    return 1;
}

static void load(void)
{
    prefs = settings_open(STARTUP_DOMAIN);
    count = startup_load(prefs, entries, STARTUP_MAX);
}

static int save(void)
{
    int err = prefs != NULL ? settings_save(prefs) : -ENOMEM;
    if (err < 0)
        printf("startup: your startup apps could not be saved: %s\n", error_name(err));
    return err;
}

static int list(void)
{
    if (count == 0) {
        printf("No startup apps. Add one: 'startup add notepad'.\n");
        return 0;
    }
    printf("ID                   ON   COMMAND\n");
    for (size_t i = 0; i < count; i++) {
        char command[STARTUP_COMMAND_MAX];
        startup_command_text(&entries[i], command, sizeof command);
        printf("%-20s %-4s %s\n", entries[i].id, entries[i].enabled ? "yes" : "no", command);
        if (entries[i].last_start != 0)
            printf("%-25s last login: %s\n", "", entries[i].last_result);
        if (entries[i].impact != STARTUP_IMPACT_NONE)
            printf("%-25s startup impact: %s (%lu ms of CPU, %lu KB read)\n", "",
                   startup_impact_text(entries[i].impact),
                   (unsigned long)entries[i].impact_cpu_ms,
                   (unsigned long)(entries[i].impact_read_bytes / 1024));
    }
    return 0;
}

static int apps(void)
{
    const char *const *programs, *const *names;
    size_t n = startup_known_apps(&programs, &names);
    for (size_t i = 0; i < n; i++)
        printf("%-10s %s\n", programs[i], names[i]);
    return 0;
}

static int find(const char *id)
{
    for (size_t i = 0; i < count; i++)
        if (strcmp(entries[i].id, id) == 0)
            return (int)i;
    printf("startup: there is no startup app '%s' ('startup' lists them)\n", id);
    return -1;
}

static int add(int argc, char **argv)
{
    char command[STARTUP_COMMAND_MAX];
    size_t used = 0;
    command[0] = '\0';
    for (int i = 2; i < argc; i++) {
        bool quote = false;
        for (const char *c = argv[i]; *c; c++)
            quote |= *c == ' ';
        int n = snprintf(command + used, sizeof command - used, "%s%s%s%s", i > 2 ? " " : "",
                         quote ? "\"" : "", argv[i], quote ? "\"" : "");
        if (n < 0 || (size_t)n >= sizeof command - used) {
            printf("startup: the command is too long\n");
            return 1;
        }
        used += (size_t)n;
    }
    if (count >= STARTUP_MAX) {
        printf("startup: there are %d startup apps already\n", STARTUP_MAX);
        return 1;
    }
    struct startup_entry e;
    memset(&e, 0, sizeof e);
    char why[160];
    if (startup_parse_command(command, &e, why, sizeof why) < 0 ||
        startup_check(&e, why, sizeof why) < 0) {
        printf("startup: %s\n", why);
        return 1;
    }
    /* What the kernel would answer at login, said now. */
    char path[STARTUP_PROGRAM_MAX + 8];
    startup_program_path(e.program, path, sizeof path);
    int err = security_check_exec(path);
    if (err == -EUNTRUSTED) {
        printf("startup: %s is not in a trusted place: Kovalen would not run it\n", path);
        return 1;
    }
    if (err < 0) {
        printf("startup: %s: %s\n", path,
               err == -ENOENT ? "there is no such program" : error_name(err));
        return 1;
    }
    startup_new_id(entries, count, e.program, e.id, sizeof e.id);
    startup_default_name(e.program, e.name, sizeof e.name);
    e.enabled = true;
    if ((err = startup_store(prefs, &e)) < 0) {
        printf("startup: %s\n", error_name(err));
        return 1;
    }
    if (save() < 0)
        return 1;
    printf("%s will start after you log in (id '%s').\n", e.name, e.id);
    return 0;
}

int main(int argc, char **argv)
{
    load();
    if (prefs == NULL) {
        printf("startup: your settings could not be opened\n");
        return 1;
    }
    if (argc < 2 || (argc == 2 && strcmp(argv[1], "list") == 0))
        return list();
    const char *what = argv[1];
    if (strcmp(what, "apps") == 0 && argc == 2)
        return apps();
    if (strcmp(what, "add") == 0 && argc >= 3)
        return add(argc, argv);
    if (argc != 3)
        return usage();
    bool enable = strcmp(what, "enable") == 0;
    if (strcmp(what, "remove") == 0) {
        int i = find(argv[2]);
        if (i < 0)
            return 1;
        if (startup_remove(prefs, entries[i].id) < 0 || save() < 0)
            return 1;
        printf("%s was removed from your startup apps.\n", entries[i].name);
        return 0;
    }
    if (enable || strcmp(what, "disable") == 0) {
        int i = find(argv[2]);
        if (i < 0)
            return 1;
        entries[i].enabled = enable;
        if (startup_store(prefs, &entries[i]) < 0 || save() < 0)
            return 1;
        printf("%s %s at your next login.\n", entries[i].name,
               enable ? "will start" : "will not start");
        return 0;
    }
    return usage();
}
