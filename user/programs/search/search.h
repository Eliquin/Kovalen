/*
 * search.h - Search: find any file or folder by name, as you type.
 *
 * The program keeps an INDEX of every file and folder it may see
 * (index.c, walk.c). Each entry is small - an offset into one big pool of
 * names, its parent's number, size, date and a flag - 24 bytes, so a disk
 * of half a million files fits in about 20 MB, and a full path is rebuilt
 * from the parents only when it is needed.
 *
 * The index is SAVED in the person's own home (store.c is the file
 * format, persist.c the file: ~/.search/index, private) and loaded when
 * Search starts, so a search works at once after a restart. It is built
 * again in the background (worker.c, a thread of its own) every few hours
 * - 6 by default, [index] refresh_hours - or when asked (Index now, F5),
 * while the window keeps answering with the index it has; the new one
 * takes its place when it is done.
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
 * Case never matters. An empty search shows everything. Typing more of a
 * word only looks through what the shorter word found (search_state).
 *
 * At the console, `search --print WORDS` (print.c) prints the matches.
 *
 * The window (main.c): the search box, the results in columns (Name,
 * Path, Size, Date modified) that sort with a click on their header and
 * resize by dragging the line between two (double-click it: fit), and a
 * status bar (how many objects, how old the index is, a settings
 * button). Enter opens, Ctrl+Enter opens the folder, a right click has
 * the rest; F5 indexes again. Minimized, it goes to the tray (tray.c);
 * Ctrl+Space, anywhere on the desktop, brings it back. Its settings
 * (prefs.c) have a window of their own (options.c).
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
#define SEARCH_PLACES_MAX 8         /* folders to index                   */
#define SEARCH_SKIP_MAX   24        /* folders left out (settings + built-in) */
#define SEARCH_PLACE_MAX  256       /* one of those paths                 */

/* ------------------------------------------------------------ index -- */

#define ENTRY_DIR 0x01u

struct entry {
    uint32_t name;          /* offset of its name in index.names          */
    uint32_t parent;        /* the folder it is in, or SEARCH_NO_PARENT   */
    uint64_t size;          /* a file: its size. A folder: its place in
                               the path order (index_finish), for sorting
                               by path without building paths            */
    uint32_t modified;      /* seconds since 1970 (0: not known)          */
    uint8_t  flags;         /* ENTRY_*                                    */
    uint8_t  reserved[3];
};
_Static_assert(sizeof(struct entry) == 24, "an entry is 24 bytes (and the file's record)");

static inline bool entry_is_dir(const struct entry *e)
{
    return (e->flags & ENTRY_DIR) != 0;
}

/* Where to look, and what to leave out. */
struct index_options {
    char   roots[SEARCH_PLACES_MAX][SEARCH_PLACE_MAX];  /* none: "/"      */
    size_t root_count;
    char   skip[SEARCH_SKIP_MAX][SEARCH_PLACE_MAX];
    size_t skip_count;
    bool   hidden;          /* hidden files and folders too               */
};

struct walk_folder {
    uint32_t entry;
    uint32_t depth;
};

struct index {
    struct entry *entries;
    size_t        count, capacity;
    char         *names;    /* every name, NUL after each                 */
    size_t        names_used, names_capacity;
    size_t        files, folders;

    /* All entries but the roots in name order, and the folders' path
     * order (entry.size), made when a walk ends (index_finish); search
     * uses it so results come out sorted for free. The names pool is
     * laid out in this order too, so a search reads it straight through. */
    uint32_t     *by_name;
    size_t        by_name_count;
    bool          ordered;

    /* Loaded from a file: entries, by_name and names point into this one
     * block (store.c), freed together. */
    void         *block;

    /* The walk in progress (walk.c). */
    bool          walking;
    struct index_options options;
    struct walk_folder *pending;    /* folders still to read (a stack)    */
    size_t        pending_count, pending_capacity;
    int           handle;           /* the folder being read, or -1       */
    uint32_t      reading;          /* its entry                          */
    uint32_t      reading_depth;
    size_t        path_length;      /* of `now`                           */
    uint64_t      walk_started, walk_ms;
    uint32_t      unreadable;   /* folders that could not be opened     */
    char          now[SEARCH_PATH_MAX];  /* the folder being read       */
    void         *lock;         /* a mutex_t held while entries are added
                                   (a walk on a thread whose index the
                                   window shows meanwhile), or NULL     */
    volatile uint32_t *cancel;  /* set: the walk stops at once          */
    uint64_t      version;      /* changes whenever entries are added   */
    int64_t       built_at;     /* Unix time the walk ended (0: never)  */
};

