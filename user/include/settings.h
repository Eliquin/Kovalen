/*
 * settings.h - one way for every program to keep its settings.
 *
 * WHERE
 * Each program has a DOMAIN, normally its name ("desktop", "notepad"), and
 * two files for it:
 *
 *   /res/defaults/<domain>.conf   what Kovalen comes with (read-only)
 *   /config/<domain>.conf         the user's changes (only those)
 *
 * A value is looked up in the user's file, then in the defaults, and at
 * last the program's own fallback - the third argument of every
 * settings_get_*() - is used. So a missing, empty or damaged file never
 * stops a program: it just gets the defaults. /config is on the disk when
 * there is a FAT32 one (/disk/Kovalen/Config: kept across restarts), in
 * memory otherwise (see src/session/homes.h).
 *
 * THE FORMAT - plain text, so Notepad (or Windows, from the disk) can
 * read and change it:
 *
 *   # A comment: from '#' or ';' to the end of the line.
 *   [view]                        a section: settings that go together
 *   font_size = 14                an integer (also -3, 0x1F)
 *   word_wrap = false             a boolean: true/false (yes/no, on/off)
 *   font      = "Mono"            a string, in double quotes; \" \\ \n \t
 *   [recent]
 *   files = ["/tmp/a.txt", "/tmp/b.txt"]    a list (strings, numbers)
 *
 * Section and key names: letters, digits, '_', '-' and '.'. A string may
 * also be written without quotes (file = /res/wallpaper.png); the library
 * always writes them quoted. Keys before the first section belong to the
 * section "" (pass "" or NULL).
 *
 * ROBUSTNESS
 *   - A line that can't be understood is skipped and reported (with its
 *     line number, settings_problem()); the rest of the file still counts.
 *     It is kept as it is when the file is saved again - so are comments,
 *     blank lines and keys this program doesn't know.
 *   - Saving is atomic: a new file is written beside the old one and then
 *     takes its place. A crash or power cut at any moment leaves the old
 *     settings or the new ones, never a mix or an empty file.
 *   - Saving merges: the file is read again and only THIS program's
 *     changes are applied, so two programs changing different settings of
 *     one domain (the Notepad window and `config set notepad ...`) don't
 *     undo each other.
 *   - Limits: 64 KiB per file, 1024 bytes per line, 1000 settings.
 *     Nothing here can make a program crash or run out of memory.
 *
 * TYPICAL USE
 *   struct settings *s = settings_open("notepad");      (NULL works too)
 *   int size = (int)settings_get_int_in(s, "view", "font_size", 14, 8, 72);
 *   ...
 *   settings_set_int(s, "view", "font_size", size);
 *   settings_save(s);
 *   settings_close(s);
 *
 * A program that runs for a long time (the desktop) calls
 * settings_refresh() now and then: it reloads the file if someone else
 * changed it - `config set desktop wallpaper.file ...` takes effect at once.
 */
#ifndef SETTINGS_H
#define SETTINGS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SETTINGS_FOLDER        "/config"
#define SETTINGS_DEFAULTS      "/res/defaults"
#define SETTINGS_DOMAIN_MAX    32           /* characters in a domain name  */
#define SETTINGS_PATH_MAX      160          /* a domain's file, whole path  */
#define SETTINGS_NAME_MAX      64           /* in a section or key name     */
#define SETTINGS_FILE_MAX      (64 * 1024)
#define SETTINGS_LINE_MAX      1024
#define SETTINGS_ENTRIES_MAX   1000
#define SETTINGS_LIST_MAX      64           /* items in one list            */

struct settings;

/* The type of a value, as written in the file. */
enum settings_type {
    SETTINGS_NONE,                          /* not set                      */
    SETTINGS_STRING,
    SETTINGS_INT,
    SETTINGS_BOOL,
    SETTINGS_LIST,
};

/* Where a value came from. */
enum settings_source {
    SETTINGS_FROM_USER,                     /* /config/<domain>.conf         */
    SETTINGS_FROM_DEFAULTS,                 /* /res/defaults/<domain>.conf   */
};

/* Is `domain` a valid domain name? (a-z, 0-9, '-', '_'; 1-32 long,
 * starting with a letter or digit) */
bool settings_domain_valid(const char *domain);

/* Open a domain's settings (reads both files). NULL only for a bad domain
 * name or no memory - and every function below accepts NULL: getters
 * then return the fallback, setters and save fail with an error. */
struct settings *settings_open(const char *domain);
/* The same for the settings kept in another folder - root repairing
 * someone's, `config --user NAME` (/home/NAME/Settings). NULL also for a
 * folder that isn't a full path or makes the path too long. */
