/*
 * default_apps_rules.c - the default apps' pure rules (default_apps_rules.h):
 * the types, their built-in programs and the stored choice, read as
 * hostile text. No system calls: the host test builds this file alone.
 */
#include "fileops/default_apps_rules.h"
#ifdef DEFAULT_APPS_HOST
#include <errno.h>
#include <stdio.h>
#include <string.h>
#else
#include "kovalen.h"
#endif

/* In the order Settings lists them. The built-in programs are what
 * opened each type before there was a choice (fileops' open_program_for
 * of December 2026), so a person who chooses nothing sees no change -
 * except app packages, which now open the install window rather than
 * Notepad (Files' "Install" did that already; Windows opens an .msix
 * with its installer the same way). */
static const struct default_type_info types[DT_COUNT] = {
    [DT_PICTURES]  = { "pictures", "Pictures", ".png, .jpg, .jpeg, .bmp, .gif",
                       "imgview", "Photos", NULL },
    [DT_MUSIC]     = { "music", "Music", ".mp3, .flac, .wav", "music", "Music", NULL },
    [DT_VIDEO]     = { "video", "Video", ".mkv, .mp4, .webm, .avi, .mov, .ts",
                       "video", "Video Player (an app to install)", NULL },
    [DT_TEXT]      = { "text", "Text files", ".txt, .md, .c, .json, .log, .conf, ...",
                       "notepad", "Notepad", NULL },
    [DT_DOCUMENTS] = { "documents", "Documents", ".docx, .doc, .odt, .rtf",
                       "notepad", "Notepad", NULL },
    [DT_PDF]       = { "pdf", "PDF files", ".pdf", "notepad", "Notepad", NULL },
    [DT_ARCHIVES]  = { "archives", "Archives", ".zip, .tar, .tar.gz, .tgz, .gz",
                       "kondensar-app", "Kondensar", NULL },
    [DT_PACKAGES]  = { "packages", "App packages", ".kapp",
                       "settings", "The app installer (Settings)", "--install-app" },
    [DT_OTHER]     = { "other", "Other files", "anything not listed above",
                       "notepad", "Notepad", NULL },
};

const struct default_type_info *default_type_info(enum default_type t)
{
    return (unsigned)t < DT_COUNT ? &types[t] : NULL;
}

enum default_type default_type_by_key(const char *key)
{
    if (key == NULL)
        return DT_COUNT;
    for (int t = 0; t < DT_COUNT; t++)
        if (strcmp(types[t].key, key) == 0)
            return (enum default_type)t;
    return DT_COUNT;
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* Does `name` end with `suffix` (lowercase), ignoring case, with
 * something before it? */
static bool ends_with(const char *name, const char *suffix)
{
    size_t n = strlen(name), s = strlen(suffix);
    if (n <= s)
        return false;
    for (size_t i = 0; i < s; i++)
        if (lower(name[n - s + i]) != suffix[i])
            return false;
    return true;
}

enum default_type default_type_by_name(const char *name)
{
    if (name == NULL)
        return DT_COUNT;
    /* An app package is "NAME.kapp" spelled so (fileops'
     * name_is_app_package: `install` wants it so). */
    size_t n = strlen(name);
    if (n > 5 && strcmp(name + n - 5, ".kapp") == 0)
        return DT_PACKAGES;
    /* fileops' name_is_archive (".tar.gz" ends in ".gz" too). */
    if (ends_with(name, ".zip") || ends_with(name, ".tar") || ends_with(name, ".tgz") ||
        ends_with(name, ".gz"))
        return DT_ARCHIVES;
    if (ends_with(name, ".pdf"))
        return DT_PDF;
    if (ends_with(name, ".docx") || ends_with(name, ".doc") || ends_with(name, ".odt") ||
        ends_with(name, ".rtf"))
        return DT_DOCUMENTS;
    return DT_COUNT;
}

bool default_name_ok(const char *name)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.' || name[0] == '-')
        return false;
    size_t n = 0;
    for (const char *p = name; *p != '\0'; p++, n++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
        if (!ok || n + 1 >= DEFAULT_APP_NAME_MAX)
            return false;
    }
    return true;
}