/* index.c: the entries in memory. */
void index_init(struct index *ix);
/* Free the memory (a walk must be stopped first: walk_stop). */
void index_free(struct index *ix);
/* Add an entry; its number, or SEARCH_NO_PARENT if memory ran out. */
uint32_t index_add(struct index *ix, const char *name, uint32_t parent, uint64_t size,
                   int64_t modified, bool is_dir);
/* The walk is over: the name order, the path order. False: out of
 * memory (the index still works, unordered). */
bool index_finish(struct index *ix);
const char *index_name(const struct index *ix, uint32_t i);
/* The full path of entry i; false if it doesn't fit. */
bool index_path(const struct index *ix, uint32_t i, char *out, size_t size);
/* The folder entry i is in, as a path ("/" for the top). */
bool index_folder(const struct index *ix, uint32_t i, char *out, size_t size);
/* The heap the index takes (the arrays as allocated). */
size_t index_memory(const struct index *ix);
/* The entry with this full path, or SEARCH_NO_PARENT (a selection kept
 * across a new index). */
uint32_t index_find_path(const struct index *ix, const char *path);

/* walk.c: filling it from the disks. */
/* Default options: "/" and the built-in places left out. */
void index_options_default(struct index_options *o);
bool index_options_add_root(struct index_options *o, const char *path);
bool index_options_add_skip(struct index_options *o, const char *path);
/* A number that changes when the options do (saved with the index: a
 * file made with other options is built again). */
uint32_t index_options_hash(const struct index_options *o);
/* Forget everything and walk again. */
void index_begin(struct index *ix, const struct index_options *options);
/* The same from one root (the self-test, --print), with o's skips. */
void index_start(struct index *ix, const char *root);
/* Walk for about budget_ms; false when the walk is over (or none, or
 * cancelled). At the end index_finish has run. */
bool index_step(struct index *ix, uint32_t budget_ms);
/* Stop a walk now (its folder closed); the entries stay. */
void walk_stop(struct index *ix);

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
/* Does everything `narrow` matches also match `wide`? (Then a search for
 * narrow may look only through what wide found.) */
bool query_narrows(const struct query *narrow, const struct query *wide);
/* Case-insensitive wildcard match of a whole string (pattern lower case). */
bool wild_match(const char *pattern, const char *text);
/* Where the first plain word of the query is in name, for highlighting:
 * true and [*start, *start + *length). */
bool query_highlight(const struct query *q, const char *name, size_t *start, size_t *length);
/* Case-insensitive comparison of names, as the list sorts them. */
int  search_name_compare(const char *a, const char *b);

/* ---------------------------------------------------------- results -- */

enum column { COL_NAME, COL_PATH, COL_SIZE, COL_DATE, COL_COUNT };

/* Run q over the index into *out (malloc'ed, *count entries), sorted by
 * `column` (descending if asked). */
bool search_run(const struct index *ix, const struct query *q, enum column column,
                bool descending, uint32_t **out, size_t *count);
void sort_entries(const struct index *ix, uint32_t *idx, size_t count, enum column column,
                  bool descending);

/*
 * A search that remembers the last one: typing more of a word looks only
 * through what the shorter word found (query_narrows), and sorting the
 * other way round only turns the list over. The results stay valid
 * until the next call or the index changes (its version).
 */
struct search_state {
    char      text[QUERY_TEXT_MAX * 2];
    struct query query;
    uint32_t *results;
    size_t    count;
    enum column column;
    bool      descending;
    const struct index *ix;
    uint64_t  version;
    bool      valid;
    bool      narrowed;         /* the last run looked only at the last results */
};
void search_state_init(struct search_state *st);
void search_state_free(struct search_state *st);
/* Forget the last results (the index changed under them). */
void search_state_reset(struct search_state *st);
bool search_state_run(struct search_state *st, const struct index *ix, const char *text,
                      enum column column, bool descending);

int search_selftest(void);
/* `search --selftest save FOLDER N`: an index made from N saved as
 * FOLDER/index with persist_save (the power-cut test). 0 or 1. */
