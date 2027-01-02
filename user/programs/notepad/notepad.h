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
 *     encoding.c  UTF-8, UTF-16 LE/BE and Windows-1252: detecting,
 *                 decoding and encoding again byte for byte (K559).
 *     fileio.c    loading and SAFE saving (temporary file, sync, rename),
 *                 line endings (LF / CRLF / CR), the encoding, binary
 *                 files, noticing a file changed or deleted on the disk.
 *     recovery.c  the recovery file: unsaved text written aside every so
 *                 often, offered back after a crash.
 *     selftest.c  `notepad --selftest`: exercises all of the above, and
 *                 times it on a 50 MB file.
 *
 *   THE USER INTERFACE (Kovalen UI, kui: docs/TOOLKIT.md; TK7)
 *     widgets.c   the document font at each zoom step and scale.
 *     view.c      the editor: layout, word wrap, painting only what
 *                 changed, scrolling, hit testing, its scroll bars.
 *     ui.c        the window described for kui each frame: the menus,
 *                 the find bar, the editor (a custom element kui asks
 *                 view.c to paint), the status bar, the dialogs, and
 *                 what agents read (the meaning tree).
 *     main.c      the program: arguments, settings, kui's messages (the
 *                 keyboard and mouse in the text, the menus, the File
 *                 actions, the timers), the golden pictures' scenes.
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
#include "encoding.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "settings.h"
#include "clipboard.h"
#include "kui/kui.h"

/* Notepad's own error code for a save the chosen encoding can't hold
 * (K559). The kernel never returns it (abi/errno.h has no EILSEQ); the
 * value is the usual one, which abi/errno.h leaves free. */
#ifndef EILSEQ
#define EILSEQ 84
#endif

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

/* utf8_decode and the file encodings (UTF-8, UTF-16, Windows-1252):
 * encoding.h (K559). */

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
 * program changed or deleted it (audit 18 M1-M3). The size and the
 * modified time to the nanosecond, taken together (FILE_TIMES_STAT): a
 * rewrite within the same second is seen too, and a save replaces the
 * file only while it still is this version (FILE_REPLACE_EXPECT). */
struct disk_state {
    bool     known;                 /* the fields below are valid           */
    bool     gone;                  /* no version at `path` is ours: it was
                                       deleted or moved, or restored text
                                       had none - one that appears there is
                                       another program's (DISK_CHANGED)   */
    uint64_t size;
    int64_t  modified;              /* seconds since 1970                   */
    uint32_t modified_ns;           /* ... and the nanoseconds              */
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
    enum text_encoding written_encoding;
    bool     written_no_bom;
    /* Counts every change of the text (for the recovery file). */
    uint64_t generation;

