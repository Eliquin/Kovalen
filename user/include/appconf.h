/*
 * appconf.h - app.conf, the one file every installed app has at the top
 * of its folder (/InstalledApps/NAME/app.conf; PLAN.md "After Stage F",
 * item 2). It says what the app is called and which file is its program:
 *
 *   # Comments: whole lines starting with '#'.
 *   name        = hello-window       the folder's name (required): 1-32
 *                                    of a-z 0-9 - _, starting with a
 *                                    letter or digit
 *   version     = 1.0                (required) 1-32 printable characters
 *   program     = hello-window       (required) its path in the folder:
 *                                    parts of A-Z a-z 0-9 . _ -, not
 *                                    starting with '.', at most 4 parts
 *   title       = Hello Window       what menus show (optional; the name)
 *   icon        = icon.png           (optional) a .bmp or .png in the folder
 *   description = Says hello in a window      (optional, <= 200 bytes)
 *   terminal    = tcc -v             (optional) a command-line program:
 *                                    menus open it in the Terminal, which
 *                                    types this line into its shell. Its
 *                                    first word is the app's name; then only
 *                                    A-Z a-z 0-9 space . _ - = / : , +
 *                                    (<= 64 bytes, nothing the shell or
 *                                    a quote could read differently)
 *   requires    = 1                  (optional; 1 if not given) the app
 *                                    interface it was built for
 *                                    (docs/APPS-SDK.md section 1): the
 *                                    installer refuses an app for an
 *                                    interface this system does not run,
 *                                    and one whose program's Kovalen mark
 *                                    says a newer one than this line
 *   selftest    = video --selftest   (optional) the app's own check: the
 *                                    same rules as terminal. Kovalen's
 *                                    tests run it, installed, on the
 *                                    desktop; it passes with exit code 0
 *                                    (docs/APPS-SDK.md section 3)
 *   network     = yes                (optional) yes: the app uses the
 *                                    network; no: it never does, and the
 *                                    kernel refuses it (and every program
 *                                    it starts) IP sockets and pings
 *                                    with -EACCES. Not given: it keeps
 *                                    the network for now, and the kernel
 *                                    log says it should say (docs/APPS-
 *                                    SDK.md section 2, G7). The kernel
 *                                    reads this line itself
 *                                    (security/apps.h, THE NETWORK LINE)
 *   category    = media              (optional) where menus list the app
 *                                    (the desktop's Open > menu): system,
 *                                    media, office, accessories or games.
 *                                    Not given: accessories
 *
 * The look of the settings files (settings.h: `key = value`, a value may
 * be in double quotes with \" and \\), but STRICT, as the list of
 * installed apps is: an unknown key, a key twice, a line that is not
 * `key = value`, a control character, a '\r', a title or description that
 * is not UTF-8 or has an invisible character, a missing required key, a
 * file over APPCONF_MAX bytes - the whole file is refused, with the line
 * and the reason in `why`. What a package says is checked before anything
 * of it is unpacked (user/programs/kondensar/install.c), and again by
 * whoever reads it later (the desktop's app list).
 *
 * Pure C, no system calls: the host fuzzer builds it as it is
 * (tools/fuzz/net/fuzz_appconf.c).
 */
#ifndef APPCONF_H
#define APPCONF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define APPCONF_MAX          4096
#define APPCONF_NAME_MAX     32
#define APPCONF_VERSION_MAX  32
#define APPCONF_PROGRAM_MAX  127
#define APPCONF_TITLE_MAX    48
#define APPCONF_ICON_MAX     127
#define APPCONF_DESC_MAX     200
#define APPCONF_TERMINAL_MAX 64
#define APPCONF_SELFTEST_MAX 64
#define APPCONF_REQUIRES_MAX 9999       /* a sane bound, not a version */
/* `network`: the same numbers as the kernel's enum apps_network. */
#define APPCONF_NETWORK_UNDECLARED 0
#define APPCONF_NETWORK_YES        1
#define APPCONF_NETWORK_NO         2

/* `category`: where the desktop's Open > menu lists the app. The same
 * numbers as app_catalog.h's enum app_category. */
#define APPCONF_CATEGORY_ACCESSORIES 0  /* also: not given */
#define APPCONF_CATEGORY_SYSTEM      1
#define APPCONF_CATEGORY_MEDIA       2
#define APPCONF_CATEGORY_OFFICE      3
#define APPCONF_CATEGORY_GAMES       4
#define APPCONF_CATEGORY_COUNT       5

struct appconf {
    char name[APPCONF_NAME_MAX + 1];
    char version[APPCONF_VERSION_MAX + 1];
    char program[APPCONF_PROGRAM_MAX + 1];
    char title[APPCONF_TITLE_MAX + 1];          /* the name if not given */
    char icon[APPCONF_ICON_MAX + 1];            /* "" if none            */
    char description[APPCONF_DESC_MAX + 1];
    char terminal[APPCONF_TERMINAL_MAX + 1];    /* "" if a window app */
    char selftest[APPCONF_SELFTEST_MAX + 1];    /* "" if none */
    unsigned requires;                          /* 1 if not given */
    unsigned network;                           /* APPCONF_NETWORK_* */
    unsigned category;                          /* APPCONF_CATEGORY_* */
};

/* The category's word in app.conf ("system", ...), or NULL. */
const char *appconf_category_word(unsigned category);

/* 0, or -1 with `why` (may be NULL) saying which line and why. */
int  appconf_parse(const char *text, size_t size, struct appconf *out, char *why,
                   size_t why_size);
/* The rules for the fields, as the kernel's (security/apps_list.c). */
bool appconf_name_ok(const char *name);
bool appconf_path_ok(const char *path);
/* Text a person reads (title, description): well-formed UTF-8 (no
 * overlong form, surrogate or cut-off sequence) without a character
 * appconf_invisible names. Plain spaces are allowed. */
bool appconf_text_ok(const char *text);
/* A character that draws as nothing, or as a plain space, or changes how
 * the text around it is shown: controls (C0, DEL, C1), U+00A0, the soft
 * hyphen, zero-width and direction marks (U+200B-U+200F, U+202A-U+202E,
 * U+2060-U+206F), U+FEFF, the odd spaces, fillers, variation selectors
 * and tags. Such a character in a title could make it look like another
 * app's (K670 review). */
bool appconf_invisible(uint32_t c);

#endif
