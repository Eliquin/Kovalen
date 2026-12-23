/*
 * notepad.h - the pieces of Notepad, the Kovalen plain-text editor, and
 * how they fit together.
 *
 * Notepad is split in two halves that know nothing about each other's
 * insides:
 *
 *   THE EDITING CORE (no drawing, no window - testable on its own)
 *     buffer.c    the text itself: a GAP BUFFER of bytes plus an index of
 *                 where every line starts, both cheap to edit anywhere;
 *                 and the fast byte scans everything else is built on.
 *     columns.c   columns and wrapped rows of long lines, with a cache of
 *                 checkpoints so a 10 MB line costs no more than a short one.
 *     document.c  a buffer with a caret, a selection, undo/redo and the
 *                 editing commands (type, delete, indent, move by word...).
 *     search.c    find, replace and replace all (one undo step).
 *     fileio.c    loading and SAFE saving (temporary file, sync, rename),
 *                 line endings (LF / CRLF / CR), byte order mark, binary
 *                 files, noticing a file changed or deleted on the disk.
 *     recovery.c  the recovery file: unsaved text written aside every so
 *                 often, offered back after a crash.
 *     selftest.c  `notepad --selftest`: exercises all of the above, and
 *                 times it on a 50 MB file.
 *
 *   THE USER INTERFACE
 *     widgets.c   the document font at each zoom step (the one-line fields
 *                 of the dialogs and the find bar are look/edit.h's).
 *     view.c      the editor's window: layout, word wrap, painting only
 *                 what changed, scrolling, hit testing.
 *     chrome.c    the menus, the find bar, the status bar, the dialogs.
 *     main.c      the program: arguments, settings, the event loop,
 *                 keyboard and mouse commands, the File actions.
 *
 * TEXT MODEL
 * The document is a sequence of BYTES holding UTF-8 text. Lines are
 * separated by a single '\n' inside the editor, whatever the file used:
 * a CRLF file has its '\r's removed when loaded and put back when saved,
 * a CR file (old Macs) has them turned into '\n' and back (see fileio.c),
 * so the editing code never has to think about them. Bytes that are not
 * valid UTF-8 are kept exactly as they are and shown as one replacement
 * character each, so a file the editor doesn't fully understand is still
 * saved back byte for byte.
 *
 * Every position in the document is a byte offset (size_t). The caret is
 * always on a character boundary: the editing commands move by whole
 * characters (doc_next_char / doc_prev_char below).
 *
 * ERRORS follow the Kovalen convention: 0 or a negative -E... code.
 * Nothing in the core ever aborts: out of memory, a full disk or a file
 * that is too big is reported to the caller and leaves the document
 * exactly as it was.
 */
#ifndef NOTEPAD_H
#define NOTEPAD_H

#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "settings.h"
#include "clipboard.h"
#include "look/look.h"
#include "look/edit.h"

/* ------------------------------------------------------------ limits -- */

/* The biggest document Notepad edits: 1 GiB of text, in practice the
 * memory there is. Every operation on the whole text is a single pass
 * (load, save, search, replace all) and the per-keystroke work does not
 * depend on the size, so the limit is only there to keep the line index's
 * 32-bit offsets valid. */
#define DOC_MAX_BYTES   (1u << 30)

/* The limit in force: DOC_MAX_BYTES, lowered only by the self-test so it
 * can test the limit without a gigabyte of memory. */
extern size_t doc_max_bytes;

/* A tab moves the next character to the next multiple of the tab width
 * (a setting: edit.tab_width, 1 to 16). */
#define TAB_WIDTH_DEFAULT 4
#define TAB_WIDTH_MAX     16

/* Undo is unlimited in steps; it keeps at most this much memory (text of
 * the steps plus their bookkeeping). Beyond that the OLDEST steps are
 * forgotten - the newest one always stays, however big. */
#define UNDO_MAX_BYTES  (64u * 1024 * 1024)
extern size_t undo_max_bytes;     /* the same; the self-test lowers it */

/* ------------------------------------------------- memory (buffer.c) -- */

/*
 * Every allocation of the editing core goes through these two, so the
 * self-test can make "the next N allocations fail" and check that out of
 * memory is always handled (np_fail_after = how many more allocations
 * succeed; -1 = never fail, the normal state).
 */
extern int np_fail_after;
void *np_malloc(size_t size);
void *np_realloc(void *pointer, size_t size);

/* ------------------------------------------ fast byte scans (buffer.c) -- */

/* Eight bytes at a time ("SIMD within a register"): these run over the
 * whole text when loading, counting lines and searching, so they matter. */
size_t np_count_byte(const char *p, size_t n, char byte);
/* The first / last `byte` in p[0..n), or NULL. */
const char *np_find_byte(const char *p, size_t n, char byte);
const char *np_find_byte_back(const char *p, size_t n, char byte);
/* How many leading bytes are plain ASCII other than tab and newline: the
 * characters that are exactly one column each. */
size_t np_simple_prefix(const char *p, size_t n);

/* ------------------------------------------------------ UTF-8 helpers -- */

