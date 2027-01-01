/*
 * default_apps.c - which program opens a file: the person's default
 * apps (fileops.h "THE DEFAULT APPS"; docs/SETTINGS.md "Default apps").
 *
 * The choice is read from the "defaultapps" settings domain each time a
 * file is opened (two small reads; opening a file is a person's act, not
 * a loop), so a change in Settings counts at once in Files, on the
 * desktop and in the Run box, with nothing to restart.
 *
 * A STORED CHOICE IS NOT TRUSTED. The file is the person's, but anything
 * running as the person could have written it, so each use checks it
 * again (default_app_check): a system program must be one of the
 * built-in apps, an app must be installed with a window, and a program
 * chosen by its place must still be a regular ELF file the person may
 * run, nobody else may change, and the kernel's trusted places allow.
 * The kernel decides in the end (it checks every start); these checks
 * give the person a clear reason and a working fallback instead of an
 * error.
 */
#include "fileops/fileops.h"
#include "settings.h"
#include "security.h"
#include "app_catalog.h"

enum default_type default_type_of(const char *path, enum item_kind kind)
{
    switch (kind) {
    case KIND_FOLDER:
    case KIND_PROGRAM:
    case KIND_SHORTCUT:
    case KIND_COUNT:
        return DT_COUNT;
    case KIND_IMAGE:
        return DT_PICTURES;
    case KIND_AUDIO:
        return DT_MUSIC;
    case KIND_VIDEO:
        return DT_VIDEO;
    case KIND_TEXT:
    case KIND_FILE:
        break;
    }
    enum default_type t = default_type_by_name(path_name(path));
    if (t != DT_COUNT)
        return t;
    return kind == KIND_TEXT ? DT_TEXT : DT_OTHER;
}

/* The self-tests' own folder for the domain (NULL: /config, the
 * person's). */
static char test_folder[DEFAULT_APP_PATH_MAX];

void default_apps_test_folder(const char *folder)
{
    strlcpy(test_folder, folder != NULL ? folder : "", sizeof test_folder);
}

static struct settings *open_domain(void)
{
    return test_folder[0] != '\0' ? settings_open_in(test_folder, DEFAULT_APPS_DOMAIN)
                                  : settings_open(DEFAULT_APPS_DOMAIN);
}

void default_app_read(enum default_type t, struct default_choice *out)
{
    const struct default_type_info *info = default_type_info(t);
    out->kind = DC_BUILTIN;
    out->value[0] = '\0';
    if (info == NULL)
        return;
    struct settings *s = open_domain();
    /* Not understood: the built-in (default_choice_parse sets it). */
    (void)default_choice_parse(settings_get_string(s, DEFAULT_APPS_SECTION, info->key, NULL),
                               out);
    settings_close(s);
}

/* Does the file start like an ELF program? (opens_as_program.) */
static bool starts_like_program(const char *path)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    char magic[4];
    long n = file_read(h, magic, sizeof magic);
    handle_close(h);
    return n == 4 && memcmp(magic, "\x7f" "ELF", 4) == 0;
}

static void say(char *why, size_t size, const char *text)
{
    if (why != NULL && size > 0)
        strlcpy(why, text, size);
}

/* Is `name` a built-in app's program (the Start menu's table)? */
static bool builtin_program(const char *name)
{
    const struct app_catalog_builtin *list;
    size_t n = app_catalog_builtins(&list);
    for (size_t i = 0; i < n; i++)
        if (list[i].program != NULL && strcmp(list[i].program, name) == 0)
            return true;
    return false;
}

/* The installed apps, as last looked at (cheap when nothing changed:
 * app_catalog_refresh reads the kernel's list and nothing else). Only
 * from one thread at a time: each program opens files from its UI. */
static struct app_catalog installed;
static bool installed_ready;

static const struct app_catalog_app *installed_app(const char *name)
{
    if (!installed_ready) {
        app_catalog_init(&installed);
        installed_ready = true;
    }
    (void)app_catalog_refresh(&installed);
    return app_catalog_find(&installed, name);
}

/* Every folder on the way to `path` ("/" aside): a real folder, not a
 * link, owned by the person or root and changeable by nobody else - so
 * only they or root could swap the program between this check and its
 * start (fresh review: the folders were not looked at). */