/* Is `path` the folder `top` or inside it (letters in either case)? */
static bool under_folder(const char *path, const char *top)
{
    size_t n = strlen(top);
    for (size_t i = 0; i < n; i++) {
        char c = path[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        char t = top[i];
        if (t >= 'A' && t <= 'Z')
            t = (char)(t - 'A' + 'a');
        if (c != t)
            return false;
    }
    return path[n] == '\0' || path[n] == '/';
}

const char *default_path_problem(const char *path)
{
    if (path == NULL || path[0] != '/')
        return "The program's place must be a full path, starting with /.";
    size_t n = strlen(path);
    if (n >= DEFAULT_APP_PATH_MAX)
        return "The program's path is too long.";
    if (n == 1 || path[n - 1] == '/')
        return "That is a folder, not a program.";
    for (const char *p = path; *p != '\0'; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7F)
            return "The program's path has a control character in it.";
    /* Each part: not empty, not "." or ".." (the path is the place, as
     * the chooser gave it: nothing to be resolved later). */
    for (const char *p = path + 1; *p != '\0';) {
        const char *end = strchr(p, '/');
        size_t len = end != NULL ? (size_t)(end - p) : strlen(p);
        if (len == 0 || (len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.'))
            return "The program's path has an empty, \".\" or \"..\" part.";
        if (end == NULL)
            break;
        p = end + 1;
    }
    /* Kovalen's own programs (/bin: the shell, rm ... beside the apps)
     * and the installed apps are chosen from the lists, by name, never
     * by their place: a text file is never opened by a shell (fresh
     * review). Letter case aside, as a disk may not keep it. */
    if (under_folder(path, "/bin") || under_folder(path, "/InstalledApps"))
        return "Kovalen's own programs and the installed apps are chosen from the list, "
               "not by their place.";
    return NULL;
}

static void builtin(struct default_choice *out)
{
    out->kind = DC_BUILTIN;
    out->value[0] = '\0';
}

int default_choice_parse(const char *text, struct default_choice *out)
{
    builtin(out);
    if (text == NULL || text[0] == '\0')
        return 0;
    const char *rest;
    enum default_choice_kind kind;
    if (strncmp(text, "bin:", 4) == 0) {
        kind = DC_SYSTEM;
        rest = text + 4;
    } else if (strncmp(text, "app:", 4) == 0) {
        kind = DC_APP;
        rest = text + 4;
    } else if (strncmp(text, "path:", 5) == 0) {
        kind = DC_PATH;
        rest = text + 5;
    } else {
        return -EINVAL;
    }
    bool ok = kind == DC_PATH ? default_path_problem(rest) == NULL : default_name_ok(rest);
    size_t n = strlen(rest);
    if (!ok || n >= sizeof out->value)
        return -EINVAL;
    out->kind = kind;
    memcpy(out->value, rest, n + 1);    /* checked: it fits */
    return 0;
}

int default_choice_format(const struct default_choice *c, char *out, size_t size)
{
    if (size > 0)
        out[0] = '\0';
    const char *prefix;
    switch (c->kind) {
    case DC_SYSTEM:
        prefix = "bin:";
        break;
    case DC_APP:
        prefix = "app:";
        break;
    case DC_PATH:
        prefix = "path:";
        break;
    default:
        return -EINVAL;                 /* the built-in is stored as nothing */
    }
    bool ok = c->kind == DC_PATH ? default_path_problem(c->value) == NULL
                                 : default_name_ok(c->value);
    if (!ok)
        return -EINVAL;
    int n = snprintf(out, size, "%s%s", prefix, c->value);
    if (n < 0 || (size_t)n >= size) {
        if (size > 0)
            out[0] = '\0';
        return -ENAMETOOLONG;
    }
    return 0;
}
