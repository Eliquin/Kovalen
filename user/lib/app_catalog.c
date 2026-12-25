/*
 * app_catalog.c - the Applications list's names: the built-in apps, the
 * installed apps' app.conf, and how a program or a kernel subject is
 * named (app_catalog.h says what and why; K670, K681).
 */
#include "app_catalog.h"
#include "security.h"

static const struct app_catalog_builtin builtins[] = {
    { "files", "Files", "Browse, copy, move, rename and delete files and folders",
      "folder", true, NULL },
    { "notepad", "Notepad", "Write and edit plain text files", "notepad", true, NULL },
    { "paint", "Paint", "Draw and edit pictures (opens BMP, PNG, JPEG, GIF)",
      "paint", false, NULL },
    { "music", "Music", "Play MP3, FLAC and WAV songs; your music library by album and artist",
      "music", false, NULL },
    { "recorder", "Recorder", "Record from the microphone, play it back, keep and share recordings",
      "recorder", false, NULL },
    { "cameraapp", "Camera", "Turn the camera on or off and see its picture",
      "cameraapp", false, NULL },
    { "calc", "Calculator", "Add, subtract, multiply and divide, with memory and history",
      "calc", false, NULL },
    { "terminal", "Terminal", "The command line in a window: the shell, its commands and programs",
      "terminal", true, NULL },
    { "calendar", "Calendar", "Your events by month, week or day, with reminders",
      "calendar", false, NULL },
    { "taskmgr", "Task Manager", "See what is running and how busy each processor is; end a program",
      "taskmgr", false, NULL },
    { "sysmon", "System Monitor", "Every sensor with min, max and average; hardware, diagnostics, a report",
      "sysmon", false, NULL },
    { "disks", "Disks", "See the disks and their partitions; partition, format, resize, check",
      "disk", false, NULL },
    { "imgview", "Photos", "Look at photos and pictures: zoom, rotate, slideshow, animated GIFs",
      "image", true, NULL },
    { "gfxdemo", "Graphics Demo", "Shapes, text and animation drawn by the gfx library",
      "shapes", true, NULL },
    { NULL, "Run...", "Start a program by typing its name", "run", false, "run" },
    { NULL, "About Kovalen", "Version, memory and screen", "info", false, "about" },
    { "settings", "Settings", "Appearance, wallpaper, users, date and time, storage and more",
      "settings", true, NULL },
    { "search", "Search", "Find any file or folder by name, as you type", "search", false, NULL },
    { "kondensar-app", "Kondensar", "Open, extract, test and create zip, tar, tar.gz and gz "
      "archives", "archive", false, NULL },
};
#define BUILTIN_COUNT (sizeof builtins / sizeof builtins[0])

size_t app_catalog_builtins(const struct app_catalog_builtin **out)
{
    if (out != NULL)
        *out = builtins;
    return BUILTIN_COUNT;
}

void app_catalog_init(struct app_catalog *c)
{
    memset(c, 0, sizeof *c);
    c->seen_count = -1;
}

/* app.conf of the installed app in `folder` (the kernel's path), read
 * as outside input: at most APPCONF_MAX bytes, parsed strictly. */
static bool read_conf(const char *folder, struct appconf *conf)
{
    static char text[APPCONF_MAX + 1];
    char path[FILE_PATH_MAX];
    int w = snprintf(path, sizeof path, "%s/app.conf", folder);
    if (w < 0 || (size_t)w >= sizeof path)
        return false;
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    long n = file_read(h, text, sizeof text);       /* one byte more: too big? */
    handle_close(h);
    return n >= 0 && (size_t)n <= APPCONF_MAX &&
           appconf_parse(text, (size_t)n, conf, NULL, 0) == 0;
}

/* Fill `a` from a checked app.conf of the app `name` in `folder`. */
static void fill(struct app_catalog_app *a, const char *name, const char *gen,
                 const char *folder, const struct appconf *conf)
{
    memset(a, 0, sizeof *a);
    snprintf(a->name, sizeof a->name, "%s", name);
    snprintf(a->gen, sizeof a->gen, "%s", gen);
    snprintf(a->title, sizeof a->title, "%s", conf->title);
    snprintf(a->description, sizeof a->description, "%s",
             conf->description[0] ? conf->description : "An installed app");
    if (conf->icon[0] != '\0' && folder != NULL) {
        snprintf(a->icon_key, sizeof a->icon_key, "@%s", name);
        int w = snprintf(a->icon_path, sizeof a->icon_path, "%s/%s", folder, conf->icon);
        if (w < 0 || (size_t)w >= sizeof a->icon_path) {
            a->icon_path[0] = '\0';         /* no picture: the generic one */
            snprintf(a->icon_key, sizeof a->icon_key, conf->terminal[0] ? "terminal" : "app");
        }
    } else {
        snprintf(a->icon_key, sizeof a->icon_key, conf->terminal[0] ? "terminal" : "app");
    }
    if (conf->terminal[0] != '\0')
        snprintf(a->argument, sizeof a->argument, "--app=%s", name);
}

