/*
 * builtins.c - what only the shell itself can do (kosh.h).
 *
 * Only commands that change kosh itself are built in: its folder (cd),
 * its variables (unset; NAME=value is run.c's), its jobs (jobs) and its
 * end (exit) - plus help. Everything else is a program in /bin, so it
 * runs with the same rules whoever starts it, and is tested on its own.
 */
#include "kosh.h"
#include "security/shell_names.h"

/* The list is shared with the installer, which keeps apps off these
 * names (security/shell_names.h, K655). */
const char *const builtin_names[] = { KOSH_BUILTIN_NAMES, NULL };

bool builtin_exists(const char *name)
{
    for (size_t i = 0; builtin_names[i] != NULL; i++)
        if (strcmp(name, builtin_names[i]) == 0)
            return true;
    return false;
}

/* cd [folder | -]: no folder is $HOME; '-' the folder before ($OLDPWD). */
static int builtin_cd(const char *const *argv, size_t argc)
{
    if (argc > 2) {
        kosh_error("Usage: cd [folder]   (no folder: your home; '-': the folder before)");
        return 2;
    }
    const char *to = argc == 2 ? argv[1] : vars_get("HOME", 4);
    if (to == NULL || to[0] == '\0') {
        kosh_error("cd: which folder? (HOME is not set)");
        return 1;
    }
    if (strcmp(to, "-") == 0) {
        to = vars_get("OLDPWD", 6);
        if (to == NULL) {
            kosh_error("cd: there is no folder before (OLDPWD is not set)");
            return 1;
        }
    }
    char before[FILE_PATH_MAX];
    strlcpy(before, kosh.cwd, sizeof before);
    int err = chdir(to);
    if (err < 0) {
        const char *why = err == -ENOENT  ? "there is no such folder"
                        : err == -ENOTDIR ? "it is a file, not a folder"
                        : err == -EACCES  ? "you may not go in there"
                                          : error_name(-err);
        kosh_error("cd: %s: %s", to, why);
        return 1;
    }
    kosh_refresh_cwd();
    /* Failing to note them changes nothing about where we are. */
    vars_set("OLDPWD", 6, before);
    vars_set("PWD", 3, kosh.cwd);
    if (argc == 2 && strcmp(argv[1], "-") == 0) {
        static char shown[SAFE_NAME_SIZE(FILE_PATH_MAX)];
        safe_name(kosh.cwd, shown, sizeof shown);      /* as text (K1445) */
        printf("%s\n", shown);
    }
    return 0;
}

/* exit [code]: end kosh (its background jobs end with it). */
static int builtin_exit(const char *const *argv, size_t argc)
{
    int code = kosh.last_code;
    if (argc > 2) {
        kosh_error("Usage: exit [code]");
        return 2;
    }
    if (argc == 2) {
        int value = 0;
        size_t digits = 0;
        for (const char *p = argv[1]; *p >= '0' && *p <= '9' && digits <= 3; p++, digits++)
            value = value * 10 + (*p - '0');
        if (digits == 0 || digits > 3 || argv[1][digits] != '\0' || value > 255) {
            kosh_error("exit: the code must be a number from 0 to 255");
            return 2;
        }
        code = value;
    }
    jobs_reap(kosh.interactive);
    unsigned running = 0;
    for (size_t i = 0; i < KOSH_JOBS_MAX; i++)
        running += kosh.jobs[i].used;
    if (running > 0 && kosh.interactive)
        printf("Ending %u background job%s.\n", running, running == 1 ? "" : "s");
    jobs_stop_all();
    kosh.ended = true;
    kosh.exit_code = code;
    return code;
}

