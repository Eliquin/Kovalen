/*
 * apps.c - the programs the desktop can start, their icons, and the
 * children it started.
 *
 * THE CATALOG
 * Only graphical programs belong in the Start menu: a text program
 * started from the desktop would write to the console, which is hidden
 * behind it. So the catalog lists them explicitly, with a friendly name
 * and an icon. Some entries are the desktop's own windows (Run, About).
 *
 * CHILDREN
 * Every program we start is our child: we must collect its exit code
 * (or it stays a "zombie"). We look with WAIT_NO_HANG - never waiting -
 * whenever a program disconnects, and once a second. A program that
 * CRASHED gets a "has stopped working" message, like Windows; one that
 * ended with an error before ever opening a window gets its error code
 * shown, since its error message went to the hidden console.
 */
#include "desktop.h"
#include "abi/exceptions.h"
#include "startup.h"
#include "security.h"
#include "app_catalog.h"

/*
 * The catalog's data is shared (app_catalog.h, K681): the built-in table,
 * the installed apps' app.conf and the icons live in the user library, so
 * the flyout, Settings > Sound and the microphone and camera questions
 * name an app as the Start menu does. Rebuilt here into `apps`, in the
 * table's order (Run... and About Kovalen keep their places), then the
 * installed apps.
 */
struct app apps[APPS_CATALOG_MAX];
int app_count;
struct app_catalog apps_installed;

/* The desktop's own window for a built-in entry's `own` key. */
static void (*own_window(const char *own))(void)
{
    if (own == NULL)
        return NULL;
    if (strcmp(own, "run") == 0)
        return run_dialog_open;
    if (strcmp(own, "about") == 0)
        return about_open;
    if (strcmp(own, "vkeyboard") == 0)
        return vkeyboard_open;          /* WM_KEYBOARD_START's way (vkeys.c) */
    return NULL;
}

static void rebuild(void)
{
    const struct app_catalog_builtin *b;
    size_t builtins = app_catalog_builtins(&b);
    int count = 0;
    for (size_t i = 0; i < builtins && count < APPS_CATALOG_MAX; i++)
        apps[count++] = (struct app){ b[i].program, b[i].title, b[i].description, b[i].icon,
                                      NULL, b[i].pinned, own_window(b[i].own),
                                      b[i].category };
    for (int i = 0; i < apps_installed.count && count < APPS_CATALOG_MAX; i++) {
        const struct app_catalog_app *a = &apps_installed.apps[i];
        apps[count++] = a->argument[0] == '\0'
            ? (struct app){ a->name, a->title, a->description, a->icon_key, NULL, false, NULL,
                            a->category }
            /* A command-line app: no window of its own, so the Terminal
             * opens and types its command (terminal --app=NAME). */
            : (struct app){ "terminal", a->title, a->description, a->icon_key, a->argument,
                            false, NULL, a->category };
    }
    /* The table holds every built-in and every app the kernel's list can
     * hold (audit 15: it held 64, and apps past that installed without a
     * word but never showed): one left out means the limits disagree. */
    _Static_assert(APPS_CATALOG_MAX >= APP_CATALOG_BUILTIN_MAX + APP_CATALOG_INSTALLED_MAX,
                   "every app has a place");
    if ((size_t)count < builtins + (size_t)apps_installed.count)
        program_log(LOG_PROBLEM, "desktop: %lu apps left out of the Start menu (the catalog "
                    "holds %d)", (unsigned long)(builtins + (size_t)apps_installed.count -
                                                  (size_t)count), APPS_CATALOG_MAX);
    app_count = count;
    stacks_forget();                    /* the pins and stacks name apps by key:
                                           mapped to the new indexes (K1037) */
}

/* The installed apps (security/apps.h): looked at again every few
 * seconds (apps_reap); an app installed or removed meanwhile appears or
 * goes. An app whose app.conf can't be read is left out. */
bool apps_refresh_installed(void)
{
    if (!app_catalog_refresh(&apps_installed) && app_count > 0)
        return false;
    rebuild();
    return true;
}

