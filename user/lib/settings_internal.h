/*
 * settings_internal.h - the parts of the settings library that the
 * library itself shares between its files (settings_format.c: the text
 * format; settings.c: files, layers, saving). Programs use settings.h.
 *
 * settings_format.c makes no system calls, so it also compiles on the
 * build machine (with SETTINGS_HOST defined) to be tested there with the
 * address and undefined-behaviour sanitizers and random input.
 */
#ifndef SETTINGS_INTERNAL_H
#define SETTINGS_INTERNAL_H

#ifdef SETTINGS_HOST
#  include <stdint.h>
#  include <stddef.h>
#  include <stdbool.h>
#  include <string.h>
#  include <stdlib.h>
#  include <stdio.h>
#  include <errno.h>
#else
#  include "kovalen.h"
#endif
#include "settings.h"

/* ------------------------------------------------------------- values -- */

/* One value. A list holds items, which are values themselves (never lists). */
struct value {
    enum settings_type type;
    int64_t            number;          /* SETTINGS_INT, SETTINGS_BOOL (0/1) */
    char              *text;            /* SETTINGS_STRING (malloc'd)        */
    struct value      *items;           /* SETTINGS_LIST (malloc'd)          */
    size_t             count;
    /* The value as text, for settings_get_list / settings_each (made on
     * demand, malloc'd, freed with the value). */
    char              *display;
    const char       **item_texts;
};

void settings_value_free(struct value *v);
/* Deep copy; -ENOMEM leaves *dst empty. */
int  settings_value_copy(struct value *dst, const struct value *src);
/* Parse a value written in the file's syntax from text[0..length). On a
 * mistake returns -EINVAL and points *error at an explanation. */
int  settings_value_parse(const char *text, size_t length, struct value *out, const char **error);
/* The value in file syntax, malloc'd ("\"a\\\"b\"", "[1, 2]"); NULL if
 * out of memory. */
char *settings_value_format(const struct value *v);

/* ---------------------------------------------------------- documents -- */

enum line_kind {
    LINE_OTHER,                         /* blank, comment, or not understood */
    LINE_SECTION,                       /* [name]                            */
    LINE_ENTRY,                         /* key = value                       */
};

/*
 * A file is a list of lines, kept as they were read so that writing it
 * back changes only what was changed. An entry that was set again is
 * rewritten from its parts: the indentation, "key = ", the new value,
 * and the comment that followed the old value.
 */
struct line {
    enum line_kind kind;
    char          *raw;                 /* the line as read (or NULL: new)   */
    char          *section;             /* SECTION: its name; ENTRY: the
                                           section it is in ("" first)     */
    char          *key;                 /* ENTRY                             */
    struct value   value;               /* ENTRY                             */
    char          *indent;              /* ENTRY: leading blanks ("" new)    */
    char          *comment;             /* ENTRY: " # ..." after the value   */
    bool           rewrite;             /* ENTRY: write from the parts       */
    unsigned       number;              /* line number in the file (1 = first) */
};

struct doc {
    struct line *lines;
    size_t       count;
    size_t       capacity;
    size_t       entries;               /* LINE_ENTRY count                  */
    bool         crlf;                  /* the file used Windows line ends   */
};

/* Problems found while parsing: reported with the line number. */
typedef void (*problem_fn)(void *context, unsigned line, const char *message);

/* Parse text into an (empty) doc. Problems are reported and the line
 * skipped; only binary text (a '\0' byte: -EINVAL) and running out of
 * memory (-ENOMEM) fail, the doc left empty. */
int  settings_doc_parse(struct doc *d, const char *text, size_t size, problem_fn problem,
               void *context);
void settings_doc_free(struct doc *d);
/* The last value of section.key (the last one counts), or NULL. */
struct value *settings_doc_find(const struct doc *d, const char *section, const char *key);
/* Set section.key to a copy of v: the last line for it gets the new
 * value (earlier duplicates go); a new key goes at the end of its
 * section; a new section at the end of the file. 0 or -ENOMEM/-ENOSPC
 * (SETTINGS_ENTRIES_MAX), the doc unchanged then. */
int  settings_doc_set(struct doc *d, const char *section, const char *key, const struct value *v);
/* Remove every line for section.key. Returns how many there were. */
size_t settings_doc_remove(struct doc *d, const char *section, const char *key);
/* The whole file as text, malloc'd (*size_out without the '\0'). */
char *settings_doc_write(const struct doc *d, size_t *size_out);

/* Valid section or key name? (sections may be "", keys not) */
bool settings_name_valid(const char *name, bool empty_ok);

#endif