static int check_folders(const char *path, uint32_t uid, char *why, size_t size)
{
    char folder[DEFAULT_APP_PATH_MAX];
    size_t n = strlen(path);
    if (n >= sizeof folder) {
        say(why, size, "The program's path is too long.");
        return -ENAMETOOLONG;
    }
    for (size_t i = 1; i < n; i++) {
        if (path[i] != '/')
            continue;
        memcpy(folder, path, i);
        folder[i] = '\0';
        struct file_info fi;
        int err = file_lstat(folder, &fi);
        if (err < 0) {
            say(why, size, "A folder on the way to that program can't be looked at.");
            return err;
        }
        if (fi.type != FILE_TYPE_DIR) {
            say(why, size, "A folder on the way to that program is a link: choose the "
                           "program at its real place.");
            return -EINVAL;
        }
        if ((fi.uid != uid && fi.uid != 0) ||
            (fi.mode & (FILE_MODE_GROUP_W | FILE_MODE_OTHER_W)) != 0) {
            say(why, size, "Other accounts may change a folder on the way to that program, "
                           "so it isn't used to open your files.");
            return -EPERM;
        }
    }
    return 0;
}

static int check_place(const char *path, char *why, size_t size)
{
    const char *problem = default_path_problem(path);
    if (problem != NULL) {
        say(why, size, problem);
        return -EINVAL;
    }
    struct account_entry me;
    if (identity(&me) < 0) {
        say(why, size, "Who you are couldn't be found out.");
        return -EIO;
    }
    /* The file itself, not a link (a link's target is another place, one
     * the person didn't choose: /bin's shell, say). */
    struct file_info info;
    int err = file_lstat(path, &info);
    if (err < 0) {
        say(why, size, err == -ENOENT ? "There is no file at that place any more."
                                      : "The file at that place can't be looked at.");
        return err;
    }
    if (info.type == FILE_TYPE_LINK) {
        say(why, size, "That is a link: choose the program it leads to instead.");
        return -EINVAL;
    }
    if (info.type != FILE_TYPE_FILE) {
        say(why, size, "That is not a file.");
        return -EINVAL;
    }
    if (!starts_like_program(path)) {
        say(why, size, "That file is not a program Kovalen can run (it doesn't start like "
                       "an ELF program).");
        return -ENOEXEC;
    }
    /* Somebody else could put another program in its place. */
    if (info.uid != me.uid && info.uid != 0) {
        say(why, size, "That program belongs to another account, which could change it.");
        return -EPERM;
    }
    if ((info.mode & (FILE_MODE_GROUP_W | FILE_MODE_OTHER_W)) != 0) {
        say(why, size, "Other accounts may change that program, so it isn't used to open "
                       "your files.");
        return -EPERM;
    }
    uint32_t x = info.uid == me.uid ? FILE_MODE_OWNER_X : FILE_MODE_OTHER_X;
    if ((info.mode & x) == 0) {
        say(why, size, "You may not run that program.");
        return -EACCES;
    }
    /* Then the folders on the way (after the file's own checks, so the
     * answer names the file's problem first), then execution control. */
    err = check_folders(path, me.uid, why, size);
    if (err < 0)
        return err;
    err = security_check_exec(path);
    if (err < 0) {
        say(why, size, err == -EUNTRUSTED
                           ? "Programs in that folder may not run (Settings > Privacy & "
                             "Security, trusted places)."
                           : "The system couldn't say whether that program may run.");
        return err;
    }
    return 0;
}

int default_app_check(const struct default_choice *c, char *why, size_t why_size)
{
    say(why, why_size, "");
    switch (c->kind) {
    case DC_BUILTIN:
        return 0;
    case DC_SYSTEM:
        if (!default_name_ok(c->value) || !builtin_program(c->value)) {
            say(why, why_size, "That is not one of Kovalen's apps.");
            return -EINVAL;
        }
        return 0;
    case DC_APP: {
        if (!default_name_ok(c->value)) {
            say(why, why_size, "That is not an app's name.");
            return -EINVAL;
        }
        const struct app_catalog_app *a = installed_app(c->value);
        if (a == NULL) {
            say(why, why_size, "That app is not installed (or its app.conf can't be read).");
            return -ENOENT;
        }
        if (a->argument[0] != '\0') {
            say(why, why_size, "That app runs in the Terminal and can't open files from "
                               "here.");
            return -EINVAL;
        }
        return 0;
    }
    case DC_PATH:
        return check_place(c->value, why, why_size);
    }
    say(why, why_size, "That choice isn't understood.");
    return -EINVAL;
}

void default_app_command(enum default_type t, const struct default_choice *c,
                         struct open_command *out)
{
    const struct default_type_info *info = default_type_info(t);
    out->type = t;
    out->runs_itself = false;
    out->flag = NULL;
    if (info == NULL) {
        strlcpy(out->program, "notepad", sizeof out->program);
        return;
    }
    switch (c->kind) {
    case DC_SYSTEM:
    case DC_APP:
        /* An installed app's name never clashes with /bin's (apps_begin
         * refuses those), so the bare name starts it (proc/process.c). */
        strlcpy(out->program, c->value, sizeof out->program);
        break;
    case DC_PATH:
        strlcpy(out->program, c->value, sizeof out->program);
        break;
    case DC_BUILTIN:
    default:
        strlcpy(out->program, info->builtin, sizeof out->program);
        out->flag = info->builtin_flag;
        break;
    }
}

