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
#include "appconf.h"

static const struct app builtin_apps[] = {
    { "files", "Files", "Browse, copy, move, rename and delete files and folders",
      "folder", NULL, true, NULL },
    { "notepad", "Notepad", "Write and edit plain text files",
      "notepad", NULL, true, NULL },
    { "paint", "Paint", "Draw and edit pictures (opens BMP, PNG, JPEG, GIF)",
      "paint", NULL, false, NULL },
    { "music", "Music", "Play MP3, FLAC and WAV songs; your music library by album and artist",
      "music", NULL, false, NULL },
    { "recorder", "Recorder", "Record from the microphone, play it back, keep and share recordings",
      "recorder", NULL, false, NULL },
    { "cameraapp", "Camera", "Turn the camera on or off and see its picture",
      "cameraapp", NULL, false, NULL },
    { "calc", "Calculator", "Add, subtract, multiply and divide, with memory and history",
      "calc", NULL, false, NULL },
    { "terminal", "Terminal", "The command line in a window: the shell, its commands and programs",
      "terminal", NULL, true, NULL },
    { "calendar", "Calendar", "Your events by month, week or day, with reminders",
      "calendar", NULL, false, NULL },
    { "taskmgr", "Task Manager", "See what is running and how busy each processor is; end a program",
      "taskmgr", NULL, false, NULL },
    { "sysmon", "System Monitor", "Every sensor with min, max and average; hardware, diagnostics, a report",
      "sysmon", NULL, false, NULL },
    { "disks", "Disks", "See the disks and their partitions; partition, format, resize, check",
      "disk", NULL, false, NULL },
    { "imgview", "Photos", "Look at photos and pictures: zoom, rotate, slideshow, animated GIFs",
      "image", NULL, true, NULL },
    { "gfxdemo", "Graphics Demo", "Shapes, text and animation drawn by the gfx library",
      "shapes", NULL, true, NULL },
    { NULL, "Run...", "Start a program by typing its name", "run", NULL, false,
      run_dialog_open },
    { NULL, "About Kovalen", "Version, memory and screen", "info", NULL, false, about_open },
    { "settings", "Settings", "Appearance, wallpaper, users, date and time, storage and more",
      "settings", NULL, true, NULL },
    { "search", "Search", "Find any file or folder by name, as you type",
      "search", NULL, false, NULL },
    { "kondensar-app", "Kondensar", "Open, extract, test and create zip, tar, tar.gz and gz "
      "archives", "archive", NULL, false, NULL },
};
#define BUILTIN_COUNT ((int)(sizeof builtin_apps / sizeof builtin_apps[0]))

struct app apps[APPS_CATALOG_MAX];
int app_count;

/* ----------------------------------------------------- installed apps -- */

/*
 * The installed apps (security/apps.h): the kernel's list says which
 * there are; each one's app.conf (checked as strictly as at install,
 * appconf.h) gives its title, description and icon. An app whose
 * app.conf can't be read is left out. Looked at again every few seconds
 * (apps_reap): an app installed or removed meanwhile appears or goes.
 */
#define INSTALLED_MAX (APPS_CATALOG_MAX - BUILTIN_COUNT)
static struct installed {
    char name[40];
    char gen[24];
    char title[APPCONF_TITLE_MAX + 1];
    char description[APPCONF_DESC_MAX + 1];
    char icon_key[WM_ICON_MAX];         /* "@NAME", "app" or "terminal"    */
    char argument[48];                  /* "--app=NAME" for a command-line
                                         * app (opened in the Terminal)    */
    char icon_path[FILE_PATH_MAX];      /* its picture, or ""              */
} installed[INSTALLED_MAX];
static int installed_count;

static bool read_conf(const char *folder, struct appconf *conf)
{
    static char text[APPCONF_MAX + 1];
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/app.conf", folder);
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    long n = file_read(h, text, sizeof text);
    handle_close(h);
    return n >= 0 && (size_t)n <= APPCONF_MAX && appconf_parse(text, (size_t)n, conf, NULL, 0) == 0;
}