void apps_catalog_init(void)
{
    app_catalog_init(&apps_installed);
    rebuild();
    apps_refresh_installed();
}

const struct app_icon *icon_get(const char *name)
{
    return app_icon_get(&apps_installed, name);
}

/* ---------------------------------------------------------- children -- */

struct child {
    bool     used;
    int64_t  pid;
    int      app;                       /* apps[] index, or -1 (Run box)   */
    char     name[40];                  /* for messages                    */
};

static struct child children[MAX_CHILDREN];
static int recent[6];
static int recent_count;

static void remember_recent(int app)
{
    int keep = 0;
    int list[6];
    list[keep++] = app;
    for (int i = 0; i < recent_count && keep < 6; i++)
        if (recent[i] != app)
            list[keep++] = recent[i];
    memcpy(recent, list, sizeof list);
    recent_count = keep;
}

int apps_recent(int *out, int max)
{
    int n = recent_count < max ? recent_count : max;
    for (int i = 0; i < n; i++)
        out[i] = recent[i];
    return n;
}

static struct child *free_child(void)
{
    for (int i = 0; i < MAX_CHILDREN; i++)
        if (!children[i].used)
            return &children[i];
    return NULL;
}

/* Start a program; remember it. Its pid or a negative error. */
static int64_t start_pid(const char *program, const char *const *argv, size_t argc, int app,
                         const char *name)
{
    struct child *slot = free_child();
    if (slot == NULL)
        return -EAGAIN;
    int64_t pid = spawn(program, argv, argc);
    if (pid < 0)
        return pid;
    slot->used = true;
    slot->pid = pid;
    slot->app = app;
    strlcpy(slot->name, name, sizeof slot->name);
    return pid;
}

/* The same: 0 or a negative error. */
static int start(const char *program, const char *const *argv, size_t argc, int app,
                 const char *name)
{
    int64_t pid = start_pid(program, argv, argc, app, name);
    return pid < 0 ? (int)pid : 0;
}

int app_index_of(const char *program)
{
    for (int i = 0; program != NULL && i < app_count; i++)
        if (apps[i].program != NULL && apps[i].argument == NULL &&
            strcmp(apps[i].program, program) == 0)
            return i;
    return -1;
}

void app_launch(int index, const char *argument)
{
    if (index < 0 || index >= app_count)
        return;
    const struct app *a = &apps[index];
    remember_recent(index);
    if (a->internal != NULL) {
        a->internal();
        return;
    }
    /* A command-line app's entry keeps its own argument (--app=NAME). */
    if (a->argument != NULL && strncmp(a->argument, "--app=", 6) == 0)
        argument = NULL;
    const char *argv[2] = { a->program, argument != NULL ? argument : a->argument };
    int err = start(a->program, argv, argv[1] != NULL ? 2 : 1, index, a->name);
    if (err < 0) {
        char text[160];
        snprintf(text, sizeof text, "%s couldn't be started: %s.%s", a->name, error_name(err),
                 err == -EAGAIN ? " Close some programs first." : "");
        message_box(a->name, text, "info");
    }
}

int command_split(char *line, const char **argv, size_t *argc)
{
    /* Words apart by blanks; a word in double quotes keeps its blanks
     * ("My notes.txt"), the quotes dropped. Nothing is escaped: a
     * Kovalen file name can't hold a '"' typed here. */
    size_t n = 0;
    char *in = line, *out = line;
    *argc = 0;
    while (*in != '\0') {
        while (*in == ' ')
            in++;
        if (*in == '\0')
            break;
        if (n == PROGRAM_WORDS_MAX)
            return -E2BIG;
        char *word = out;
        bool quoted = false;
        while (*in != '\0' && (quoted || *in != ' ')) {
            if (*in == '"')
                quoted = !quoted;
            else
                *out++ = *in;
            in++;
        }
        if (quoted)
            return -EINVAL;             /* a quote not closed */
        if (*in == ' ')
            in++;
        *out++ = '\0';
        argv[n++] = word;
    }
    if (n == 0 || argv[0][0] == '\0')
        return -ENOENT;                 /* no program name ("" or blanks) */
    *argc = n;
    return 0;
}