int search_save_only(const char *folder, const char *number);
int search_print(int argc, char **argv);
/* One line of --print's list, the path made safe for a terminal
 * (safe_name: no control byte but the line's end; audit 17 L1). */
size_t search_print_line(const char *size, const char *date, const char *path, char *out,
                         size_t out_size);
int search_bench(int argc, char **argv);

/* "12 KB", "1.5 GB"; "2026-12-08 14:30" (empty for no date). */
void search_format_size(uint64_t bytes, char *out, size_t size);
void search_format_date(int64_t seconds, char *out, size_t size);
/* "just now", "5 minutes ago", "3 hours ago", "2 days ago". */
void search_format_age(int64_t seconds, char *out, size_t size);
/* 12345678 -> "12,345,678". */
void search_format_count(size_t n, char *out, size_t size);

/* -------------------------------------------- the file (store.c) -- */

#define STORE_MAGIC        "KOVSRCH\x1a"
#define STORE_VERSION      1u
#define STORE_MAX_BYTES    (1024u * 1024 * 1024)

struct store_header {
    char     magic[8];
    uint32_t version;
    uint32_t header_size;       /* sizeof (struct store_header)            */
    uint32_t uid;               /* whose index it is                       */
    uint32_t options_hash;      /* index_options_hash of its walk          */
    int64_t  built_at;          /* Unix time                               */
    uint64_t count;             /* entries                                 */
    uint64_t by_name_count;
    uint64_t names_size;        /* bytes of names (each ends with NUL)     */
    uint32_t walk_ms;
    uint32_t unreadable;
    uint32_t checksum;          /* CRC-32 of everything after the header   */
    uint32_t reserved[3];       /* zero                                    */
};
_Static_assert(sizeof(struct store_header) == 80, "the file's header is 80 bytes");

/* What the header says besides the index itself. */
struct store_meta {
    uint32_t uid;
    uint32_t options_hash;
};

enum store_error {
    STORE_OK = 0,
    STORE_TOO_SMALL = -1,       /* shorter than a header                   */
    STORE_BAD_MAGIC = -2,       /* not an index file                       */
    STORE_BAD_VERSION = -3,     /* another version of the format           */
    STORE_BAD_SIZE = -4,        /* truncated, or longer than it says       */
    STORE_BAD_CHECKSUM = -5,    /* damaged                                 */
    STORE_BAD_DATA = -6,        /* the checksum fits but the content doesn't */
    STORE_NO_MEMORY = -7,
};
const char *store_error_text(int error);

/* The file's size for this index, and its parts, in order: the header,
 * then each section (padded to 8 bytes). The header's checksum is filled
 * in. Writing them one after the other gives the file. */
size_t store_size(const struct index *ix);
void   store_header_make(const struct index *ix, const struct store_meta *meta,
                         struct store_header *out);
struct store_part {
    const void *data;
    size_t      size;
};
/* The header and up to 6 parts (data and zero padding); how many. */
size_t store_parts(const struct index *ix, const struct store_header *h,
                   struct store_part *out);
/* The whole file in one malloc'ed buffer (the self-test, the fuzzer). */
int    store_encode(const struct index *ix, const struct store_meta *meta, void **out,
                    size_t *size);
/*
 * Check a file's bytes and make an index of them: STORE_OK, or a
 * negative store_error (and the index is left empty). `buffer` must be
 * malloc'ed and 8-byte aligned; on success the index owns it (ix->block),
 * on failure the caller still does. Never trusts a byte: every offset,
 * parent, count and the name order are checked, so a damaged file is
 * refused, never followed.
 */
int    store_decode(void *buffer, size_t size, struct index *ix, struct store_meta *meta);

/* ------------------------------------------ the file (persist.c) -- */

/* ~/.search: "/home/NAME/.search"; false without a home. */
bool persist_folder(char *out, size_t size);
/* Save atomically (a new file, synced, then renamed over the old one),
 * the folder made private (0700, the file 0600). 0 or -errno. */
int  persist_save(const struct index *ix, uint32_t options_hash);
/* Load the saved index into an EMPTY ix: 0, -ENOENT (none yet), or
 * another error with the reason in `why` (damaged, someone else's...). */
int  persist_load(struct index *ix, uint32_t *options_hash, char *why, size_t why_size);
/* This program's account. */
uint32_t persist_uid(void);
/* The self-test's: keep the index in this folder instead (NULL: the
 * home's again). */
void persist_set_folder(const char *folder);

#endif