    /* About the file. */
    char     path[FILE_PATH_MAX];   /* "" = Untitled                        */
    enum line_ending eol;
    enum text_encoding encoding;    /* how the file's bytes hold the text   */
    bool     no_bom;                /* UTF-16 found without its byte order  */
                                    /* mark: saved without it too (K559)    */
    bool     read_only;             /* binary file: editing refused         */
    bool     binary;                /* holds NUL bytes                      */
    bool     file_read_only;        /* the file can't be written (Save as)  */
    size_t   invalid_utf8;          /* bytes that aren't valid UTF-8        */
    uint64_t encode_bad;            /* the last save's -EILSEQ: where       */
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
/* Swap in a new text (from fileio.c), forgetting undo; the old one freed.
 * What the old file said about itself (read-only, binary, the last
 * encoding refusal) goes with it: the loader sets its own (audit 18 L7). */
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
/* The encoding the next save writes (Format menu). */
void   doc_set_encoding(struct document *doc, enum text_encoding encoding);
/* After a save failed with -EILSEQ: which character the encoding can't
 * hold, and where ("line 3: \"😀\" (U+1F600)"). */
void   doc_encode_problem(const struct document *doc, char *out, size_t size);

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
 * Save the document to `path` SAFELY (docs/SAFE_SAVING.md, through
 * user/lib/safesave.c):
 *   1. write everything to a new private file next to it (made with
 *      FILE_EXCLUSIVE | FILE_NOFOLLOW) and make sure it reached the disk
 *      (sync), with the old file's permissions;
 *   2. put it in the old file's place in one step (file_replace): a power
 *      cut leaves the whole old file or the whole new one. Saving the
 *      document's own file, the step happens only while that file is
 *      still the version Notepad knows (FILE_REPLACE_EXPECT, audit 18
 *      M1): if another program changed it meanwhile, nothing is replaced
 *      and the error is -ESTALE, for the person to decide.
 * If anything fails the old file is untouched and the new one gone. 0 or
 * a negative error, with `detail` saying what went wrong in words. On
 * success the document remembers `path` and is no longer modified.
 */
int  doc_save(struct document *doc, const char *path, char *detail, size_t detail_size);

/* Write the document's bytes as they go into a file (byte order mark,
 * line endings, encoding) to an open handle. 0, a write error, or
 * -EILSEQ at text the encoding can't hold (doc->encode_bad: where in the
 * text; doc_encode_problem says it in words). */
int  doc_write_contents(struct document *doc, int handle);

/* Has the file changed on the disk since it was loaded or saved? While
 * disk.gone, DISK_GONE as long as nothing is there, DISK_CHANGED once a
 * file (another program's) is. */
enum disk_change { DISK_SAME, DISK_CHANGED, DISK_GONE };
enum disk_change doc_disk_check(const struct document *doc);
/* Remember the file's current state as "ours" (after the user chose to
 * keep their version of a changed file). */
void doc_disk_refresh(struct document *doc);
/* No version at the path is ours any more (it was deleted or moved):
 * keep watching it, and take whatever appears there as a change. */
void doc_disk_gone(struct document *doc);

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
    /* The document's file as Notepad knew it when the text was kept
     * (version 2 files; audit 18 M3). */
    bool     disk_line;                 /* the file said (version 2)        */
    bool     disk_known;                /* ... and there was a known version */
    uint64_t disk_size;
    int64_t  disk_modified;
    uint32_t disk_modified_ns;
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
    NOTEPAD_SCENE_WRAP, NOTEPAD_SCENE_CONTEXT, NOTEPAD_SCENE_GO_TO, NOTEPAD_SCENE_FONT,
    NOTEPAD_SCENE_COUNT
};
int  notepad_scene(int which, struct gfx_surface *out);
/* The window's self-test (selftest.c) drives the same headless app: a
 * scene with `text` (length bytes) as the file `path` (NULL: Untitled),
 * saved, the caret at the start; steps of its clock (timers, a frame);
 * describing it again after state was set from outside; and its end
 * (everything freed, the state back to nothing). The shopping list the
 * pictures show, for tests that want it. */
int  notepad_scene_open(kui_app **out, const char *text, size_t length, const char *path);
void notepad_scene_step(kui_app *a, uint64_t now);
void notepad_scene_poke(kui_app *a);
void notepad_scene_close(kui_app *a);
const char *notepad_scene_text(size_t *length);
/* A scene keeps no recovery file; a test that checks the recovery job's
 * health (audit 18 L5) gives it one. */
void notepad_scene_recovery_file(const char *file);
/* `notepad --json` into out (size bytes): its length, or -E2BIG (nothing:
 * refused whole) or -EINVAL. Reads the settings, the recent files and
 * the recovery folder; changes nothing. */
int  notepad_json(char *out, size_t size);
/* `notepad --selftest save PATH N`: a text made from N saved to PATH with
 * doc_save (the power-cut test, src/proc/safe_save_test.c). 0 or 1. */
int  notepad_save_only(const char *path, const char *number);

/* ------------------------------------------------ the fonts (widgets.c) -- */

/*
 * The document's font. Everything else Notepad shows - the menus, the
 * find bar, the status bar, the dialogs - is Kovalen UI's (kui), in the
 * person's theme, text size and scale; only the text itself is drawn
 * here, in a monospaced font so a column is a column.
 */
struct fonts {
    const struct gfx_font *text;        /* Mono: the document              */
    int32_t cell;                       /* width of one character, pixels  */
    int32_t line;                       /* height of one text row, pixels:
                                           the font's line plus the gap    */
    uint32_t scale;                     /* the window's, percent (100: 1:1) */
};
extern struct fonts fonts;

/* Extra points between text rows (half above, half below the letters):
 * the font's own line height is tight for reading a whole page. */
#define LINE_GAP 5

/* The text sizes Notepad has (zoom steps), in points; 14 is 100 %. */
#define ZOOM_STEPS 5
extern const int32_t zoom_sizes[ZOOM_STEPS];
#define ZOOM_DEFAULT_SIZE 14
/* The document font of the zoom step nearest `size`, drawn at the
 * window's `scale` (percent): sets fonts.text, .cell, .line and .scale.
 * Returns the zoom step used (in points, unscaled). */