/* Is argv the system's on-screen keyboard ("vkeyboard", "/bin/vkeyboard",
 * with --dock or --float or nothing after the program's own word)? Then it starts the one way every
 * start of it goes (vkeys.c: one at a time, the running one shown), and
 * *err says how that went. Any other argument: -EINVAL. */
static bool keyboard_launch(const char *program, const char *const *argv, size_t argc,
                            int *err)
{
    if (strcmp(program, "vkeyboard") != 0 && strcmp(program, WM_KEYBOARD_PROGRAM) != 0)
        return false;
    uint32_t how = WM_KEYBOARD_AS_SAVED;
    if (argc == 2 && strcmp(argv[1], "--dock") == 0)
        how = WM_KEYBOARD_DOCKED;
    else if (argc == 2 && strcmp(argv[1], "--float") == 0)
        how = WM_KEYBOARD_FLOATING;
    else if (argc != 1) {
        *err = -EINVAL;
        return true;
    }
    *err = vkeys_keyboard_start(0, how);
    return true;
}

int program_launch(const char *command_line)
{
    char copy[TEXT_MAX];
    if (strlcpy(copy, command_line, sizeof copy) >= sizeof copy)
        return -ENAMETOOLONG;
    const char *argv[PROGRAM_WORDS_MAX];
    size_t argc;
    int err = command_split(copy, argv, &argc);
    if (err < 0)
        return err;
    if (keyboard_launch(argv[0], argv, argc, &err))
        return err;
    /* If it is one of ours, it gets its icon and name. */
    int app = -1;
    for (int i = 0; i < app_count; i++)
        if (apps[i].program != NULL && strcmp(apps[i].program, argv[0]) == 0) {
            app = i;
            break;
        }
    return start(argv[0], argv, argc, app, argv[0]);
}

int program_launch_argv(const char *program, const char *const *argv, size_t argc)
{
    int err;
    if (argc >= 1 && keyboard_launch(program, argv, argc, &err))
        return err;
    int64_t pid = program_launch_argv_pid(program, argv, argc);
    return pid < 0 ? (int)pid : 0;
}

int64_t program_launch_argv_pid(const char *program, const char *const *argv, size_t argc)
{
    /* As program_launch, with the words already apart: a file name with
     * spaces in it ("My notes.txt" on the desktop) stays one argument.
     * The pid: the on-screen keyboard's start is watched (vkeys.c). */
    int app = -1;
    /* "/bin/vkeyboard" is the catalogue's "vkeyboard". */
    const char *named = strncmp(program, "/bin/", 5) == 0 ? program + 5 : program;
    for (int i = 0; i < app_count; i++)
        if (apps[i].program != NULL && strcmp(apps[i].program, named) == 0) {
            app = i;
            break;
        }
    const char *slash = strrchr(program, '/');
    return start_pid(program, argv, argc, app, slash != NULL ? slash + 1 : program);
}

int app_of_process(int64_t pid)
{
    for (int i = 0; i < MAX_CHILDREN; i++)
        if (children[i].used && children[i].pid == pid)
            return children[i].app;
    /* Not started by us (Files opened it, say): the catalog entry that
     * starts the same program, so its window joins that taskbar button. */
    static struct process_entry list[128];
    long count = process_list(list, sizeof list / sizeof list[0]);
    for (long i = 0; i < count; i++) {
        if (list[i].pid != pid)
            continue;
        for (int a = 0; a < app_count; a++)
            if (apps[a].program != NULL && apps[a].argument == NULL &&
                strcmp(apps[a].program, list[i].name) == 0)
                return a;
        break;
    }
    return -1;
}

/* Does process `pid` have a window now? */
static bool has_window(int64_t pid)
{
    for (int i = 0; i < stack_count; i++)
        if (stack[i]->client != NULL && stack[i]->client->pid == pid)
            return true;
    return false;
}