static int builtin_jobs(const char *const *argv, size_t argc)
{
    (void)argv;
    if (argc > 1) {
        kosh_error("Usage: jobs   (the programs started with '&' that still run)");
        return 2;
    }
    jobs_reap(true);
    unsigned shown = 0;
    for (size_t i = 0; i < KOSH_JOBS_MAX; i++) {
        const struct kosh_job *job = &kosh.jobs[i];
        if (!job->used)
            continue;
        char text[SAFE_NAME_SIZE(sizeof job->text)];
        safe_text(job->text, text, sizeof text);        /* as text (K1445) */
        printf("[%u] process %lld: %s\n", job->number, (long long)job->pids[job->count - 1],
               text);
        shown++;
    }
    if (shown == 0)
        printf("No background jobs.\n");
    return 0;
}

static int builtin_unset(const char *const *argv, size_t argc)
{
    if (argc < 2) {
        kosh_error("Usage: unset NAME...");
        return 2;
    }
    int code = 0;
    for (size_t i = 1; i < argc; i++) {
        int err = vars_unset(argv[i]);
        if (err == -EINVAL) {
            kosh_error("unset: '%s' is not a variable name", argv[i]);
            code = 1;
        }
        /* -ENOENT: it wasn't set - nothing to do, as in sh. */
    }
    return code;
}

/* help: the built-ins and the programs in /bin. A program says more about
 * itself with --help. */
static int builtin_help(const char *const *argv, size_t argc)
{
    (void)argv;
    if (argc > 1) {
        kosh_error("Usage: help   (then 'PROGRAM --help' for one of them)");
        return 2;
    }
    printf("kosh, Kovalen's shell. Built in: cd, exit, jobs, unset, help, NAME=value.\n"
           "Lines: a | b (pipe)   a < in   a > out   a >> log   a ; b   a && b   a || b   a &\n"
           "       'text' \"$NAME\" ~  # comment\n"
           "Also: install, uninstall, apps (Kondensar's), search WORDS (printed),\n"
           "      hw [PARTS] and boot (the System Monitor's report, printed).\n\n"
           "Programs (/bin; 'NAME --help' says more):\n");
    int dir = file_open("/bin", FILE_READ | FILE_DIRECTORY);
    if (dir < 0) {
        kosh_error("help: can't list /bin: %s", error_name(-dir));
        return 1;
    }
    struct file_entry entry;
    unsigned column = 0;
    int r;
    while ((r = dir_read(dir, &entry)) > 0) {
        if (entry.type == FILE_TYPE_DIR || entry.name[0] == '.')
            continue;
        char name[SAFE_NAME_SIZE(sizeof entry.name)];
        safe_name(entry.name, name, sizeof name);      /* as text (K1445) */
        printf("  %-16s", name);
        if (++column == 4) {
            printf("\n");
            column = 0;
        }
    }
    if (column != 0)
        printf("\n");
    handle_close(dir);
    if (r < 0) {
        kosh_error("help: the list of /bin is incomplete: %s", error_name(-r));
        return 1;
    }
    /* The installed apps start by their names too (K655; after /bin). */
    size_t count = 0;
    const struct security_app *apps = installed_apps(&count);
    if (count > 0) {
        printf("Installed apps (by name, after /bin; 'apps' lists them with versions):\n");
        column = 0;
        for (size_t i = 0; i < count; i++) {
            char name[SAFE_NAME_SIZE(sizeof apps[i].name)];
            safe_name(apps[i].name, name, sizeof name);
            printf("  %-16s", name);
            if (++column == 4) {
                printf("\n");
                column = 0;
            }
        }
        if (column != 0)
            printf("\n");
    }
    return 0;
}

bool builtin_run(const char *const *argv, size_t argc, int *code)
{
    const char *name = argv[0];
    if (strcmp(name, "cd") == 0)
        *code = builtin_cd(argv, argc);
    else if (strcmp(name, "exit") == 0)
        *code = builtin_exit(argv, argc);
    else if (strcmp(name, "jobs") == 0)
        *code = builtin_jobs(argv, argc);
    else if (strcmp(name, "unset") == 0)
        *code = builtin_unset(argv, argc);
    else if (strcmp(name, "help") == 0)
        *code = builtin_help(argv, argc);
    else
        return false;
    return true;
}