/* Decode the character at text[0..length): its code point, and its length
 * in *size. An invalid or cut-off sequence is ONE byte long and decodes
 * to U+FFFD (the replacement character), so a loop always advances. */
uint32_t utf8_decode(const char *text, size_t length, size_t *size);

/* ------------------------------------------------- the text (buffer.c) -- */

/*
 * A GAP BUFFER: one block of memory holding the text with a hole (the
 * gap) at the place being edited:
 *
 *     [ text before the caret | . . . gap . . . | text after the caret ]
 *     0                   gap_start          gap_end             capacity
 *
 * Typing writes into the gap (no other byte moves); editing somewhere
 * else first moves the gap there (memmove of the bytes in between).
 * Typing in a 100 MB file is as fast as in an empty one.
 *
 * THE LINE INDEX stores the offset of every '\n' - with a gap of its own,
 * kept at the same place as the text's. Entries before the gap hold the
 * offset itself; entries after it hold (text length - offset), the
 * distance from the END. Inserting or deleting text before an entry
 * changes its offset and the length by the same amount, so the stored
 * distance stays right: an edit never has to touch the entries after it.
 * Finding the line of an offset is a binary search; the start of a line
 * is one lookup.
 */
struct text_buffer {
    char     *data;
    size_t    capacity;             /* bytes in data                       */
    size_t    gap_start, gap_end;   /* the hole: data[gap_start..gap_end)  */
    uint32_t *newlines;             /* the line index (see above)          */
    size_t    nl_capacity;
    size_t    nl_gap_start, nl_gap_end;
};

/* An empty buffer (no memory yet: the first insert allocates). */
void   tb_init(struct text_buffer *tb);
void   tb_free(struct text_buffer *tb);
/* Take over `data` (allocated with np_malloc, `capacity` bytes, the text
 * in its first `length`) as the whole text, building the line index;
 * `newlines` is how many '\n' it holds (SIZE_MAX: count them). -ENOMEM
 * (and nothing taken: the caller still owns data) if the index can't be
 * allocated. */
int    tb_adopt(struct text_buffer *tb, char *data, size_t length, size_t capacity,
                size_t newlines);

static inline size_t tb_length(const struct text_buffer *tb)
{
    return tb->capacity - (tb->gap_end - tb->gap_start);
}
/* Number of lines: one more than the number of '\n's. */
static inline size_t tb_lines(const struct text_buffer *tb)
{
    return tb->nl_capacity - (tb->nl_gap_end - tb->nl_gap_start) + 1;
}

/* Make sure inserting `bytes` bytes holding `newlines` '\n's can't fail.
 * 0 or -ENOMEM (the buffer unchanged either way). */
int    tb_reserve(struct text_buffer *tb, size_t bytes, size_t newlines);
/* Insert text at pos. 0, or -ENOMEM with nothing changed. */
int    tb_insert(struct text_buffer *tb, size_t pos, const char *text, size_t length);
/* Delete length bytes at pos (cut to the end of the text). Never fails. */
void   tb_delete(struct text_buffer *tb, size_t pos, size_t length);

/* The byte at pos (0 past the end). */
static inline char tb_byte(const struct text_buffer *tb, size_t pos)
{
    if (pos < tb->gap_start)
        return tb->data[pos];
    pos += tb->gap_end - tb->gap_start;
    return pos < tb->capacity ? tb->data[pos] : 0;
}
/* The longest run of contiguous text starting at pos: a pointer to it,
 * its length in *length (0 at the end). Reading in chunks is how the
 * loops that scan text avoid a gap test per byte. */
const char *tb_chunk(const struct text_buffer *tb, size_t pos, size_t *length);
/* The same, backwards: the contiguous run ENDING at pos (pointer to its
 * first byte, *length bytes; 0 at the start). */
const char *tb_chunk_before(const struct text_buffer *tb, size_t pos, size_t *length);
/* Copy [pos, pos + length) out (cut to the end). Returns bytes copied. */
size_t tb_copy(const struct text_buffer *tb, size_t pos, size_t length, char *out);
/* Decode the character at pos (see utf8_decode); *size = 0 at the end. */
uint32_t tb_char(const struct text_buffer *tb, size_t pos, size_t *size);

/* Where line `line` starts / ends (the offset of its '\n', or the text's
 * length for the last line). line is clamped to the last line. */
size_t tb_line_start(const struct text_buffer *tb, size_t line);
size_t tb_line_end(const struct text_buffer *tb, size_t line);
/* The line holding offset pos (the number of '\n's before it). */
size_t tb_line_of(const struct text_buffer *tb, size_t pos);

/* -------------------------------------- columns and rows (columns.c) -- */

/*
 * THE COLUMN CACHE
 * The column of a position is found by walking its line from the start
 * (tabs and multi-byte characters make it impossible to compute). For a
 * line of a few hundred bytes that is nothing; for a 10 MB line it would
 * be 10 MB of work on every key press and every frame. So for each LONG
 * line in use (COL_CACHE_MIN bytes or more) the cache remembers
 * CHECKPOINTS - the column every COL_STEP bytes - and a walk starts at
 * the nearest one. An edit keeps the checkpoints before it (the text there
 * did not change), so typing anywhere in a huge line stays cheap.
 *
 * Word wrap uses the same slots: the start of every ROW_STEP-th row of a
 * long line, for the wrap width in use.
 */
