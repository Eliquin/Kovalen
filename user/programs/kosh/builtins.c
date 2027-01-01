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
#include "command.h"                  /* command_run_capture: help NAME */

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

/* ------------------------------------------------------------- help -- */

/*
 * help (K1786): the commands by group, from the index the build makes of
 * each command's own `.group` line (tools/command_index.sh; help_group.h).
 * The table is compiled in, so `help` and Tab completion read no file
 * for it: only `help` and `help --all` list /bin (one folder read) for
 * the programs that are not commands. `help NAME` runs `NAME --help` for
 * a command, and for nothing else: another program in /bin may be an app
 * that opens a window.
 */
#include "command_index.h"

const struct command_index_entry *command_index_list(size_t *count)
{
    *count = COMMAND_INDEX_COUNT;
    return command_index;
}

const struct command_index_entry *command_index_find(const char *name)
{
    size_t low = 0, high = COMMAND_INDEX_COUNT;    /* sorted by name (C locale) */
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        int order = strcmp(name, command_index[mid].name);
        if (order == 0)
            return &command_index[mid];
        if (order < 0)
            high = mid;
        else
            low = mid + 1;
    }
    return NULL;
}

/* Words in columns under a label, wrapped before column 78. */
struct help_row {
    unsigned column;
    unsigned indent;
};

static void row_start(struct help_row *row, const char *label, unsigned indent)
{
    printf("  %-*s", (int)(indent - 2), label);
    row->column = indent;
    row->indent = indent;
}

static void row_word(struct help_row *row, const char *word)
{
    char shown[SAFE_NAME_SIZE(FILE_NAME_MAX)];
    safe_name(word, shown, sizeof shown);               /* as text (K1445) */
    size_t length = strlen(shown);
    if (row->column > row->indent && row->column + 1 + length > 78) {
        printf("\n%*s", (int)row->indent, "");
        row->column = row->indent;
    }
    if (row->column > row->indent) {
        printf(" ");
        row->column++;
    }
    printf("%s", shown);
    row->column += (unsigned)length;
}

static void row_end(struct help_row *row)
{
    (void)row;
    printf("\n");
}

/* The group's commands on rows; `label` before the first (the group's
 * name in the list of groups, nothing under `help GROUP`'s own line). */
static void list_group(enum help_group g, const char *label, unsigned indent)
{
    struct help_row row;
    row_start(&row, label, indent);
    for (size_t i = 0; i < COMMAND_INDEX_COUNT; i++)
        if (command_index[i].group == g)
            row_word(&row, command_index[i].name);
    row_end(&row);
}

static void list_groups(void)
{
    for (int g = HELP_GROUP_NONE + 1; g < HELP_GROUP_COUNT; g++) {
        bool any = false;
        for (size_t i = 0; i < COMMAND_INDEX_COUNT && !any; i++)
            any = command_index[i].group == (enum help_group)g;
        if (any)                            /* every group has commands today */
            list_group((enum help_group)g, help_group_name((enum help_group)g), 14);
    }
}

/* The programs in /bin that are not commands: counted, or listed too. */
static int other_programs(bool list, unsigned *count)
{
    *count = 0;
    int dir = file_open("/bin", FILE_READ | FILE_DIRECTORY);
    if (dir < 0) {
        kosh_error("help: can't list /bin: %s", error_name(-dir));
        return 1;
    }
    struct help_row row;
    if (list)
        row_start(&row, "", 4);
    struct file_entry entry;
    int r;
    while ((r = dir_read(dir, &entry)) > 0) {
        entry.name[FILE_NAME_MAX - 1] = '\0';
        if (entry.type == FILE_TYPE_DIR || entry.name[0] == '.' ||
            command_index_find(entry.name) != NULL)
            continue;
        (*count)++;
        if (list)
            row_word(&row, entry.name);
    }
    if (list)
        row_end(&row);
    handle_close(dir);
    if (r < 0) {
        kosh_error("help: the list of /bin is incomplete: %s", error_name(-r));
        return 1;
    }
    return 0;
}

static const struct {
    const char *name, *text;
} builtin_help_text[] = {
    { "cd",    "cd [FOLDER | -]   go to FOLDER; none: your home; '-': the folder before" },
    { "exit",  "exit [CODE]       end kosh (and its background jobs) with CODE (0-255)" },
    { "help",  "help [GROUP | NAME | --all]   the commands by group; one group; one\n"
               "                  command's usage (its --help); every program" },
    { "jobs",  "jobs              the programs started with '&' that still run" },
    { "unset", "unset NAME...     forget variables (NAME=value sets one)" },
};