int32_t fonts_set_text_size(int32_t size, uint32_t scale);
/* The size the font pack has nearest `size` (points; one of zoom_sizes). */
int32_t fonts_nearest_size(int32_t size);
/* Points to pixels at the font's scale. */
int32_t np_px(int32_t points);

/* ------------------------------------------------- the editor (view.c) -- */

/* Layout, in points. */
#define TEXT_PAD_X     10               /* left margin inside the text area */
#define SCROLLBAR_SIZE 12               /* the gutter a thin bar sits in    */

/* The thin overlay scroll bars of kui's look (DEFAULT_LOOK batch 2 B):
 * a 4-point thumb with round ends on the paper, 6 points and a faint
 * track under the pointer, brighter while dragged. */
enum scroll_part {
    SCROLL_NONE, SCROLL_PAGE_BACK, SCROLL_PAGE_FORWARD, SCROLL_THUMB,
};
struct scrollbar {
    struct gfx_rect rect;               /* in the editor; empty: not shown  */
    bool     vertical;
    int64_t  total, visible, position;
    enum scroll_part hot;               /* under the pointer / pressed      */
    bool     pressed;
};
struct gfx_rect  scrollbar_thumb(const struct scrollbar *sb);
enum scroll_part scrollbar_hit(const struct scrollbar *sb, int32_t x, int32_t y);
/* The position that puts the thumb's start at pixel `at` along the bar. */
int64_t          scrollbar_position_at(const struct scrollbar *sb, int32_t at);

/*
 * The editor: the text, its scroll bars, in the editor element's own
 * pixels (0,0 its top left; kui places it under the menu and find bars).
 */
struct view {
    const struct document *doc;         /* the document shown              */
    struct gfx_surface *surface;        /* while painting: the element's   */
    int32_t  width, height;             /* the element's size, pixels      */
    bool     focused;                   /* the text has the keys           */
    bool     searching;                 /* ...or the find bar: the match is
                                           still shown as the selection   */
    bool     wrap;                      /* word wrap on                    */

    /* Areas, from view_layout(). */
    struct gfx_rect text, corner;
    struct scrollbar vbar, hbar;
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

    /* The theme's colours for the text (view_set_colors). */
    uint32_t paper, ink, control, selection, selection_away, match, wrap_mark;
    uint32_t ink_selected;              /* the text on a selection: the ink, or
                                           black on high contrast's cyan (TK9) */
    uint32_t scroll_thumb, scroll_near, scroll_drag, scroll_track;

    /* What must be repainted: kui is given these as the element's changed
     * parts, so typing a letter repaints one row. */
    struct gfx_rect damage[16];
    int      damage_count;
};

void view_layout(struct view *v, const struct document *doc);
/* The theme's colours (kui_theme_color), set by the painter. */
void view_set_colors(struct view *v, const struct kui_theme *theme);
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
/* Document position under a point of the editor (clamped to the text). */
size_t view_pos_at(const struct view *v, const struct document *doc, int32_t x, int32_t y);
/* Up/Down by `rows` screen rows from the caret, at the goal column. */
size_t view_vertical(struct view *v, struct document *doc, int64_t rows);
/* Paint the text (and its scroll bars) inside clip, on v->surface. */
void view_paint_text(struct view *v, const struct document *doc, struct gfx_rect clip);
void view_paint_scrollbars(struct view *v);
/* Word wrap on or off (keeps the caret in view). */
void view_set_wrap(struct view *v, const struct document *doc, bool wrap);
/* The screen rows shown, for the meaning tree (agents read the text
 * there): at most `max`, each [start, end) of the document; how many. */
int  view_rows_shown(const struct view *v, const struct document *doc, size_t *starts,
                     size_t *ends, int max);
/* Where the caret is drawn (its top, in the editor) and how high; false
 * when it is not on the screen. */
bool view_caret_point(const struct view *v, const struct document *doc, int32_t *x, int32_t *y,
                      int32_t *h);

/* ------------------------------------------- the application (main.c) -- */