#define COL_CACHE_MIN  4096
#define COL_STEP       2048
#define ROW_STEP       32
#define COL_SLOTS      32

struct col_point { size_t pos, col; };
struct row_point { size_t row, pos; };

struct col_slot {
    bool     valid;
    size_t   line, start, end;          /* the line and where it is        */
    struct col_point *points;           /* points[i]: the first character
                                           boundary at or after
                                           start + (i + 1) * COL_STEP      */
    size_t   point_count, point_capacity;
    size_t   width;                     /* in columns: exact if width_exact,
                                           else an upper bound             */
    bool     width_known, width_exact;
    int32_t  wrap_width;                /* the rows below are for this     */
    struct row_point *rows;             /* rows[i]: row (i + 1) * ROW_STEP  */
    size_t   row_count, row_capacity;
    size_t   wrap_total;                /* rows in the line, if known      */
    bool     wrap_total_known;
    uint64_t used;                      /* for replacing the least used    */
};

struct col_cache {
    struct col_slot slots[COL_SLOTS];
    uint64_t clock;
};

/* -------------------------------------------- the document (document.c) -- */

enum line_ending {
    EOL_LF,         /* '\n' (Unix, Kovalen)                                 */
    EOL_CRLF,       /* "\r\n" (Windows): the '\r's are removed in the buffer */
    EOL_CR,         /* '\r' (classic Mac): turned into '\n' in the buffer    */
    EOL_MIXED,      /* several kinds: kept as they are, the '\r's in the text */
};

/* What a step of undo remembers: at `pos`, `removed` was replaced by
 * `inserted`; and where the selection was before and after. */
enum undo_kind { UNDO_OTHER, UNDO_TYPING, UNDO_BACKSPACE, UNDO_DELETE };

struct undo_record {
    size_t          pos;
    char           *removed;
    size_t          removed_length, removed_capacity;
    char           *inserted;
    size_t          inserted_length, inserted_capacity;
    size_t          anchor_before, caret_before;
    size_t          anchor_after, caret_after;
    enum undo_kind  kind;
    bool            sealed;         /* closed: the next edit starts a new step */
};

/* What Notepad knows about the file on the disk, to notice when another
 * program changed or deleted it. */
struct disk_state {
    bool     known;                 /* the fields below are valid           */
    uint64_t size;
    int64_t  modified;              /* seconds since 1970                   */
};

struct document {
    struct text_buffer text;
    size_t   caret;                 /* where typing goes                    */
    size_t   anchor;                /* the other end of the selection       */
    int64_t  goal_column;           /* for Up/Down: the column to aim at (-1: the caret's) */
    size_t   tab_width;             /* columns per tab stop (1..16)         */

    /* Undo: records[0..undo_position) can be undone, the rest redone. */
    struct undo_record *records;
    size_t   record_count, record_capacity, undo_position;
    size_t   undo_bytes;            /* memory held by all records           */
    /* The undo position at the last save; modified = we are elsewhere.
     * save_point_lost: that state can't be reached any more.
     * format_changed: the line ending or BOM was changed since. */
    size_t   save_point;
    bool     save_point_lost;
    bool     format_changed;
    /* The same for text written to a file that is not in place yet (the
     * system chooser's Save: the desktop commits it a moment later, and
     * the person may type meanwhile). doc_mark_written, then on success
     * doc_mark_saved_written. */
    size_t   written_point;
    bool     written_lost;
    enum line_ending written_eol;
    bool     written_bom;
    /* Counts every change of the text (for the recovery file). */
    uint64_t generation;

    /* About the file. */
    char     path[FILE_PATH_MAX];   /* "" = Untitled                        */
    enum line_ending eol;
    bool     bom;                   /* starts with a UTF-8 byte order mark  */
    bool     read_only;             /* binary file: editing refused         */
    bool     binary;                /* holds NUL bytes                      */
    bool     file_read_only;        /* the file can't be written (Save as)  */
    size_t   invalid_utf8;          /* bytes that aren't valid UTF-8        */
    struct disk_state disk;         /* the file as last loaded or saved     */

    /* What the last edit changed, for redrawing just that. */
    size_t   change_line;           /* first line touched                   */
    bool     change_multiline;      /* lines were added or removed          */

    /* The widest line, in columns, for the horizontal scrollbar. Edits
     * widen it at once; when text is removed it may be too big, and
     * widest_stale asks for a recount, done in slices while the user is
     * idle (doc_recount_widest_step). */
    size_t   widest;
    bool     widest_stale;
    size_t   widest_scan_line, widest_scan_max;

    struct col_cache columns;       /* see columns.c                        */
};

void   doc_init(struct document *doc);
void   doc_free(struct document *doc);
/* Swap in a new text (from fileio.c), forgetting undo; the old one freed. */
void   doc_replace_text(struct document *doc, struct text_buffer *text);