static int help_about(const char *word)
{
    char shown[SAFE_NAME_SIZE(FILE_NAME_MAX)];
    safe_name(word, shown, sizeof shown);
    for (size_t i = 0; i < sizeof builtin_help_text / sizeof builtin_help_text[0]; i++)
        if (strcmp(word, builtin_help_text[i].name) == 0) {
            printf("%s is built into kosh:\n  %s\n", shown, builtin_help_text[i].text);
            return 0;
        }
    enum help_group g = help_group_parse(word);
    if (g != HELP_GROUP_NONE) {
        printf("%s: %s\n", help_group_name(g), help_group_about(g));
        list_group(g, "", 4);
        printf("'help NAME' (or 'NAME --help') says how to use one.\n");
        return 0;
    }
    if (command_index_find(word) != NULL) {
        static char text[32768];
        const char *argv[] = { word, "--help" };
        int code = command_run_capture(argv, 2, text, sizeof text);
        if (code < 0) {
            kosh_error("help: can't start %s: %s", shown, error_name(-code));
            return 1;
        }
        /* The command's text is already safe (command_print_text); again
         * as text all the same, its line breaks kept. */
        static char safe[SAFE_NAME_SIZE(sizeof text)];
        safe_text(text, safe, sizeof safe);
        printf("%s", safe);
        return code;
    }
    if (shell_name_reserved(word)) {
        printf("%s is one of kosh's words for another program; 'help' says what it does.\n",
               shown);
        return 0;
    }
    char path[FILE_PATH_MAX];
    if (installed_app(word, path)) {
        printf("%s is an installed app ('apps' lists them with their versions).\n", shown);
        return 0;
    }
    struct file_info info;
    char bin[FILE_PATH_MAX];
    if (strchr(word, '/') == NULL &&
        snprintf(bin, sizeof bin, "/bin/%s", word) < (int)sizeof bin &&
        file_stat(bin, &info) == 0 && info.type == FILE_TYPE_FILE) {
        printf("%s is a program in /bin, not one of the commands: it has no group, and it\n"
               "may be an app that opens a window, so help doesn't start it. '%s --help'\n"
               "works for most of the tools.\n", shown, shown);
        return 0;
    }
    kosh_error("help: there is no command, group or built-in called %s ('help' lists them)",
               shown);
    return 1;
}

static int builtin_help(const char *const *argv, size_t argc)
{
    bool all = argc == 2 && strcmp(argv[1], "--all") == 0;
    if (argc > 2 || (argc == 2 && !all && argv[1][0] == '-')) {
        kosh_error("Usage: help [GROUP | NAME | --all]");
        return 2;
    }
    if (argc == 2 && !all)
        return help_about(argv[1]);
    printf("kosh, Kovalen's shell. Built in: cd, exit, jobs, unset, help, NAME=value.\n"
           "Lines: a | b (pipe)   a < in   a > out   a >> log   a ; b   a && b   a || b   a &\n"
           "       'text' \"$NAME\" ~  # comment\n"
           "Also: install, uninstall, apps (Kondensar's), search WORDS (printed),\n"
           "      hw [PARTS] and boot (the System Monitor's report, printed).\n\n"
           "Commands by group ('help GROUP': one group; 'help NAME': how to use one):\n");
    list_groups();
    unsigned others = 0;
    if (!all) {
        int r = other_programs(false, &others);
        if (r == 0)
            printf("And %u other programs in /bin (apps and tools): 'help --all' lists "
                   "them.\n", others);
        return r;
    }
    printf("Other programs in /bin (apps and tools; not all take --help):\n");
    int r = other_programs(true, &others);
    /* The installed apps start by their names too (K655; after /bin). */
    size_t count = 0;
    const struct security_app *apps = installed_apps(&count);
    if (count > 0) {
        printf("Installed apps (by name, after /bin; 'apps' lists them with versions):\n");
        struct help_row row;
        row_start(&row, "", 4);
        for (size_t i = 0; i < count; i++) {
            char name[sizeof apps[i].name + 1];
            memcpy(name, apps[i].name, sizeof apps[i].name);
            name[sizeof apps[i].name] = '\0';
            row_word(&row, name);
        }
        row_end(&row);
    }
    return r;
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
