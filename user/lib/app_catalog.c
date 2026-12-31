/*
 * app_catalog.c - the Applications list's names: the built-in apps, the
 * installed apps' app.conf, and how a program or a kernel subject is
 * named (app_catalog.h says what and why; K670, K681). Naming a kernel
 * subject is in app_names.c: it needs the fonts, which a console program
 * that only wants the table (the `startup` command) shouldn't carry.
 */
#include "app_catalog.h"
#include "security.h"

static const struct app_catalog_builtin builtins[] = {
    { "files", "Files", "Browse, copy, move, rename and delete files and folders",
      "folder", true, NULL, APP_CATEGORY_SYSTEM },
    { "notepad", "Notepad", "Write and edit plain text files", "notepad", true, NULL, APP_CATEGORY_OFFICE },
    { "paint", "Paint", "Draw and edit pictures (opens BMP, PNG, JPEG, GIF)",
      "paint", false, NULL, APP_CATEGORY_MEDIA },
    { "music", "Music", "Play MP3, FLAC and WAV songs; your music library by album and artist",
      "music", false, NULL, APP_CATEGORY_MEDIA },
    { "recorder", "Recorder", "Record from the microphone, play it back, keep and share recordings",
      "recorder", false, NULL, APP_CATEGORY_MEDIA },
    { "cameraapp", "Camera", "Turn the camera on or off and see its picture",
      "cameraapp", false, NULL, APP_CATEGORY_MEDIA },
    { "vkeyboard", "Virtual Keyboard", "Type with the mouse or by touch: a keyboard on the "
      "screen that types into the window you were using", "vkeyboard", false, "vkeyboard", APP_CATEGORY_ACCESSORIES },
    { "magnifier", "Magnifier", "A lens that follows the pointer and shows what is under it "
      "larger, up to 32 times", "magnifier", false, NULL, APP_CATEGORY_ACCESSORIES },
    { "snip", "Snip", "Take a picture of a part of the screen, then copy it or save it "
      "(Super+Shift+S)", "snip", false, NULL, APP_CATEGORY_ACCESSORIES },
    { "calc", "Calculator", "Add, subtract, multiply and divide, with memory and history",
      "calc", false, NULL, APP_CATEGORY_OFFICE },
    { "kcalc", "KCalculator", "A scientific calculator: functions, complex numbers, constants, "
      "units, statistics, integrals and equations", "kcalc", false, NULL, APP_CATEGORY_OFFICE },
    { "terminal", "Terminal", "The command line in a window: the shell, its commands and programs",
      "terminal", true, NULL, APP_CATEGORY_SYSTEM },
    { "calendar", "Calendar", "Your events by month, week or day, with reminders",
      "calendar", false, NULL, APP_CATEGORY_OFFICE },
    { "taskmgr", "Task Manager", "See what is running and how busy each processor is; end a program",
      "taskmgr", false, NULL, APP_CATEGORY_SYSTEM },
    { "sysmon", "System Monitor", "Every sensor with min, max and average; hardware, diagnostics, a report",
      "sysmon", false, NULL, APP_CATEGORY_SYSTEM },
    { "disks", "Disks", "See the disks and their partitions; partition, format, resize, check",
      "disk", false, NULL, APP_CATEGORY_SYSTEM },
    { "imgview", "Photos", "Look at photos and pictures: zoom, rotate, slideshow, animated GIFs",
      "image", true, NULL, APP_CATEGORY_MEDIA },
    { "gfxdemo", "Graphics Demo", "Shapes, text and animation drawn by the gfx library",
      "shapes", true, NULL, APP_CATEGORY_ACCESSORIES },
    { NULL, "Run...", "Start a program by typing its name", "run", false, "run", APP_CATEGORY_SYSTEM },
    { NULL, "About Kovalen", "Version, memory and screen", "info", false, "about", APP_CATEGORY_SYSTEM },
    { "settings", "Settings", "Appearance, wallpaper, users, date and time, storage and more",
      "settings", true, NULL, APP_CATEGORY_SYSTEM },
    { "search", "Search", "Find any file or folder by name, as you type", "search", false, NULL, APP_CATEGORY_SYSTEM },
    { "kondensar-app", "Kondensar", "Open, extract, test and create zip, tar, tar.gz and gz "
      "archives", "archive", false, NULL, APP_CATEGORY_ACCESSORIES },
    { "transfers", "Transfers", "Copies, moves and deletes: pause, cancel, skip or stop a file, "
      "and what is done", "transfers", false, NULL, APP_CATEGORY_SYSTEM },
};
#define BUILTIN_COUNT (sizeof builtins / sizeof builtins[0])
_Static_assert(BUILTIN_COUNT <= APP_CATALOG_BUILTIN_MAX, "the desktop's catalog holds them all");

const char *app_category_title(enum app_category c)
{
    switch (c) {
    case APP_CATEGORY_SYSTEM:      return "System";
    case APP_CATEGORY_MEDIA:       return "Media";
    case APP_CATEGORY_OFFICE:      return "Office";
    case APP_CATEGORY_ACCESSORIES: return "Accessories";
    case APP_CATEGORY_GAMES:       return "Games";
    default:                       return NULL;
    }
}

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
    a->category = conf->category < APP_CATEGORY_COUNT ? (uint8_t)conf->category
                                                      : APP_CATEGORY_ACCESSORIES;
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

bool app_catalog_add_test_icon(struct app_catalog *c, const char *name, const char *title,
                               const char *gen, const char *icon_path)
{
    if (!app_catalog_add_test(c, name, title) || title == NULL)
        return false;
    struct app_catalog_app *a = &c->apps[c->count - 1];
    snprintf(a->gen, sizeof a->gen, "%s", gen);
    snprintf(a->icon_key, sizeof a->icon_key, "@%s", name);
    snprintf(a->icon_path, sizeof a->icon_path, "%s", icon_path);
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
        /* Named as everywhere else (K670, audit 14): by its title only
         * when that can't pass for another name - an installed app titled
         * "Music" would be a second "Music" in the volume list - else by
         * its installed name. */
        const char *title = app_catalog_titled(c, a->name);
        return title != NULL ? title : a->name;
    }
    *icon = program;
    return program;
}
