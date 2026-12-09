/*
 * search.h - Search: find any file or folder by name, as you type.
 *
 * The program keeps an INDEX of every file and folder on the computer
 * (index.c): at start it walks the whole tree from "/", a few
 * milliseconds at a time between frames, so the window answers at once
 * and the list fills while the walk goes on. Each entry is small - an
 * offset into one big pool of names, its parent's number, size and date
 * - so a disk of half a million files fits in a few tens of megabytes,
 * and a full path is rebuilt from the parents only when it is needed.
 *
 * A search (query.c) is a few words; every word must match:
 *
 *   report 2026        names containing "report" AND "2026"
 *   jpg|png            either word
 *   !tmp               NOT containing "tmp"
 *   *.txt  ?ote*       wildcards: the whole name must match
 *   ext:mp3;flac       by extension
 *   path:music         match the whole path, not only the name
 *   docs/notes         a word with '/' is matched against the path too
 *   file:  folder:     only files / only folders
 *   "two words"        a phrase with a space in it
 *
 * Case never matters. An empty search shows everything.
 *
 * At the console, `search --print WORDS` (print.c) prints the matches.
 *
 * The window (main.c): the search box, the results in columns (Name,
 * Path, Size, Date modified) that sort with a click on their header and
 * resize by dragging its edge, and a status bar (how many objects, how
 * far the index got). Enter opens, Ctrl+Enter opens the folder, a right
 * click has the rest; F5 indexes again.
 */
#ifndef SEARCH_SEARCH_H
#define SEARCH_SEARCH_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "kovalen.h"

#define SEARCH_PATH_MAX   1024
#define SEARCH_NO_PARENT  0xFFFFFFFFu
#define SEARCH_MAX_DEPTH  48

/* ------------------------------------------------------------ index -- */

struct entry {
    uint32_t name;          /* offset of its name in index.names          */
    uint32_t parent;        /* the folder it is in, or SEARCH_NO_PARENT   */
    uint64_t size;
    int64_t  modified;      /* seconds since 1970                         */
    uint8_t  is_dir;
    uint8_t  reserved[7];
};

struct walk_dir {
    int      handle;
    uint32_t entry;         /* the folder being read                      */
};

struct index {
    struct entry *entries;
    size_t        count, capacity;
    char         *names;    /* every name, NUL after each                 */
    size_t        names_used, names_capacity;
    size_t        files, folders;

    /* All entries in name order (built when a walk ends; search uses it
     * so results come out sorted for free). */
    uint32_t     *by_name;
    size_t        by_name_count;

    /* The walk in progress. */
    bool          walking;
    struct walk_dir stack[SEARCH_MAX_DEPTH];
    int           depth;
    uint64_t      walk_started, walk_ms;
    uint32_t      unreadable;   /* folders that could not be opened     */
    char          now[SEARCH_PATH_MAX];  /* the folder being read       */

    /* Places not walked, because they show what is already walked
     * elsewhere (the bind mounts: /config is /disk/Kovalen/Config). */
    const char   *const *skip;
    size_t        skip_count;
    uint64_t      version;      /* changes whenever entries are added   */
};

void index_init(struct index *ix);
void index_free(struct index *ix);
/* Forget everything and walk again from `root` (normally "/"). */
void index_start(struct index *ix, const char *root);
/* Walk for about budget_ms; false when the walk is over (or none). */
bool index_step(struct index *ix, uint32_t budget_ms);
/* Add one entry by hand (the benchmark's made-up trees); its number. */
uint32_t index_add(struct index *ix, const char *name, uint32_t parent, uint64_t size,
                   int64_t modified, bool is_dir);
/* The walk is over: put everything in name order for the searches. */
void index_finish(struct index *ix);
const char *index_name(const struct index *ix, uint32_t i);
/* The full path of entry i; false if it doesn't fit. */
bool index_path(const struct index *ix, uint32_t i, char *out, size_t size);
/* The folder entry i is in, as a path ("/" for the top). */
bool index_folder(const struct index *ix, uint32_t i, char *out, size_t size);

/* ------------------------------------------------------------ query -- */

#define QUERY_MAX_TERMS 16
#define QUERY_MAX_ALTS  8
#define QUERY_TEXT_MAX  160

enum term_kind { TERM_TEXT, TERM_EXT };

struct term {
    enum term_kind kind;
    bool   negate;          /* !word                                     */
    bool   path;            /* match against the whole path              */
    bool   wildcard;        /* has * or ?: the whole name must match     */
    int    alt_count;       /* a|b|c                                     */
    char   alts[QUERY_MAX_ALTS][QUERY_TEXT_MAX];    /* lower case        */
};

struct query {
    struct term terms[QUERY_MAX_TERMS];
    int    count;
    bool   files_only, folders_only;
    bool   needs_path;      /* some term looks at the path               */
};

void query_parse(struct query *q, const char *text);
/* Does this name (and path, when the query needs it; may be NULL
 * otherwise) match? */
bool query_match(const struct query *q, const char *name, const char *path, bool is_dir);
/* Case-insensitive wildcard match of a whole string (pattern lower case). */
bool wild_match(const char *pattern, const char *text);
/* Where the first plain word of the query is in name, for highlighting:
 * true and [*start, *start + *length). */
bool query_highlight(const struct query *q, const char *name, size_t *start, size_t *length);
/* Case-insensitive comparison of names, as the list sorts them. */
int  name_compare(const char *a, const char *b);

/* ---------------------------------------------------------- results -- */

enum column { COL_NAME, COL_PATH, COL_SIZE, COL_DATE, COL_COUNT };

/* Run q over the index into *out (malloc'ed, *count entries), sorted by
 * `column` (descending if asked). */
bool search_run(const struct index *ix, const struct query *q, enum column column,
                bool descending, uint32_t **out, size_t *count);
void sort_entries(const struct index *ix, uint32_t *idx, size_t count, enum column column,
                  bool descending);

int search_selftest(void);
int search_bench(int argc, char **argv);

/* "12 KB", "1.5 GB"; "2026-12-08 14:30" (empty for no date). */
void search_format_size(uint64_t bytes, char *out, size_t size);
void search_format_date(int64_t seconds, char *out, size_t size);

/* `search --print [--in DIR] [--sort name|size|date|path] WORDS...`: the
 * same index and query, walked to the end and printed (print.c) - the
 * console's `search`. */
int search_print(int argc, char **argv);

#endif