static inline size_t doc_length(const struct document *doc) { return tb_length(&doc->text); }
static inline size_t doc_sel_start(const struct document *doc)
{ return doc->caret < doc->anchor ? doc->caret : doc->anchor; }
static inline size_t doc_sel_end(const struct document *doc)
{ return doc->caret > doc->anchor ? doc->caret : doc->anchor; }
static inline bool doc_has_selection(const struct document *doc)
{ return doc->caret != doc->anchor; }
bool   doc_modified(const struct document *doc);
/* The file's size if saved now (line endings and BOM included). */
uint64_t doc_file_size(const struct document *doc);
/* The name shown in the title: the path's last part, or "Untitled". */
const char *doc_name(const struct document *doc);

/* Characters. */
size_t doc_next_char(const struct document *doc, size_t pos);
size_t doc_prev_char(const struct document *doc, size_t pos);

/* Columns (columns.c): the column of pos in its line (tabs expanded,
 * each character one); the position in `line` closest to `column`
 * (rounding to the nearest character edge when `nearest`, else the last
 * one not past it); the width of a line in columns. */
size_t doc_column(const struct document *doc, size_t pos);
size_t doc_pos_at_column(const struct document *doc, size_t line, size_t column, bool nearest);
size_t doc_line_columns(const struct document *doc, size_t line);
/* The same, but for a long line just edited only an upper bound
 * (*exact false) - its exact width needs a walk of the whole line. */
size_t doc_line_columns_bound(const struct document *doc, size_t line, bool *exact);
/* The columns of [start, end), a part of one line, starting at col. */
size_t doc_columns_between(const struct document *doc, size_t start, size_t end, size_t col);

/*
 * Word wrap (columns.c). A line is cut into ROWS of at most `width`
 * columns, after the last blank that fits (or anywhere, for a word longer
 * than a row). Tabs in a row are measured from the row's start.
 *   doc_wrap_row_end      where the row starting at row_start ends (the
 *                         start of the next row, or the line's end)
 *   doc_wrap_row_start    the start of row `row` of `line`; SIZE_MAX if
 *                         the line has fewer rows
 *   doc_wrap_locate       the row of pos in its line, and that row's start
 *   doc_wrap_rows         how many rows the line takes
 */
size_t doc_wrap_row_end(const struct document *doc, size_t row_start, size_t line_end,
                        int32_t width);
size_t doc_wrap_row_start(const struct document *doc, size_t line, size_t row, int32_t width);
size_t doc_wrap_locate(const struct document *doc, size_t pos, int32_t width, size_t *row_start);
size_t doc_wrap_rows(const struct document *doc, size_t line, int32_t width);

/* The cache's side of an edit / of a whole new text (columns.c). */
void   columns_edit(struct document *doc, size_t from, size_t removed, const char *text,
                    size_t length, size_t removed_newlines, size_t added_newlines);
void   columns_reset(struct document *doc);
void   columns_free(struct document *doc);

/* The widest line: recount it all (O(text)), or a slice of about `budget`
 * bytes of it; true when the count is complete. */
void   doc_recount_widest(struct document *doc);
bool   doc_recount_widest_step(struct document *doc, size_t budget);
/* Use a different tab width (columns change everywhere). */
void   doc_set_tab_width(struct document *doc, size_t width);

/* Word boundaries: Ctrl+Left / Ctrl+Right, and the word double-click
 * selects ([*from, *to) around pos). doc_is_word_char: letters, digits,
 * '_' and every non-ASCII character (letters of every language). */
size_t doc_word_left(const struct document *doc, size_t pos);
size_t doc_word_right(const struct document *doc, size_t pos);
void   doc_word_at(const struct document *doc, size_t pos, size_t *from, size_t *to);
bool   doc_is_word_char(uint32_t c);

/* Moving: put the caret at pos; with `extend` the anchor stays (Shift),
 * else the selection collapses. keep_goal: Up/Down keep aiming at the
 * same column. */
void   doc_move(struct document *doc, size_t pos, bool extend, bool keep_goal);
void   doc_select(struct document *doc, size_t anchor, size_t caret);
/* The position `lines` lines up (<0) or down (>0) from the caret, at the
 * goal column. */
size_t doc_vertical(struct document *doc, int64_t lines);
/* Home: the first non-blank of the caret's line; there already: column 0. */
size_t doc_smart_home(const struct document *doc);
/* The whole lines the selection touches: [*from, *to), *to after the
 * last line's '\n' (or the end of the text). */
void   doc_selected_lines(const struct document *doc, size_t *from, size_t *to);

/*
 * THE editing primitive: replace [from, to) with text[0..length), as one
 * step of undo of the given kind (typing steps merge with the previous
 * one). The caret ends after the new text. 0, or a negative error with
 * the document unchanged: -EROFS (read-only), -EFBIG (would exceed
 * DOC_MAX_BYTES), -ENOMEM.
 */
int    doc_replace(struct document *doc, size_t from, size_t to, const char *text,
                   size_t length, enum undo_kind kind);
/* The same for a big replacement built by the caller in np_malloc'd
 * memory: the undo step takes it over instead of copying it (on success
 * AND on failure the document owns `text` - the caller must not free it). */