void apps_reap(void)
{
    static unsigned ticks;
    if (++ticks % 5 == 0)
        apps_refresh_installed();       /* installed or removed meanwhile */
    for (int i = 0; i < MAX_CHILDREN; i++) {
        struct child *c = &children[i];
        if (!c->used)
            continue;
        int code = 0;
        int64_t got = wait_child_no_hang(c->pid, &code);
        if (got == -EAGAIN)
            continue;                   /* still running */
        c->used = false;
        if (got < 0)
            continue;                   /* -ECHILD: not ours any more */
        char text[200];
        if (EXIT_IS_CRASH(code)) {
            snprintf(text, sizeof text,
                     "%s has stopped working.\n\nIt crashed (%s). Its windows were closed; "
                     "the rest of the system is fine.",
                     c->name, exception_name_of((uint64_t)EXIT_CRASH_VECTOR(code)));
            message_box(c->name, text, "info");
        } else if (code > 0 && !has_window(c->pid)) {
            snprintf(text, sizeof text, "%s ended with error code %d.", c->name, code);
            message_box(c->name, text, "info");
        }
    }
}

/* ---------------------------------------------------------- pictures -- */

#define MAX_PICTURES 32
static char pictures[MAX_PICTURES][FILE_NAME_MAX];
static int picture_count = -1;          /* -1: not looked yet */

static void find_pictures(void)
{
    picture_count = 0;
    int dir = file_open("/res", FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return;
    struct file_entry entry;
    while (picture_count < MAX_PICTURES && dir_read(dir, &entry) == 1) {
        size_t n = strlen(entry.name);
        if (n > 4 && (strcmp(entry.name + n - 4, ".bmp") == 0 ||
                      strcmp(entry.name + n - 4, ".BMP") == 0))
            strlcpy(pictures[picture_count++], entry.name, FILE_NAME_MAX);
    }
    handle_close(dir);
}

const char *picture_name(int index)
{
    if (picture_count < 0)
        find_pictures();
    return index >= 0 && index < picture_count ? pictures[index] : NULL;
}

/* ------------------------------------------------------- startup apps -- */

/*
 * The person's startup apps (startup.h): once per login, after the first
 * desktop of it showed its first frame (main.c asks the kernel). Started
 * as our children, like the Start menu's, so they get their icons and a
 * crash gets its message; with our rights - the person's, never more.
 * A program that can't start is a line in the log and in the list's
 * last_result (the Task Manager shows it); nothing waits for anything.
 */
static void startup_log(void *context, const char *line)
{
    (void)context;
    printf("desktop: startup: %s\n", line);
}

static int64_t startup_start(void *context, const char *program, const char *const *argv,
                             size_t argc, const char *name)
{
    (void)context;
    int app = -1;
    for (int i = 0; i < app_count; i++)
        if (apps[i].program != NULL && strcmp(apps[i].program, program) == 0)
            app = i;
    return start_pid(program, argv, argc, app, name);
}

/* Their startup impact (K146): measured over their first seconds on a
 * thread of its own, so the desktop goes on drawing meanwhile. */
static uint64_t measure_window_ms;

static int startup_measurer(void *unused)
{
    (void)unused;
    struct startup_runner runner = { .log = startup_log };
    startup_measure(measure_window_ms, 250, &runner);
    return 0;
}

int startup_apps_run(bool as_children, uint64_t measure_ms)
{
    struct settings *s = settings_open(STARTUP_DOMAIN);
    struct startup_runner runner = {
        .log = startup_log,
        .start = as_children ? startup_start : NULL,
        .context = NULL,
    };
    int started = startup_run(s, &runner);
    settings_close(s);
    if (started > 0 && measure_ms > 0) {
        measure_window_ms = measure_ms;
        thread_t t;
        if (!as_children)
            startup_measurer(NULL);     /* `desktop --run-startup`: wait for it */
        else if (thread_create(&t, startup_measurer, NULL) < 0)
            printf("desktop: startup: their impact can't be measured (no thread)\n");
        else
            thread_detach(t);
    }
    return started;
}