bool apps_refresh_installed(void)
{
    static struct security_app list[INSTALLED_MAX];
    long n = security_apps(list, INSTALLED_MAX);
    if (n < 0)
        n = 0;
    if (n > INSTALLED_MAX)
        n = INSTALLED_MAX;
    /* The same apps, the same installs: nothing to do. */
    bool same = n == installed_count;
    for (long i = 0; same && i < n; i++)
        same = strcmp(list[i].name, installed[i].name) == 0 &&
               strcmp(list[i].gen, installed[i].gen) == 0;
    if (same && app_count > 0)
        return false;
    int count = 0;
    for (long i = 0; i < n; i++) {
        struct appconf conf;
        if (!read_conf(list[i].path, &conf) || strcmp(conf.name, list[i].name) != 0)
            continue;
        struct installed *a = &installed[count++];
        snprintf(a->name, sizeof a->name, "%s", list[i].name);
        snprintf(a->gen, sizeof a->gen, "%s", list[i].gen);
        snprintf(a->title, sizeof a->title, "%s", conf.title);
        snprintf(a->description, sizeof a->description, "%s",
                 conf.description[0] ? conf.description : "An installed app");
        if (conf.icon[0] != '\0') {
            snprintf(a->icon_key, sizeof a->icon_key, "@%s", a->name);
            snprintf(a->icon_path, sizeof a->icon_path, "%s/%s", list[i].path, conf.icon);
        } else {
            snprintf(a->icon_key, sizeof a->icon_key, conf.terminal[0] ? "terminal" : "app");
            a->icon_path[0] = '\0';
        }
        if (conf.terminal[0] != '\0')
            snprintf(a->argument, sizeof a->argument, "--app=%s", a->name);
        else
            a->argument[0] = '\0';
    }
    /* (An app left out because of its app.conf is looked at again at the
     * next change of the list.) */
    installed_count = (int)n == count ? count : count;
    for (int i = 0; i < BUILTIN_COUNT; i++)
        apps[i] = builtin_apps[i];
    for (int i = 0; i < count; i++)
        apps[BUILTIN_COUNT + i] = installed[i].argument[0] == '\0'
            ? (struct app){ installed[i].name, installed[i].title, installed[i].description,
                            installed[i].icon_key, NULL, false, NULL }
            /* A command-line app: no window of its own, so the Terminal
             * opens and types its command (terminal --app=NAME). */
            : (struct app){ "terminal", installed[i].title, installed[i].description,
                            installed[i].icon_key, installed[i].argument, false, NULL };
    app_count = BUILTIN_COUNT + count;
    return true;
}

void apps_catalog_init(void)
{
    for (int i = 0; i < BUILTIN_COUNT; i++)
        apps[i] = builtin_apps[i];
    app_count = BUILTIN_COUNT;
    installed_count = -1;               /* (looked at now) */
    apps_refresh_installed();
}

/* The picture of the installed app `key` ("@NAME"), or NULL. */
static const char *installed_icon(const char *key)
{
    for (int i = 0; i < installed_count; i++)
        if (strcmp(installed[i].icon_key, key) == 0 && installed[i].icon_path[0])
            return installed[i].icon_path;
    return NULL;
}

/* ------------------------------------------------------------- icons -- */

#define MAX_ICONS 32

static struct icon icons[MAX_ICONS];
static int icon_count;

/*
 * Shrink src into dst (any sizes, dst smaller) by averaging: each new
 * pixel is the mean of a 4x4 grid of samples over the source pixels it
 * covers. Plain bilinear scaling only looks at 4 source pixels, so
 * shrinking 48 -> 16 would skip most of them and look ragged. Pixels are
 * premultiplied, so averaging them directly is correct, transparency
 * included.
 */
static void shrink(struct gfx_surface *dst, const struct gfx_surface *src)
{
    for (int32_t y = 0; y < dst->height; y++) {
        for (int32_t x = 0; x < dst->width; x++) {
            uint32_t sum[4] = { 0, 0, 0, 0 };
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    int32_t px = (int32_t)(((int64_t)x * 4 + sx) * src->width / (dst->width * 4));
                    int32_t py = (int32_t)(((int64_t)y * 4 + sy) * src->height / (dst->height * 4));
                    uint32_t p = src->pixels[py * src->stride + px];
                    for (int c = 0; c < 4; c++)
                        sum[c] += (p >> (c * 8)) & 0xFF;
                }
            }
            uint32_t out = 0;
            for (int c = 0; c < 4; c++)
                out |= ((sum[c] + 8) / 16) << (c * 8);
            dst->pixels[y * dst->stride + x] = out;
        }
    }
}