bool app_catalog_refresh(struct app_catalog *c)
{
    static struct security_app list[APP_CATALOG_INSTALLED_MAX];
    long n = security_apps(list, APP_CATALOG_INSTALLED_MAX);
    if (n < 0)
        n = 0;                              /* no list (no apps volume): none */
    if (n > APP_CATALOG_INSTALLED_MAX)
        n = APP_CATALOG_INSTALLED_MAX;
    for (long i = 0; i < n; i++) {           /* the kernel's copy: still, end them */
        list[i].name[sizeof list[i].name - 1] = '\0';
        list[i].gen[sizeof list[i].gen - 1] = '\0';
        list[i].path[sizeof list[i].path - 1] = '\0';
    }
    /* The same apps, the same installs: nothing to read. */
    bool same = n == c->seen_count;
    for (long i = 0; same && i < n; i++)
        same = strcmp(list[i].name, c->seen_name[i]) == 0 &&
               strcmp(list[i].gen, c->seen_gen[i]) == 0;
    if (same)
        return false;
    int count = 0;
    for (long i = 0; i < n; i++) {
        snprintf(c->seen_name[i], sizeof c->seen_name[i], "%s", list[i].name);
        snprintf(c->seen_gen[i], sizeof c->seen_gen[i], "%s", list[i].gen);
        struct appconf conf;
        /* A broken app.conf, or one naming another app: left out (named
         * by its installed name), looked at again at the next change. */
        if (!read_conf(list[i].path, &conf) || strcmp(conf.name, list[i].name) != 0)
            continue;
        fill(&c->apps[count++], list[i].name, list[i].gen, list[i].path, &conf);
    }
    c->count = count;
    c->seen_count = (int)n;
    return true;
}

bool app_catalog_add_test(struct app_catalog *c, const char *name, const char *title)
{
    if (c->count >= APP_CATALOG_INSTALLED_MAX || !appconf_name_ok(name))
        return false;
    if (title == NULL)
        return true;                        /* an unreadable app.conf: left out */
    struct appconf conf;
    memset(&conf, 0, sizeof conf);
    snprintf(conf.name, sizeof conf.name, "%s", name);
    snprintf(conf.title, sizeof conf.title, "%s", title);
    fill(&c->apps[c->count++], name, "0000000000000000", NULL, &conf);
    return true;
}

const struct app_catalog_app *app_catalog_find(const struct app_catalog *c, const char *name)
{
    for (int i = 0; c != NULL && i < c->count; i++)
        if (strcmp(c->apps[i].name, name) == 0)
            return &c->apps[i];
    return NULL;
}

const char *app_catalog_program_name(const struct app_catalog *c, const char *program,
                                     const char **icon)
{
    /* As the flyout always did: the entry that starts this very program
     * (a command-line app starts the Terminal: never that). */
    for (size_t i = 0; i < BUILTIN_COUNT; i++)
        if (builtins[i].program != NULL && strcmp(builtins[i].program, program) == 0) {
            *icon = builtins[i].icon;
            return builtins[i].title;
        }
    const struct app_catalog_app *a = app_catalog_find(c, program);
    if (a != NULL && a->argument[0] == '\0') {
        *icon = a->icon_key;
        return a->title;
    }
    *icon = program;
    return program;
}

/* `s` without the spaces around it: [*start, *start + *len). */
static void trimmed(const char *s, const char **start, size_t *len)
{
    while (*s == ' ' || *s == '\t')
        s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
        n--;
    *start = s;
    *len = n;
}

static char lower(char ch)
{
    return ch >= 'A' && ch <= 'Z' ? (char)(ch - 'A' + 'a') : ch;
}

/* The same title, trimmed and without case (ASCII: titles are what
 * appconf allows, and a lookalike beyond ASCII still shows the verified
 * line below the headline). */
static bool same_title(const char *a, const char *b)
{
    const char *sa, *sb;
    size_t na, nb;
    trimmed(a, &sa, &na);
    trimmed(b, &sb, &nb);
    if (na != nb)
        return false;
    for (size_t i = 0; i < na; i++)
        if (lower(sa[i]) != lower(sb[i]))
            return false;
    return true;
}

/* May installed app `a` be named by its title? Not when the title is
 * empty, a built-in app's, or another installed app's (option B). */
static bool title_is_its_own(const struct app_catalog *c, const struct app_catalog_app *a)
{
    const char *s;
    size_t n;
    trimmed(a->title, &s, &n);
    if (n == 0)
        return false;
    for (size_t i = 0; i < BUILTIN_COUNT; i++)
        if (same_title(builtins[i].title, a->title))
            return false;
    for (int i = 0; i < c->count; i++)
        if (&c->apps[i] != a && same_title(c->apps[i].title, a->title))
            return false;
    return true;
}

void app_catalog_subject_name(const struct app_catalog *c, const char *subject, char *out,
                              size_t size)
{
    if (size == 0)
        return;
    const char *name = subject;
    if (strncmp(subject, "bin:", 4) == 0) {
        name = subject + 4;
        for (size_t i = 0; i < BUILTIN_COUNT; i++)
            if (builtins[i].program != NULL && strcmp(builtins[i].program, name) == 0) {
                name = builtins[i].title;
                break;
            }
    } else if (strncmp(subject, "app:", 4) == 0) {
        name = subject + 4;
        const struct app_catalog_app *a = app_catalog_find(c, name);
        if (a != NULL && title_is_its_own(c, a)) {
            const char *s;
            size_t n;
            trimmed(a->title, &s, &n);
            snprintf(out, size, "%.*s", (int)n, s);
            return;
        }
    } else if (strncmp(subject, "path:", 5) == 0) {
        const char *slash = strrchr(subject + 5, '/');
        name = slash != NULL && slash[1] != '\0' ? slash + 1 : subject + 5;
    }
    snprintf(out, size, "%s", name[0] != '\0' ? name : "A program");
}