/* Everything the menus can do (also reached by keyboard shortcuts). */
enum command {
    CMD_NONE, CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_SAVE_AS, CMD_RELOAD, CMD_EXIT,
    CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_DELETE, CMD_SELECT_ALL,
    CMD_SELECT_LINE, CMD_INDENT, CMD_UNINDENT,
    CMD_FIND, CMD_FIND_NEXT, CMD_FIND_PREVIOUS, CMD_REPLACE, CMD_GO_TO,
    CMD_WORD_WRAP, CMD_ZOOM_IN, CMD_ZOOM_OUT, CMD_ZOOM_RESET,
    CMD_EOL_LF, CMD_EOL_CRLF, CMD_EOL_CR,
    /* Format, the encoding: in enum text_encoding's order */
    CMD_ENC_UTF8, CMD_ENC_UTF8_BOM, CMD_ENC_UTF16LE, CMD_ENC_UTF16BE, CMD_ENC_CP1252,
    CMD_AUTO_INDENT, CMD_SPACES,
    CMD_TIME_DATE, CMD_STATUS_BAR, CMD_FONT,
    CMD_RECENT_FIRST,                   /* File menu: the recent files,    */
    CMD_RECENT_LAST = CMD_RECENT_FIRST + 7, /* newest first (RECENT_MAX) */
    CMD_COUNT
};

/* Files opened or saved lately, remembered in the settings (recent.files)
 * and listed in the File menu. */
#define RECENT_MAX 8

/* The dialogs (kui dialogs over the dimmed window): a message with
 * buttons, or a line to type. */
enum dialog_kind { DIALOG_NONE, DIALOG_MESSAGE, DIALOG_PROMPT };
enum dialog_icon { ICON_INFO, ICON_WARNING, ICON_ERROR, ICON_QUESTION };
#define DIALOG_BUTTONS 3
/* The field of a prompt holds a path (or a line number). */
#define FIELD_MAX FILE_PATH_MAX

struct dialog {
    enum dialog_kind kind;
    int              purpose;           /* what main.c does with the answer */
    enum dialog_icon icon;
    char             title[64];
    char             text[600];
    const char      *buttons[DIALOG_BUTTONS];
    int              button_count;
    int              focus;             /* the default button (Enter)       */
    int              cancel;            /* the button Esc means             */
    bool             person_only;       /* it decides about the person's
                                           work: agents can't answer it   */
    char             field[FIELD_MAX];  /* DIALOG_PROMPT                    */
    char             error[200];        /* DIALOG_PROMPT: shown under it    */
    uint64_t         generation;        /* a new dialog is a new layer      */
};

/* The find bar, docked over the text: Find, and with `replace` a second
 * row for Replace. Typing searches as you type. */
struct find_bar {
    bool             open;
    bool             replace;           /* the Replace row is shown         */
    char             find[FIND_MAX + 1], with[FIND_MAX + 1];
    size_t           find_length, with_length;
    bool             match_case, whole_word, wrap;
    bool             not_found;
    size_t           origin;            /* where typing-to-search starts    */
};

#define MENU_COUNT 5

/* What the window's elements send (kui_msg.msg). */
enum message {
    MSG_NONE, MSG_CLOSE, MSG_KEYS, MSG_CHOICES, MSG_EDITOR, MSG_MENU_TITLE, MSG_MENU_CLOSE,
    MSG_COMMAND, MSG_FIND_TEXT, MSG_WITH_TEXT, MSG_FIND_CASE, MSG_FIND_WORD, MSG_FIND_WRAP,
    MSG_FIND_PREVIOUS, MSG_FIND_NEXT, MSG_FIND_CLOSE, MSG_REPLACE_ONE, MSG_REPLACE_ALL,
    MSG_DIALOG, MSG_DIALOG_BUTTON, MSG_DIALOG_FIELD, MSG_CHOOSER, MSG_TICK, MSG_FOCUS, MSG_SHOWN,
    MSG_FONT, MSG_FONT_SIZE, MSG_FONT_WRAP, MSG_FONT_OK, MSG_FONT_CANCEL,
    MSG_TERMINATE,          /* kui 1.15: ended from outside (SIGTERM; audit 18 H1) */
    MSG_TEST_READY,         /* --selftest terminate: the loop runs (a timer) */
};

/* Format > Font: the choice being made (applied on OK). The font pack
 * (user/gfx/font.h) has the document's family, JetBrains Mono, in one
 * style and the sizes FONT_SIZES; Inter (Sans, and its SemiBold) is
 * proportional, which the editor's grid of columns can't lay out yet
 * (K560), so the dialog shows them unavailable and says why. */
struct font_dialog {
    bool             open;
    int32_t          size;              /* points: one of zoom_sizes        */
    bool             wrap;              /* word wrap, as View/Format has it */
    uint64_t         generation;        /* a new dialog is a new layer      */
};

/* Who gets the keys next (app.want_focus; a field that just appeared is
 * laid out a frame later). */
enum focus_target { FOCUS_NONE, FOCUS_TEXT, FOCUS_FIND, FOCUS_WITH, FOCUS_DIALOG, FOCUS_FONT };