int    doc_replace_owned(struct document *doc, size_t from, size_t to, char *text,
                         size_t length);
/* The usual commands, all through doc_replace. */
int    doc_type(struct document *doc, const char *text, size_t length);
int    doc_backspace(struct document *doc);
int    doc_delete_forward(struct document *doc);
int    doc_delete_selection(struct document *doc);
/* Paste: like typing, but always its own undo step. */
int    doc_paste(struct document *doc, const char *text, size_t length);
/* Enter: a new line, indented like the caret's line when auto_indent. */
int    doc_newline(struct document *doc, bool auto_indent);
/* Tab / Shift+Tab on the selected lines: add or remove one level of
 * indentation (a tab, or tab_width spaces when `spaces`), one undo step,
 * the lines stay selected. */
int    doc_indent(struct document *doc, bool spaces);
int    doc_unindent(struct document *doc);
/* A copy of the selection (np_malloc'd, *length set); NULL with *length
 * 0 for an empty selection, NULL with *length = SIZE_MAX if out of memory. */
char  *doc_copy_selection(const struct document *doc, size_t *length);
/* Change the line ending used when saving. A document with MIXED endings
 * is normalised: every "\r\n" and lone '\r' becomes '\n' (one undo step).
 * The document is modified until saved. 0 or an edit's error. */
int    doc_set_line_ending(struct document *doc, enum line_ending eol);
void   doc_set_bom(struct document *doc, bool bom);

/* Undo / redo one step. 0, 1 if there was nothing to do, -ENOMEM. */
int    doc_undo(struct document *doc);
int    doc_redo(struct document *doc);
bool   doc_can_undo(const struct document *doc);
bool   doc_can_redo(const struct document *doc);
/* The next edit starts a new undo step (after moving the caret...). */
void   doc_seal(struct document *doc);
/* The document now matches its file. */
void   doc_mark_saved(struct document *doc);
void   doc_mark_written(struct document *doc);
void   doc_mark_saved_written(struct document *doc);
/* Forget all undo steps. */
void   doc_clear_undo(struct document *doc);

/* ------------------------------------------------- search (search.c) -- */

#define FIND_CASE      (1u << 0)        /* match upper/lower case exactly   */
#define FIND_WORD      (1u << 1)        /* whole words only                 */
#define FIND_BACKWARD  (1u << 2)        /* towards the start                */
#define FIND_WRAP      (1u << 3)        /* go on from the other end         */

/* The longest text Find / Replace take (the find bar's fields). */
#define FIND_MAX 512

/*
 * Find `needle` (UTF-8, n bytes) from `from`: forwards the first match
 * starting at or after it, backwards the last one ending at or before it.
 * Without FIND_CASE, letters match in either case (ASCII, Latin-1,
 * Greek and Cyrillic). With FIND_WRAP the search goes on from the other
 * end (*wrapped is set when it did). True if found: [*start, *end).
 */
bool   doc_find(const struct document *doc, const char *needle, size_t n, size_t from,
                unsigned flags, size_t *start, size_t *end, bool *wrapped);
/* The first match STARTING in [from, to) (it may end after `to`), forwards
 * only, no wrapping: for highlighting the matches on the screen. */
bool   doc_find_range(const struct document *doc, const char *needle, size_t n, size_t from,
                      size_t to, unsigned flags, size_t *start, size_t *end);
/* Does [start, end) match needle exactly as doc_find would? */
bool   doc_match_at(const struct document *doc, const char *needle, size_t n, size_t start,
                    unsigned flags, size_t *end);
/* Replace every match in [from, to) with `replacement`, as ONE undo step.
 * *count = matches replaced. 0 or an edit's error (nothing changed). */
int    doc_replace_all(struct document *doc, const char *needle, size_t n,
                       const char *replacement, size_t rn, unsigned flags, size_t from,
                       size_t to, size_t *count);

/* ------------------------------------------------ files (fileio.c) -- */

/*
 * Load a file into a fresh document state: on success *doc is replaced
 * (text, path, line endings, flags; undo forgotten); on failure it is
 * left exactly as it was. `detail` gets a sentence for the user either
 * way ("" if there is nothing to say): why it failed, or a warning
 * ("contains bytes that are not text - opened read-only").
 */
int  doc_load(struct document *doc, const char *path, char *detail, size_t detail_size);
int  doc_load_handle(struct document *doc, int handle, const char *path, char *detail,
                     size_t detail_size);

/*
 * Save the document to `path` SAFELY:
 *   1. write everything to a new temporary file next to it, and make sure
 *      it reached the disk (sync),
 *   2. move the old file (if any) aside to a backup name,
 *   3. move the temporary file to `path` (with the old file's permissions),
 *   4. delete the backup.
 * If anything fails, what was done is undone: the old file is never
 * lost or half-written. 0 or a negative error, with `detail` saying
 * what went wrong in words. On success the document remembers `path`
 * and is no longer modified.
 */
int  doc_save(struct document *doc, const char *path, char *detail, size_t detail_size);

/* Write the document's bytes as they go into a file (BOM, line endings)
 * to an open handle. 0 or a write error. */