struct settings *settings_open_in(const char *folder, const char *domain);
void             settings_close(struct settings *s);

/* --- reading ------------------------------------------------------------ */

/* A string; `fallback` if the setting is missing or not a string. The
 * pointer stays valid until the next set, remove, refresh or close. */
const char *settings_get_string(struct settings *s, const char *section, const char *key,
                                const char *fallback);
int64_t     settings_get_int(struct settings *s, const char *section, const char *key,
                             int64_t fallback);
/* An integer within [min, max]; `fallback` if it is outside. */
int64_t     settings_get_int_in(struct settings *s, const char *section, const char *key,
                                int64_t fallback, int64_t min, int64_t max);
bool        settings_get_bool(struct settings *s, const char *section, const char *key,
                              bool fallback);
/* A list: up to `max` items into `out` (as text; numbers in decimal).
 * Returns how many; 0 if missing or not a list. Valid like get_string. */
size_t      settings_get_list(struct settings *s, const char *section, const char *key,
                              const char **out, size_t max);
/* The type of a setting, and where it comes from (may be NULL). */
enum settings_type settings_type_of(struct settings *s, const char *section, const char *key,
                                    enum settings_source *source);

/* --- changing (in memory, until settings_save) -------------------------- */

/* 0, or -EINVAL (bad name or value, NULL s), -ENOMEM. A string may hold
 * anything but '\0'; the file gets it escaped. */
int settings_set_string(struct settings *s, const char *section, const char *key,
                        const char *value);
int settings_set_int(struct settings *s, const char *section, const char *key, int64_t value);
int settings_set_bool(struct settings *s, const char *section, const char *key, bool value);
int settings_set_list(struct settings *s, const char *section, const char *key,
                      const char *const *items, size_t count);
/* Set from text in the file's syntax: 14, true, "text", [1, 2] (or a
 * bare word, which is a string). On a mistake, says why in `error`. */
int settings_set_text(struct settings *s, const char *section, const char *key,
                      const char *text, char *error, size_t error_size);
/* Back to the default: removes the user's value. */
int settings_remove(struct settings *s, const char *section, const char *key);
/* Back to the defaults for everything: the user's file goes. */
int settings_remove_all(struct settings *s);

/* --- the file ------------------------------------------------------------ */

/* Write the changes to /config/<domain>.conf (merged with what is there
 * now - see ROBUSTNESS). 0 if nothing changed. Errors: -EIO, -ENOSPC,
 * -EROFS, -EFBIG (the file there is too big or damaged to be merged with:
 * it is left alone), ... The changes stay in memory after a failure. */
int  settings_save(struct settings *s);
/* How long settings_save (and a read that finds a save half done) waits
 * for another program holding the domain's lock before it gives up with
 * -EBUSY: `ms`, or the usual 3 s for 0. For a program that must not
 * stall, such as process 1. */
void settings_set_lock_wait(struct settings *s, uint32_t ms);
/* Unsaved changes? */
bool settings_dirty(const struct settings *s);
/* Reload if the file changed since it was read (unsaved changes are kept
 * on top). Returns true if it did: read the values again. Cheap when
 * nothing changed: one small read. */
bool settings_refresh(struct settings *s);

/* Drop every unsaved change and read the file again: after a save that
 * failed, so what the program shows (and a later save writes) is what is
 * in the file, not a change the person was told was not saved (audit 17,
 * M1). 0; -EINVAL (NULL); -ENOMEM or -EAGAIN (a save in progress): the
 * changes are dropped all the same, and the values of the text last read
 * show until the next settings_refresh reads the file (audit 17 review
 * L-6; only when even that text can't be parsed for want of memory, the
 * defaults). */
int settings_discard(struct settings *s);

/* Are settings kept across restarts (/config on a disk)? */
bool settings_persistent(void);
/* "/config/notepad.conf" */
const char *settings_path(const struct settings *s);

/* Lines that couldn't be understood, from the last load or refresh:
 * "notepad.conf, line 4: a number was expected after '='". */
size_t      settings_problem_count(const struct settings *s);
const char *settings_problem(const struct settings *s, size_t index);

/* Every setting, defaults and user's merged, in file order (the user's
 * value where there is one). `text` is the value in file syntax. */
typedef void (*settings_each_fn)(void *context, const char *section, const char *key,
                                 const char *text, enum settings_type type,
                                 enum settings_source source);
void settings_each(struct settings *s, settings_each_fn fn, void *context);

#endif