static bool valid_icon_name(const char *name)
{
    size_t n = 0;
    for (; name[n] != '\0'; n++) {
        char c = name[n];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return n > 0 && n < 32;
}

/* Load /res/NAME.bmp (or an installed app's picture, "@NAME") into the
 * three sizes. */
static bool load_icon(struct icon *icon, const char *name)
{
    char path[FILE_PATH_MAX];
    if (name[0] == '@') {
        const char *own = installed_icon(name);
        if (own == NULL)
            return false;
        snprintf(path, sizeof path, "%s", own);
    } else {
        snprintf(path, sizeof path, "/res/%s.bmp", name);
    }
    struct gfx_surface image;
    if (gfx_image_load(path, &image, NULL) < 0)
        return false;
    bool ok = image.width >= 16 && image.height >= 16 && image.width <= 256 &&
              image.height <= 256 &&
              gfx_surface_alloc(&icon->large, 48, 48) == 0 &&
              gfx_surface_alloc(&icon->medium, 32, 32) == 0 &&
              gfx_surface_alloc(&icon->small, 16, 16) == 0;
    if (ok) {
        if (image.width == 48 && image.height == 48)
            gfx_blit(&icon->large, 0, 0, &image, gfx_surface_rect(&image));
        else
            gfx_blit_scaled(&icon->large, gfx_surface_rect(&icon->large), &image,
                            gfx_surface_rect(&image), GFX_SCALE_SMOOTH);
        shrink(&icon->medium, &icon->large);
        shrink(&icon->small, &icon->large);
        strlcpy(icon->name, name, sizeof icon->name);
    } else {
        gfx_surface_free(&icon->large);
        gfx_surface_free(&icon->medium);
        gfx_surface_free(&icon->small);
    }
    gfx_surface_free(&image);
    return ok;
}

/* If even the generic icon is missing, a plain grey square stands in. */
static const struct icon *fallback_icon(void)
{
    static struct icon plain;
    static uint32_t large[48 * 48], medium[32 * 32], small[16 * 16];
    if (plain.large.pixels == NULL) {
        gfx_surface_init(&plain.large, large, 48, 48, 48);
        gfx_surface_init(&plain.medium, medium, 32, 32, 32);
        gfx_surface_init(&plain.small, small, 16, 16, 16);
        gfx_fill_round_rect(&plain.large, gfx_rect_make(6, 6, 36, 36), 5, gfx_rgb(120, 130, 150));
        gfx_fill_round_rect(&plain.medium, gfx_rect_make(4, 4, 24, 24), 4, gfx_rgb(120, 130, 150));
        gfx_fill_round_rect(&plain.small, gfx_rect_make(2, 2, 12, 12), 2, gfx_rgb(120, 130, 150));
    }
    return &plain;
}

const struct icon *icon_get(const char *name)
{
    if (name == NULL || (!valid_icon_name(name) && !(name[0] == '@' && valid_icon_name(name + 1))))
        name = "app";
    for (int i = 0; i < icon_count; i++)
        if (strcmp(icons[i].name, name) == 0)
            return &icons[i];
    if (icon_count < MAX_ICONS && load_icon(&icons[icon_count], name))
        return &icons[icon_count++];
    /* Missing or broken: use the generic one (and remember that, so we
     * don't try to load the file again and again). */
    const struct icon *generic = strcmp(name, "app") == 0 ? fallback_icon() : icon_get("app");
    if (icon_count < MAX_ICONS) {
        icons[icon_count] = *generic;   /* shares the pictures: never freed */
        strlcpy(icons[icon_count].name, name, sizeof icons[icon_count].name);
        return &icons[icon_count++];
    }
    return generic;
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
    /* As program_launch, with the words already apart: a file name with
     * spaces in it ("My notes.txt" on the desktop) stays one argument. */
    int app = -1;
    for (int i = 0; i < app_count; i++)
        if (apps[i].program != NULL && strcmp(apps[i].program, program) == 0) {
            app = i;
            break;
        }
    const char *slash = strrchr(program, '/');
    return start(program, argv, argc, app, slash != NULL ? slash + 1 : program);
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