int  doc_write_contents(const struct document *doc, int handle);

/* Has the file changed on the disk since it was loaded or saved? */
enum disk_change { DISK_SAME, DISK_CHANGED, DISK_GONE };
enum disk_change doc_disk_check(const struct document *doc);
/* Remember the file's current state as "ours" (after the user chose to
 * keep their version of a changed file). */
void doc_disk_refresh(struct document *doc);

/* For the self-test: make save step N fail (0 = none). 1 = writing the
 * new file (the disk is full), 2 = its sync, 3 = the replace. */
extern int np_save_fail_step;

/* A sentence for an error code, for the user ("The disk is full."). */
const char *np_error_text(int error);
/* The last part of a path ("/disk/a/b.txt" -> "b.txt"). */
const char *path_base_name(const char *path);

/* --------------------------------------- recovery file (recovery.c) -- */

/*
 * While a document has unsaved changes, Notepad writes it every so often
 * to a RECOVERY FILE in its own folder (RECOVERY_DIR, kept on the disk
 * with the settings). The file is deleted when the document is saved,
 * closed or discarded; one that is still there when Notepad starts was
 * left by a Notepad that crashed (or a machine that lost power), and
 * Notepad offers to restore it.
 */
#define RECOVERY_DIR      SETTINGS_FOLDER "/notepad-recovery"
#define RECOVERY_MAX      8             /* files offered at one start      */

struct recovery_info {
    char     file[FILE_PATH_MAX];       /* the recovery file itself         */
    char     path[FILE_PATH_MAX];       /* the document's file ("" Untitled) */
    int64_t  saved;                     /* when it was written (Unix time)  */
    uint64_t length;                    /* bytes of text                    */
};

/* This Notepad's recovery file name (by its pid). */
void recovery_own_path(char *out, size_t size);

/* Writing a recovery file a slice at a time (see recovery.c). */
struct recovery_job {
    bool     active;
    int      handle;
    char     file[FILE_PATH_MAX];
    char     temp[FILE_PATH_MAX + 8];
    uint64_t generation;                /* the document's, when started     */
    size_t   length, written;
};
/* Start: the header is written. 0 or an error (nothing left behind). */
int  recovery_job_start(struct recovery_job *job, const struct document *doc, const char *file);
/* Write up to `budget` more bytes: 1 finished (the file is in place),
 * 0 more to do, -EAGAIN the document changed (cancelled), or an error. */
int  recovery_job_step(struct recovery_job *job, const struct document *doc, size_t budget);
void recovery_job_cancel(struct recovery_job *job);
/* All of it at once. 0 or an error. */
int  recovery_write(const struct document *doc, const char *file);
/* Delete a recovery file (and an unfinished ".new" of it). */
void recovery_delete(const char *file);
/* Recovery files left by Notepads that are no longer running, oldest
 * first; returns how many (at most `max`). */
size_t recovery_find(struct recovery_info *out, size_t max);
/* Load a recovery file into *doc (modified, with the original's path and
 * format); 0 or an error (doc untouched). */
int  recovery_load(struct document *doc, const char *file, char *detail, size_t detail_size);
/* Read a recovery file's header only. */
int  recovery_read_info(const char *file, struct recovery_info *out);
/* For the self-test: the folder to use instead of RECOVERY_DIR. */
extern const char *recovery_dir;

/* ------------------------------------------- self-test (selftest.c) -- */

int  notepad_selftest(void);
/* The golden pictures (selftest.c checks their hashes): Notepad drawn as
 * the window shows it, into a new surface (freed by the caller), with a
 * made-up document and nothing read from the machine. 0 or -errno. */
enum {
    NOTEPAD_SCENE_TEXT, NOTEPAD_SCENE_MENU, NOTEPAD_SCENE_FIND, NOTEPAD_SCENE_SAVE,
    NOTEPAD_SCENE_WRAP, NOTEPAD_SCENE_COUNT
};
int  notepad_scene(int which, struct gfx_surface *out);
/* `notepad --selftest save PATH N`: a text made from N saved to PATH with
 * doc_save (the power-cut test, src/proc/safe_save_test.c). 0 or 1. */
int  notepad_save_only(const char *path, const char *number);

/* ------------------------------------------ widgets (widgets.c) -- */

/* Colours: the desktop's dark Pantheon look (look/look.h), with the
 * document on a darker "editor" ground. */
#define COLOR_TEXT          gfx_rgb(0xE8, 0xE8, 0xE8)   /* the document's text   */
#define COLOR_PAPER         LOOK_EDITOR                 /* behind it             */
#define COLOR_CONTROL_CHAR  gfx_rgb(0x70, 0x70, 0x70)   /* a control character   */
#define COLOR_SELECTION     LOOK_SELECTION
#define COLOR_SELECTION_DIM LOOK_SELECTION_DIM          /* the window is not focused */
#define COLOR_MATCH         gfx_rgba(0xF0, 0xB4, 0x3C, 0x60)    /* find: other matches */
#define COLOR_ERROR         gfx_rgb(0xFF, 0x7B, 0x72)
#define COLOR_WRAP_MARK     gfx_rgb(0x50, 0x50, 0x50)

