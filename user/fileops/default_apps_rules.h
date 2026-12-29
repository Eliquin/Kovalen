/*
 * default_apps_rules.h - the default apps' rules, without the file
 * system: which TYPE a file is for "open it with...", what each type
 * opens with when the person chose nothing, and the stored CHOICE read
 * back as hostile text. Pure C with no system calls, so the host test
 * builds it as it is (tests/host/default_apps_test.c). The rest - reading
 * the setting, checking a program on the disk, starting it - is
 * default_apps.c; the whole design is docs/SETTINGS.md "Default apps".
 *
 * THE TYPES are the kinds of file Kovalen already tells apart (fileops'
 * kind_for, name_is_archive, name_is_app_package) plus documents and
 * PDFs by their names. Web links and e-mail links are not types here:
 * nothing on Kovalen opens a link yet (no browser, no mail app; PLAN.md
 * K-row), and a setting nothing reads would be a fake.
 *
 * A CHOICE is stored as text in the "defaultapps" settings domain,
 * [open] TYPE = "...":
 *   bin:NAME     a program of the system (/bin/NAME)
 *   app:NAME     an installed app (its window program)
 *   path:/A/B    a program the person chose by its place on the disk
 * Missing, empty or not understood: the type's built-in program.
 */
#ifndef FILEOPS_DEFAULT_APPS_RULES_H
#define FILEOPS_DEFAULT_APPS_RULES_H

#include <stdbool.h>
#include <stddef.h>

#define DEFAULT_APPS_DOMAIN   "defaultapps"
#define DEFAULT_APPS_SECTION  "open"
#define DEFAULT_APP_PATH_MAX  256       /* FILE_PATH_MAX, with its NUL     */
#define DEFAULT_APP_NAME_MAX  32        /* a program's or an app's name    */

enum default_type {
    DT_PICTURES,
    DT_MUSIC,
    DT_VIDEO,
    DT_TEXT,
    DT_DOCUMENTS,
    DT_PDF,
    DT_ARCHIVES,
    DT_PACKAGES,
    DT_OTHER,
    DT_COUNT                            /* also: not a type (a folder, a program) */
};

struct default_type_info {
    const char *key;                    /* "pictures": the setting's key   */
    const char *title;                  /* "Pictures"                       */
    const char *examples;               /* ".png, .jpg, .bmp, .gif ..."     */
    const char *builtin;                /* the program in /bin (or the installed
                                           app of that name, "video")       */
    const char *builtin_title;          /* "Photos"                         */
    const char *builtin_flag;           /* an option before the file
                                           ("--install-app"), or NULL       */
};
const struct default_type_info *default_type_info(enum default_type t);
/* The type whose key is `key`, or DT_COUNT. */
enum default_type default_type_by_key(const char *key);

/* The type a file's NAME alone decides (archives, app packages, PDFs,
 * documents), or DT_COUNT: then its kind decides (default_apps.c). */
enum default_type default_type_by_name(const char *name);

enum default_choice_kind {
    DC_BUILTIN,                         /* nothing chosen: the built-in one */
    DC_SYSTEM,                          /* bin:NAME                         */
    DC_APP,                             /* app:NAME                         */
    DC_PATH,                            /* path:/A/B                        */
};
struct default_choice {
    enum default_choice_kind kind;
    char value[DEFAULT_APP_PATH_MAX];   /* the NAME or the path; "" built-in */
};

/* Read a stored choice (hostile: a hand-edited file, another program).
 * 0, or -EINVAL (and *out the built-in) for anything not exactly one of
 * the forms above with a valid name or path. NULL or "" is the built-in
 * (0). */
int  default_choice_parse(const char *text, struct default_choice *out);
/* The stored text of a choice: 0, or -EINVAL (a bad name or path, or the
 * built-in, which is stored as nothing), -ENAMETOOLONG. */
int  default_choice_format(const struct default_choice *c, char *out, size_t size);

/* A program's or an app's name as kept: 1-31 of a-z A-Z 0-9 . _ -, not
 * starting with '.' or '-'. */
bool default_name_ok(const char *name);
/* Why `path` can't be stored as a program's place, before the disk is
 * asked (NULL: it can): not absolute, too long, an empty, "." or ".."
 * part, a control character, a '/' at the end, or a place in /bin or
 * /InstalledApps (those are chosen from the lists, by name). */
const char *default_path_problem(const char *path);

#endif