void default_choice_title(enum default_type t, const struct default_choice *c, char *out,
                          size_t size)
{
    const struct default_type_info *info = default_type_info(t);
    const char *title = info != NULL ? info->builtin_title : "Notepad";
    switch (c->kind) {
    case DC_SYSTEM: {
        const struct app_catalog_builtin *list;
        size_t n = app_catalog_builtins(&list);
        title = c->value;
        for (size_t i = 0; i < n; i++)
            if (list[i].program != NULL && strcmp(list[i].program, c->value) == 0)
                title = list[i].title;
        break;
    }
    case DC_APP: {
        /* its own title only where it can't pass for another name
         * (app_catalog_titled; K670), else its installed name */
        if (!installed_ready) {
            app_catalog_init(&installed);
            installed_ready = true;
        }
        (void)app_catalog_refresh(&installed);
        const char *own = app_catalog_titled(&installed, c->value);
        title = own != NULL ? own : c->value;
        break;
    }
    case DC_PATH:
        title = path_name(c->value);
        break;
    case DC_BUILTIN:
        break;
    }
    strlcpy(out, title, size);
}

bool opens_as_program(const char *path, enum item_kind kind)
{
    if (kind == KIND_PROGRAM)
        return true;
    /* A name that says what the file is decides (K1458): "holiday.jpg"
     * opens as a picture even if it holds a program - the picture app
     * then says it isn't one - so a download can't pass a program off as
     * a photo to run on a double-click. Only a file whose name gives no
     * type runs by its bytes (the kernel's exec checks still decide). */
    if (kind != KIND_FILE || default_type_of(path, kind) != DT_OTHER)
        return false;
    return starts_like_program(path);
}

void open_command_for(const char *path, enum item_kind kind, struct open_command *out)
{
    memset(out, 0, sizeof *out);
    if (opens_as_program(path, kind)) {
        strlcpy(out->program, path, sizeof out->program);
        out->runs_itself = true;
        out->type = DT_COUNT;
        return;
    }
    enum default_type t = default_type_of(path, kind);
    if (t == DT_COUNT)
        t = DT_OTHER;
    struct default_choice c;
    default_app_read(t, &c);
    if (default_app_check(&c, NULL, 0) < 0) {
        out->fell_back = true;
        c.kind = DC_BUILTIN;
        c.value[0] = '\0';
    }
    default_app_command(t, &c, out);
}

void open_program_for(const char *path, enum item_kind kind, char *out)
{
    struct open_command c;
    open_command_for(path, kind, &c);
    strlcpy(out, c.program, FILE_PATH_MAX);
}

int default_app_write(enum default_type t, const struct default_choice *c, char *why,
                      size_t why_size)
{
    const struct default_type_info *info = default_type_info(t);
    if (info == NULL) {
        say(why, why_size, "There is no such type of file.");
        return -EINVAL;
    }
    int err = default_app_check(c, why, why_size);
    if (err < 0)
        return err;
    struct settings *s = open_domain();
    if (s == NULL) {
        say(why, why_size, "The settings couldn't be opened.");
        return -ENOMEM;
    }
    char text[DEFAULT_APP_PATH_MAX + 8];
    if (c->kind == DC_BUILTIN) {
        err = settings_remove(s, DEFAULT_APPS_SECTION, info->key);
        if (err == -ENOENT)
            err = 0;                    /* nothing was stored */
    } else {
        err = default_choice_format(c, text, sizeof text);
        if (err == 0)
            err = settings_set_string(s, DEFAULT_APPS_SECTION, info->key, text);
    }
    if (err == 0)
        err = settings_save(s);
    if (err < 0)
        say(why, why_size, "The choice couldn't be saved.");
    settings_close(s);
    return err;
}

int default_apps_reset(void)
{
    struct settings *s = open_domain();
    if (s == NULL)
        return -ENOMEM;
    int err = 0;
    for (int t = 0; t < DT_COUNT && err == 0; t++) {
        err = settings_remove(s, DEFAULT_APPS_SECTION, default_type_info((enum default_type)t)->key);
        if (err == -ENOENT)
            err = 0;
    }
    if (err == 0)
        err = settings_save(s);
    settings_close(s);
    return err;
}