struct fonts {
    const struct gfx_font *ui;          /* Sans 13: menus, buttons, status */
    const struct gfx_font *ui_bold;
    const struct gfx_font *text;        /* Mono: the document              */
    int32_t cell;                       /* width of one character, pixels  */
    int32_t line;                       /* height of one text row, pixels:
                                           the font's line plus LINE_GAP   */
};
extern struct fonts fonts;

/* Extra pixels between text rows (half above, half below the letters):
 * the font's own line height is tight for reading a whole page. */
#define LINE_GAP 5

/* The text sizes Notepad has (zoom steps), in pixels; 14 is 100 %. */
#define ZOOM_STEPS 5
extern const int32_t zoom_sizes[ZOOM_STEPS];
#define ZOOM_DEFAULT_SIZE 14
/* The document font of the zoom step nearest `size`; sets fonts.text,
 * fonts.cell and fonts.line. Returns the size used. */
int32_t fonts_set_text_size(int32_t size);

/* A one-line text field (dialogs, the find bar) is the shared one
 * (look/edit.h: the editing, drawn by look_field) on a buffer of
 * FIELD_MAX bytes. */
#define FIELD_MAX FILE_PATH_MAX

/* Scrollbars: the shared look's slim ones (look/look.h). */
#define SCROLLBAR_SIZE LOOK_SCROLLBAR_SIZE

/* ------------------------------------------------- the view (view.c) -- */

/* Layout constants. */
#define MENU_BAR_H   LOOK_MENU_BAR_H
#define STATUS_H     26
#define TEXT_PAD_X   10                 /* left margin inside the text area */
#define FIND_ROW_H   38                 /* one row of the find bar         */

struct view {
    const struct document *doc;         /* the document shown              */
    struct wm_window   *window;
    struct gfx_surface *surface;
    int32_t  width, height;
    bool     focused, visible;
    bool     wrap;                      /* word wrap on                    */
    int32_t  find_h;                    /* the find bar's height (0: closed) */

    /* Areas, from view_layout(). */
    struct gfx_rect menu_bar, find, text, status, corner;
    struct look_scrollbar vbar, hbar;
    int32_t  rows;                      /* whole text rows that fit        */
    int32_t  wrap_width;                /* columns per row when wrapping   */

    /* Scrolling: the first line shown (and with word wrap, its first row
     * shown) and the horizontal offset (px; always 0 with word wrap). */
    size_t   top_line;
    size_t   top_row;
    int64_t  scroll_x;

    /* Find: the matches of this text are highlighted (n = 0: none). */
    const char *highlight;
    size_t   highlight_length;
    unsigned highlight_flags;

    /* What must be repainted before the next present. */
    struct gfx_rect damage[16];
    int      damage_count;
};

void view_layout(struct view *v, const struct document *doc);
/* Note that r must be repainted / that lines [first, last] must be. */
void view_damage(struct view *v, struct gfx_rect r);
void view_damage_all(struct view *v);
void view_damage_lines(struct view *v, size_t first, size_t last);
/* Scroll so the caret shows; true if the view scrolled. */
bool view_reveal_caret(struct view *v, const struct document *doc);
/* Scroll the caret's line to the middle of the view (after a jump). */
void view_center_caret(struct view *v, const struct document *doc);
/* Scroll to (top_line, scroll_x), clamped; damages what moved. */
void view_scroll_to(struct view *v, const struct document *doc, int64_t top, int64_t x);
/* Scroll by `rows` screen rows (word wrap: rows of wrapped lines). */
void view_scroll_rows(struct view *v, const struct document *doc, int64_t rows);
/* Document position under a point of the window (clamped to the text). */
size_t view_pos_at(const struct view *v, const struct document *doc, int32_t x, int32_t y);
/* Up/Down by `rows` screen rows from the caret, at the goal column. */
size_t view_vertical(struct view *v, struct document *doc, int64_t rows);
/* Paint the editor proper (text, scrollbars) inside clip. */
void view_paint_text(struct view *v, const struct document *doc, struct gfx_rect clip);
void view_paint_scrollbars(struct view *v);
/* Word wrap on or off (keeps the caret in view). */
void view_set_wrap(struct view *v, const struct document *doc, bool wrap);

/* -------------------------------------- the application (main.c) -- */

/* Everything the menus can do (also reached by keyboard shortcuts). */
enum command {
    CMD_NONE, CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_SAVE_AS, CMD_RELOAD, CMD_EXIT,
    CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_DELETE, CMD_SELECT_ALL,
    CMD_SELECT_LINE, CMD_INDENT, CMD_UNINDENT,
    CMD_FIND, CMD_FIND_NEXT, CMD_FIND_PREVIOUS, CMD_REPLACE, CMD_GO_TO,
    CMD_WORD_WRAP, CMD_ZOOM_IN, CMD_ZOOM_OUT, CMD_ZOOM_RESET,
    CMD_EOL_LF, CMD_EOL_CRLF, CMD_EOL_CR, CMD_BOM, CMD_AUTO_INDENT, CMD_SPACES,
    CMD_RECENT_FIRST,                   /* File menu: the recent files,    */
    CMD_RECENT_LAST = CMD_RECENT_FIRST + 7, /* newest first (RECENT_MAX) */
};

