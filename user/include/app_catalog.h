/*
 * app_catalog.h - what the person calls each app, and its picture: the
 * Applications list's names and icons, shared by everything that shows
 * an app (K670, K681).
 *
 * The desktop's Start menu, the panel's sound flyout, Settings > Sound,
 * the microphone and camera question windows (portalk) and the indicator
 * (the desktop's pill) all name an app the same way, from here:
 *
 *   THE BUILT-IN APPS: a fixed table (app_catalog_builtins), in the Start
 *   menu's order - the program in /bin, its title ("Calculator"), the
 *   Start menu's description, its icon (/res/ICON.bmp) and whether the
 *   taskbar pins it. Two entries are the desktop's own windows (Run...,
 *   About Kovalen): no program, an `own` key the desktop maps to them.
 *   One has both (the Virtual Keyboard): the desktop starts its program
 *   its own way (`own` "vkeyboard": WM_KEYBOARD_START's rules, vkeys.c).
 *
 *   THE INSTALLED APPS: the kernel's list of installed apps
 *   (SECURITY_APP_LIST, security/apps.h) says which there are; each one's
 *   app.conf (in its root-owned, read-only folder, covered by the
 *   manifest hash the kernel checks at every start) gives its title,
 *   description and icon. app.conf is outside input all the same: read
 *   at most APPCONF_MAX bytes, parsed strictly (appconf.h), its name
 *   matching the list's; an app whose app.conf is missing, too big or
 *   broken is left out of the menus and named by its installed name.
 *
 * NAMING A SUBJECT (K670; the owner chose option B, 25 December 2026)
 * The kernel identifies a program by a subject it checked ("app:NAME",
 * "bin:NAME", "path:/..."; security/device_access.h). Its headline name
 * (app_catalog_subject_name):
 *   bin:NAME   the built-in app's title for program NAME ("Recorder"),
 *              else NAME;
 *   app:NAME   the installed app's title - unless that title LOOKS like
 *              another name (app_names.c: compared as a visible skeleton -
 *              characters the fonts draw as nothing dropped, spaces
 *              collapsed, case folded, Greek and Cyrillic look-alikes as
 *              Latin, and Latin look-alikes as one letter - I l 1 | as l,
 *              0 as o, rn as m, vv as w, cl as d; audit 14): a built-in
 *              app's title or program,
 *              another installed app's title or installed name, a program
 *              of the system's own in /bin ("portalk"), or a word for the
 *              system ("kernel", "A program", "Kovalen", "system", "root",
 *              "administrator", "Kovalen Security"...). An app titled
 *              "Camera" must not pass for the system's Camera. Then NAME,
 *              as when its app.conf is missing or broken;
 *   path:/a/b  the last part ("b").
 * What decides stays the kernel's subject: the question window keeps its
 * verified line ("The installed app "NAME""), and the answer is stored by
 * subject. A title only names.
 *
 * NAMING A PROGRAM (K681): app_catalog_program_name gives what the flyout
 * and Settings > Sound show for a program by its program name: the
 * built-in or installed (window) app that starts that program, its title
 * and icon (an installed app's title only as NAMING A SUBJECT allows it,
 * else its installed name; audit 14); else the program's own name and an
 * icon of that name.
 *
 * Everything but app_catalog_refresh and app_icon_get is pure: the
 * tests feed a catalog of their own (app_catalog_add_test). Where a
 * catalog is asked for, NULL means "no installed apps" (built-in ones
 * only).
 */
#ifndef APP_CATALOG_H
#define APP_CATALOG_H

#include <stdbool.h>
#include <stddef.h>
#include "appconf.h"
#include "abi/security.h"
#include "gfx/gfx.h"
#include "gfx/system.h"
#include "wm/protocol.h"

/* One built-in entry. */
/* Where the desktop's Open > menu lists an app (the owner's choice, 25
 * December 2026): the same numbers as app.conf's `category` line. */
enum app_category {
    APP_CATEGORY_ACCESSORIES = APPCONF_CATEGORY_ACCESSORIES,
    APP_CATEGORY_SYSTEM      = APPCONF_CATEGORY_SYSTEM,
    APP_CATEGORY_MEDIA       = APPCONF_CATEGORY_MEDIA,
    APP_CATEGORY_OFFICE      = APPCONF_CATEGORY_OFFICE,
    APP_CATEGORY_GAMES       = APPCONF_CATEGORY_GAMES,
    APP_CATEGORY_COUNT       = APPCONF_CATEGORY_COUNT
};
/* The category's name as menus show it ("System", "Media", ...), or NULL. */
const char *app_category_title(enum app_category c);

struct app_catalog_builtin {
    const char *program;            /* in /bin; NULL for the desktop's own */
    const char *title;              /* shown to the person                 */
    const char *description;        /* the Start menu's tooltip            */
    const char *icon;               /* /res/ICON.bmp                       */
    bool        pinned;             /* on the taskbar even when closed     */
    const char *own;                /* "run", "about", "vkeyboard": the desktop's own
                                     * window; NULL for a program          */
    uint8_t     category;           /* enum app_category                   */
};