struct app {
    kui_app        *kui;                /* NULL: not running (a core test)  */
    struct document doc;
    struct view     view;
    int             menu_open;          /* -1, or which menu is down        */
    uint64_t        menu_generation;
    struct dialog   dialog;
    struct find_bar find;
    struct font_dialog font;
    int32_t         font_size;          /* Format > Font: the base size, pt;
                                           zoom (text_size) is on top      */
    char            status[200];        /* a passing message in the status bar */
    bool            status_is_error;
    /* Audit 18 L5: the recovery file couldn't be written RECOVERY_FAILS_SAY
     * times in a row (why, in words): the status bar says so until a
     * write succeeds, so nobody believes their text is kept when it isn't. */
    int             recovery_fails;
    char            recovery_problem[120];
    bool            status_bar;         /* shown (View > Status bar)        */
    int32_t         text_size;          /* the size shown: font_size zoomed */
    bool            auto_indent;        /* Enter keeps the indentation      */
    bool            insert_spaces;      /* Tab types spaces                 */
    bool            window_active;      /* the window has the keyboard      */
    enum focus_target want_focus;
    int             focus_tries;        /* ...tried this often (not laid out) */
    bool            select_field;       /* ...and its text all selected     */
    bool            context_open;       /* the edit menu at (x, y), window px */
    int32_t         context_x, context_y;
    size_t          start_line;         /* FILE:LINE, once the editor is sized */
    int32_t         window_w, window_h; /* the window, points (remembered)  */
    uint32_t        scale;              /* the window's, percent            */
    uint64_t        painted;            /* the editor's painter ran         */
    uint64_t        damage_for;         /* ...the damage below is since     */
    uint64_t        editor_version;     /* its painter's version            */
    struct gfx_rect changed[16];        /* the editor's parts to repaint    */
    int             changed_count;      /* 0 with changed_all: all of it    */
    bool            changed_all;
    bool            scene;              /* drawing a golden picture: no
                                           clipboard, no machine, fixed time */
    uint64_t        scene_now;          /* a scene's (and a self-test's) clock */
    bool            scene_chooser;      /* the test plays the file chooser  */
    uint32_t        scene_requests;     /* ...its requests so far           */
    char            scene_log[256];     /* what a scene would have done      */
};
extern struct app app;

/* The clock the app runs on: uptime_ms, or a scene's made-up one. */
uint64_t app_now(void);
/* The menus' contents (main.c): enabled, checked, the label. */
/* The commands an agent may not run (ui.c's header says why): their
 * menu items are KUI_PERSON_ONLY, and execute() refuses an agent's. */
bool command_person_only(enum command c);
/* The File menu's label of recent file `number` (from 1): "N  path", or
 * with a long path "N  …" and its end, cut between characters. */
#define RECENT_LABEL_MAX 72
void recent_label(char *out, size_t size, size_t number, const char *path);
bool command_enabled(enum command c);
bool command_checked(enum command c);
/* Open `path` in the window as File > Open does (true), or say why not
 * in detail (false: the document is unchanged). */
bool app_open_file(const char *path, char *detail, size_t size);
/* `path` was opened or saved: first in the recent files (and in the
 * settings, if there are any). */
void app_remember_file(const char *path);
/* The recent files, newest first; how many. */
size_t app_recent(const char *const **paths);
/* The status bar's left part: a passing message, else the document's
 * state; *error when it is an error. */
const char *app_status_text(bool *error);
/* The kui app's description, for kui_run_app and the scenes. */
struct kui_app_def notepad_app_def(int32_t width, int32_t height);
void notepad_update(kui_app *a, void *state, const struct kui_msg *m, void *user);

/* ------------------------------------------- the window (ui.c) -- */

void    notepad_view(kui_ui *ui, const void *state, void *user);
/* The ids the program and its tests need. */
kui_id  ui_root_id(void);
kui_id  ui_editor_id(void);
kui_id  ui_find_field_id(void);
kui_id  ui_with_field_id(void);
kui_id  ui_menu_title_id(int menu);
kui_id  ui_menu_item_id(enum command c);
kui_id  ui_dialog_id(void);
kui_id  ui_dialog_button_id(int index);
kui_id  ui_dialog_field_id(void);
kui_id  ui_font_dialog_id(void);
kui_id  ui_font_size_id(int32_t size);
kui_id  ui_font_wrap_id(void);
kui_id  ui_font_ok_id(void);
kui_id  ui_context_item_id(enum command c);

#endif