/* Files opened or saved lately, remembered in the settings (recent.files)
 * and listed in the File menu. */
#define RECENT_MAX 8

/* The in-window dialogs: a message with buttons, or a path to type. */
enum dialog_kind { DIALOG_NONE, DIALOG_MESSAGE, DIALOG_PROMPT };
enum dialog_icon { ICON_INFO, ICON_WARNING, ICON_ERROR, ICON_QUESTION };
#define DIALOG_BUTTONS 3

struct dialog {
    enum dialog_kind kind;
    int              purpose;           /* what main.c does with the answer */
    enum dialog_icon icon;
    char             title[64];
    char             text[600];
    const char      *buttons[DIALOG_BUTTONS];
    int              button_count;
    int              focus;             /* the button Enter presses         */
    int              cancel;            /* the button Esc means             */
    int              hover, pressed;    /* buttons under / held by the mouse */
    struct look_edit field;             /* DIALOG_PROMPT, on field_text     */
    char             field_text[FIELD_MAX];
    char             error[200];        /* DIALOG_PROMPT: shown under it    */
    struct gfx_rect  rect;              /* where it is (dialog_layout)      */
};

/* The find bar, docked over the text: Find, and with `replace` a second
 * row for Replace. Typing searches as you type. */
enum find_part {
    FIND_NONE = -1, FIND_FIELD, REPLACE_FIELD, FIND_TOGGLE_CASE, FIND_TOGGLE_WORD,
    FIND_TOGGLE_WRAP, FIND_PREV, FIND_NEXT, FIND_REPLACE_ONE, FIND_REPLACE_ALL, FIND_CLOSE,
    FIND_PARTS
};
struct find_bar {
    bool             open;
    bool             replace;           /* the Replace row is shown         */
    int              focus;             /* FIND_FIELD or REPLACE_FIELD      */
    int              hover, pressed;    /* enum find_part under / held      */
    struct look_edit find, with;        /* on find_text, with_text          */
    char             find_text[FIELD_MAX], with_text[FIELD_MAX];
    bool             match_case, whole_word, wrap;
    bool             not_found;         /* the field turns red              */
    size_t           origin;            /* where typing-to-search starts    */
};

#define MENU_COUNT 5

struct app {
    struct document doc;
    struct view     view;
    int             menu_open;          /* -1, or which menu is down        */
    int             menu_hover;         /* item under the pointer/keyboard  */
    int             menu_bar_hover;     /* title under the pointer, or -1   */
    struct dialog   dialog;
    struct find_bar find;
    char            status[200];        /* a passing message in the status bar */
    bool            status_is_error;
    int32_t         text_size;          /* the document font's size (zoom)  */
    bool            auto_indent;        /* Enter keeps the indentation      */
    bool            insert_spaces;      /* Tab types spaces                 */
    bool            scene;              /* drawing a golden picture: no window,
                                         * no clipboard, no full screen      */
};
extern struct app app;

/* ------------------------------ menus, status bar, dialogs (chrome.c) -- */

void            menu_bar_paint(struct gfx_surface *s);
struct gfx_rect menu_title_rect(int menu);
struct gfx_rect menu_popup_rect(int menu);
/* The popup plus its shadow: what opening or closing it changes. */
struct gfx_rect menu_extent(int menu);
int             menu_title_at(int32_t x, int32_t y);
void            menu_popup_paint(struct gfx_surface *s);
void            menu_open(int menu, bool select_first);
void            menu_close(void);
/* Input while a menu is open: the command chosen, or CMD_NONE. For the
 * pointer, *consumed says whether the event was the menu's (else the
 * caller handles it as usual - a click elsewhere closes the menu AND
 * acts, like in Windows). */
enum command    menu_key(const struct input_event *e);
enum command    menu_pointer(const struct input_event *e, bool *consumed);
bool            command_enabled(enum command c);
/* Show these paths (newest first, at most RECENT_MAX) in the File menu. */
void            menu_set_recent(const char *const *paths, size_t count);

void            status_paint(struct gfx_surface *s);

/* The find bar's parts: where each is, which is under a point. */
struct gfx_rect find_part_rect(int part);
int             find_part_at(int32_t x, int32_t y);
void            find_bar_paint(struct gfx_surface *s);

/* Open a dialog (replacing any other); `buttons` are labels. */
void dialog_message(int purpose, enum dialog_icon icon, const char *title, const char *text,
                    const char *const *buttons, int count, int focus, int cancel);
void dialog_prompt(int purpose, const char *title, const char *text, const char *value);
void dialog_close(void);
void dialog_layout(void);
void dialog_paint(struct gfx_surface *s);
/* Input for the open dialog: the button chosen (0, 1, 2), or -1 if none
 * yet. Esc chooses the cancel button. */
int  dialog_key(const struct input_event *e);
int  dialog_pointer(const struct input_event *e);

#endif