/* The built-in table, in the Start menu's order; its length, at most
 * APP_CATALOG_BUILTIN_MAX (app_catalog.c checks it when built): the
 * desktop's catalog holds every built-in and every installed app. */
#define APP_CATALOG_BUILTIN_MAX 48
size_t app_catalog_builtins(const struct app_catalog_builtin **out);

/* The installed apps the kernel's list can hold (abi/security.h; K224:
 * 32 before). */
#define APP_CATALOG_INSTALLED_MAX SECURITY_APPS_MAX

struct app_catalog_app {
    char name[APPCONF_NAME_MAX + 1];            /* its folder: the identity */
    char gen[24];                               /* which install            */
    char title[APPCONF_TITLE_MAX + 1];          /* app.conf's (or the name) */
    char description[APPCONF_DESC_MAX + 1];
    char icon_key[WM_ICON_MAX];                 /* "@NAME", "app", "terminal" */
    char icon_path[FILE_PATH_MAX];              /* its picture, or ""       */
    uint8_t category;                           /* app.conf's: enum app_category */
    char argument[48];                          /* "--app=NAME" for a
                                                 * command-line app (opened
                                                 * in the Terminal), or ""  */
};

struct app_catalog {
    /* The installed apps whose app.conf was read and checked. */
    struct app_catalog_app apps[APP_CATALOG_INSTALLED_MAX];
    int                    count;
    /* The kernel's list as last seen (names and installs), to tell a
     * change: an app whose app.conf failed is in here, not in apps[]. */
    char                   seen_name[APP_CATALOG_INSTALLED_MAX][40];
    char                   seen_gen[APP_CATALOG_INSTALLED_MAX][24];
    int                    seen_count;          /* -1: never looked     */
};

/* An empty catalog (no installed app; never looked). */
void app_catalog_init(struct app_catalog *c);

/* Look at the kernel's list of installed apps again; read the app.conf
 * of each new or reinstalled one. true if anything changed. A failed
 * list call counts as no installed apps (without the apps volume there
 * are none). Not reentrant: it uses static buffers (the list, one
 * app.conf's text), so call it from one thread only. */
bool app_catalog_refresh(struct app_catalog *c);

/* For the tests: add an installed app as if its app.conf said `title`
 * (NULL: as if it had none that could be read - left out). false when
 * full. */
bool app_catalog_add_test(struct app_catalog *c, const char *name, const char *title);
/* The same, with its install and its picture's path (the icon tests). */
bool app_catalog_add_test_icon(struct app_catalog *c, const char *name, const char *title,
                               const char *gen, const char *icon_path);

/* The installed app called `name` (its app.conf read), or NULL. */
const struct app_catalog_app *app_catalog_find(const struct app_catalog *c, const char *name);

/* What the flyout and Settings > Sound call program `program`, and the
 * name of its icon (for app_icon_get); never NULL. */
const char *app_catalog_program_name(const struct app_catalog *c, const char *program,
                                     const char **icon);

/* Installed app `name`'s title if it may be named by it (above), else
 * NULL (no such app, or a title that looks like another name). */
const char *app_catalog_titled(const struct app_catalog *c, const char *name);

/* The headline name for a kernel subject (above) into out[size]; always
 * ended. "A program" for an empty subject. */
void app_catalog_subject_name(const struct app_catalog *c, const char *subject, char *out,
                              size_t size);

/* ---------------------------------------------------------------- icons */

/* An icon in the three sizes the desktop uses. */
struct app_icon {
    char               name[WM_ICON_MAX];
    char               gen[24];         /* an installed app's install, or "" */
    struct gfx_surface large;           /* 48: desktop, Start menu user    */
    struct gfx_surface medium;          /* 32: taskbar, Start menu rows    */
    struct gfx_surface small;           /* 16: title bars, lists, flyout   */
};

/* The icon called `name`: /res/NAME.bmp, or an installed app's own
 * picture ("@NAME", its path from `c`; NULL: none). One entry per name,
 * never freed, so a pointer a window keeps stays good for the program's
 * life; a reinstalled app's new picture is loaded into the same entry
 * (the old pictures freed). At most APP_ICONS_LOADED_MAX entries hold
 * pictures: the least recently asked-for one gives its pictures back and
 * shows the generic picture until asked for again. So a picture (its
 * gfx_surface) is good until APP_ICONS_LOADED_MAX more calls; keep the
 * struct app_icon pointer, not the surface, across frames. Files over
 * 1 MiB and pictures over 256 x 256 are not even decoded. A missing or
 * broken one is the generic program icon (and takes no entry), and
 * without that a plain grey square: never NULL. Not thread-safe (each
 * program calls it from its UI thread). */
#define APP_ICONS_LOADED_MAX 192
const struct app_icon *app_icon_get(const struct app_catalog *c, const char *name);
/* For the tests: is the icon `name` of install `gen` ("" for /res) kept? */
bool app_icon_cached_test(const char *name, const char *gen);
/* For the tests: how many entries there are, and how many hold pictures. */
void app_icon_stats_test(int *entries, int *loaded);

#endif
