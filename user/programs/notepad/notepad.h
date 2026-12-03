/*
 * notepad.h - the pieces of Notepad, the LearnOS plain-text editor, and
 * how they fit together.
 *
 * Notepad is split in two halves that know nothing about each other's
 * insides:
 *
 *   THE EDITING CORE (no drawing, no window - testable on its own)
 *     buffer.c    the text itself: a GAP BUFFER of bytes plus an index of
 *                 where every line starts, both cheap to edit anywhere.
 *     document.c  a buffer with a caret, a selection, undo/redo and the
 *                 editing commands (type, delete, move by word...).
 *     fileio.c    loading and SAFE saving (temporary file + rename),
 *                 line endings (LF / CRLF), byte order mark, binary files.
 *     selftest.c  `notepad --selftest`: exercises all of the above.
 *
 *   THE USER INTERFACE
 *     widgets.c   small controls drawn in the Windows 7 style: buttons,
 *                 a one-line text field, scrollbars, menus, dialogs.
 *     view.c      the editor's window: layout, painting only what changed,
 *                 scrolling, hit testing.
 *     main.c      the program: arguments, the event loop, keyboard and
 *                 mouse commands, the File/Edit actions and their dialogs.
 *
 * TEXT MODEL
 * The document is a sequence of BYTES holding UTF-8 text. Lines are
 * separated by a single '\n' inside the editor, whatever the file used:
 * a CRLF file has its '\r's removed when loaded and put back when saved
 * (see fileio.c), so the editing code never has to think about them.
 * Bytes that are not valid UTF-8 are kept exactly as they are and shown
 * as one replacement character each, so a file the editor doesn't fully
 * understand is still saved back byte for byte.
 *
 * Every position in the document is a byte offset (size_t). The caret is
 * always on a character boundary: the editing commands move by whole
 * characters (utf8_next / utf8_prev below).
 *
 * ERRORS follow the LearnOS convention: 0 or a negative -E... code.
 * Nothing in the core ever aborts: out of memory, a full disk or a file
 * that is too big is reported to the caller and leaves the document
 * exactly as it was.
 */
#ifndef NOTEPAD_H
#define NOTEPAD_H

#include "learnos.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "settings.h"

/* ------------------------------------------------------------ limits -- */

/* The biggest document Notepad edits: 4 MiB of text. Bigger files are
 * refused with a clear message (they would make every full-document
 * operation - loading, saving, undoing "select all + delete" - slow, and
 * Notepad is not meant for logs of that size). It also lets the line
 * index store offsets as 32-bit numbers, halving its memory. */
#define DOC_MAX_BYTES   (4u * 1024 * 1024)

/* A tab moves the next character to the next multiple of this column. */
#define TAB_WIDTH       4

/* Undo keeps at most this many bytes of old and new text (and at most
 * UNDO_MAX_RECORDS steps); beyond that the OLDEST steps are forgotten. */
#define UNDO_MAX_BYTES    (8u * 1024 * 1024)
#define UNDO_MAX_RECORDS  4096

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
 * Typing in a 4 MiB file is as fast as in an empty one.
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
 * in its first `length`) as the whole text, building the line index.
 * -ENOMEM (and nothing taken: the caller still owns data) if the index
 * can't be allocated. */
int    tb_adopt(struct text_buffer *tb, char *data, size_t length, size_t capacity);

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

/* -------------------------------------------- the document (document.c) -- */

enum line_ending {
    EOL_LF,         /* '\n' (Unix, LearnOS)                                 */
    EOL_CRLF,       /* "\r\n" (Windows): the '\r's are removed in the buffer */
    EOL_MIXED,      /* both kinds: kept as LF, the '\r's stay in the text   */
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

struct document {
    struct text_buffer text;
    size_t   caret;                 /* where typing goes                    */
    size_t   anchor;                /* the other end of the selection       */
    int64_t  goal_column;           /* for Up/Down: the column to aim at (-1: the caret's) */

    /* Undo: records[0..undo_position) can be undone, the rest redone. */
    struct undo_record *records;
    size_t   record_count, record_capacity, undo_position;
    size_t   undo_bytes;            /* text held by all records             */
    /* The undo position at the last save; modified = we are elsewhere.
     * save_point_lost: that state can't be reached any more. */
    size_t   save_point;
    bool     save_point_lost;

    /* About the file. */
    char     path[FILE_PATH_MAX];   /* "" = Untitled                        */
    enum line_ending eol;
    bool     bom;                   /* starts with a UTF-8 byte order mark  */
    bool     read_only;             /* binary file: editing refused         */
    bool     binary;                /* holds NUL bytes                      */
    size_t   invalid_utf8;          /* bytes that aren't valid UTF-8        */

    /* What the last edit changed, for redrawing just that. */
    size_t   change_line;           /* first line touched                   */
    bool     change_multiline;      /* lines were added or removed          */

    /* The widest line, in columns, for the horizontal scrollbar. Edits
     * only ever widen it; when text is removed it may be too big, and
     * widest_stale asks for a full recount when the editor is idle. */
    size_t   widest;
    bool     widest_stale;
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

/* Characters and columns. */
size_t doc_next_char(const struct document *doc, size_t pos);
size_t doc_prev_char(const struct document *doc, size_t pos);
/* The column of pos in its line (tabs expanded, each character one). */
size_t doc_column(const struct document *doc, size_t pos);
/* The position in `line` closest to `column` (rounding to the nearest
 * character edge when `nearest`, else the last one not past it). */
size_t doc_pos_at_column(const struct document *doc, size_t line, size_t column, bool nearest);
/* Width of a line in columns. */
size_t doc_line_columns(const struct document *doc, size_t line);
/* Recount the widest line (O(text)); clears widest_stale. */
void   doc_recount_widest(struct document *doc);

/* Word boundaries: Ctrl+Left / Ctrl+Right, and the word double-click
 * selects ([*from, *to) around pos). */
size_t doc_word_left(const struct document *doc, size_t pos);
size_t doc_word_right(const struct document *doc, size_t pos);
void   doc_word_at(const struct document *doc, size_t pos, size_t *from, size_t *to);

/* Moving: put the caret at pos; with `extend` the anchor stays (Shift),
 * else the selection collapses. keep_goal: Up/Down keep aiming at the
 * same column. */
void   doc_move(struct document *doc, size_t pos, bool extend, bool keep_goal);
void   doc_select(struct document *doc, size_t anchor, size_t caret);
/* The position `lines` lines up (<0) or down (>0) from the caret, at the
 * goal column. */
size_t doc_vertical(struct document *doc, int64_t lines);

/*
 * THE editing primitive: replace [from, to) with text[0..length), as one
 * step of undo of the given kind (typing steps merge with the previous
 * one). The caret ends after the new text. 0, or a negative error with
 * the document unchanged: -EROFS (read-only), -EFBIG (would exceed
 * DOC_MAX_BYTES), -ENOMEM.
 */
int    doc_replace(struct document *doc, size_t from, size_t to, const char *text,
                   size_t length, enum undo_kind kind);
/* The usual commands, all through doc_replace. */
int    doc_type(struct document *doc, const char *text, size_t length);
int    doc_backspace(struct document *doc);
int    doc_delete_forward(struct document *doc);
int    doc_delete_selection(struct document *doc);
/* Paste: like typing, but always its own undo step. */
int    doc_paste(struct document *doc, const char *text, size_t length);
/* A copy of the selection (np_malloc'd, *length set); NULL with *length
 * 0 for an empty selection, NULL with *length = SIZE_MAX if out of memory. */
char  *doc_copy_selection(const struct document *doc, size_t *length);

/* Undo / redo one step. 0, 1 if there was nothing to do, -ENOMEM. */
int    doc_undo(struct document *doc);
int    doc_redo(struct document *doc);
bool   doc_can_undo(const struct document *doc);
bool   doc_can_redo(const struct document *doc);
/* The next edit starts a new undo step (after moving the caret...). */
void   doc_seal(struct document *doc);
/* The document now matches its file. */
void   doc_mark_saved(struct document *doc);
/* Forget all undo steps. */
void   doc_clear_undo(struct document *doc);

/* ------------------------------------------------ files (fileio.c) -- */

/*
 * Load a file into a fresh document state: on success *doc is replaced
 * (text, path, line endings, flags; undo forgotten); on failure it is
 * left exactly as it was. `detail` gets a sentence for the user either
 * way ("" if there is nothing to say): why it failed, or a warning
 * ("contains bytes that are not text - opened read-only").
 */
int  doc_load(struct document *doc, const char *path, char *detail, size_t detail_size);

/*
 * Save the document to `path` SAFELY:
 *   1. write everything to a new temporary file next to it,
 *   2. move the old file (if any) aside to a backup name,
 *   3. move the temporary file to `path`,
 *   4. delete the backup.
 * If anything fails, what was done is undone: the old file is never
 * lost or half-written. 0 or a negative error, with `detail` saying
 * what went wrong in words. On success the document remembers `path`
 * and is no longer modified.
 */
int  doc_save(struct document *doc, const char *path, char *detail, size_t detail_size);

/* For the self-test: make save step N fail (0 = none). 1 = writing the
 * temporary file, 2 = moving the old file aside, 3 = the final rename. */
extern int np_save_fail_step;

/* A sentence for an error code, for the user ("The disk is full."). */
const char *np_error_text(int error);
/* The last part of a path ("/disk/a/b.txt" -> "b.txt"). */
const char *path_base_name(const char *path);

/* ------------------------------------------- self-test (selftest.c) -- */

int  notepad_selftest(void);

/* ------------------------------------------ widgets (widgets.c) -- */

/* Colours: Windows 7's. */
#define COLOR_TEXT          gfx_rgb(0x1E, 0x1E, 0x1E)
#define COLOR_TEXT_GREY     gfx_rgb(0x6D, 0x6D, 0x6D)
#define COLOR_DISABLED      gfx_rgb(0xA0, 0xA0, 0xA0)
#define COLOR_WINDOW        gfx_rgb(0xF0, 0xF0, 0xF0)
#define COLOR_PAPER         gfx_rgb(0xFF, 0xFF, 0xFF)
#define COLOR_SELECTION     gfx_rgb(0x33, 0x99, 0xFF)
#define COLOR_SELECTION_DIM gfx_rgb(0xCC, 0xD9, 0xEA)
#define COLOR_ERROR         gfx_rgb(0xC4, 0x2B, 0x1C)

struct fonts {
    const struct gfx_font *ui;          /* Sans 13: menus, buttons, status */
    const struct gfx_font *ui_bold;
    const struct gfx_font *text;        /* Mono: the document              */
    int32_t cell;                       /* width of one character, pixels  */
};
extern struct fonts fonts;

void fill_round_gradient(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                         uint32_t top, uint32_t bottom);
void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label, bool hover,
                 bool pressed, bool is_default);
void draw_hover(struct gfx_surface *s, struct gfx_rect r);
void draw_arrow(struct gfx_surface *s, struct gfx_rect r, int direction, uint32_t color);

/* A one-line text field (dialogs: the path to open or save as). */
#define FIELD_MAX FILE_PATH_MAX
struct text_field {
    char   text[FIELD_MAX];
    size_t length;
    size_t cursor;
    size_t anchor;                      /* selection: [min, max) of the two */
};
void field_set(struct text_field *f, const char *text);
/* A key for the field: true if it changed (text or cursor). */
bool field_key(struct text_field *f, const struct input_event *e);
void field_click(struct text_field *f, struct gfx_rect r, int32_t x, bool extend);
void field_draw(struct gfx_surface *s, struct gfx_rect r, const struct text_field *f,
                bool focused);

/* Scrollbars. A scrollbar shows `visible` of `total` units starting at
 * `position`; `vertical` or horizontal. */
#define SCROLLBAR_SIZE 17
enum scroll_part { SCROLL_NONE, SCROLL_BACK, SCROLL_FORWARD, SCROLL_PAGE_BACK,
                   SCROLL_PAGE_FORWARD, SCROLL_THUMB };
struct scrollbar {
    struct gfx_rect rect;               /* empty = not shown               */
    bool     vertical;
    int64_t  total, visible, position;
    enum scroll_part hot;               /* under the pointer / pressed     */
    bool     pressed;
};
struct gfx_rect scrollbar_thumb(const struct scrollbar *sb);
enum scroll_part scrollbar_hit(const struct scrollbar *sb, int32_t x, int32_t y);
/* The position that puts the thumb's start at pixel `at` along the bar. */
int64_t scrollbar_position_at(const struct scrollbar *sb, int32_t at);
void scrollbar_draw(struct gfx_surface *s, const struct scrollbar *sb);

/* ------------------------------------------------- the view (view.c) -- */

/* Layout constants. */
#define MENU_BAR_H   24
#define STATUS_H     24
#define TEXT_PAD_X   6                  /* left margin inside the text area */

struct view {
    struct wm_window   *window;
    struct gfx_surface *surface;
    int32_t  width, height;
    bool     focused, visible;

    /* Areas, from view_layout(). */
    struct gfx_rect menu_bar, text, status, corner;
    struct scrollbar vbar, hbar;
    int32_t  rows;                      /* whole text rows that fit        */

    /* Scrolling: the first line shown and the horizontal offset (px). */
    size_t   top_line;
    int64_t  scroll_x;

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
/* Scroll to (top_line, scroll_x), clamped; damages what moved. */
void view_scroll_to(struct view *v, const struct document *doc, int64_t top, int64_t x);
/* Document position under a point of the window (clamped to the text). */
size_t view_pos_at(const struct view *v, const struct document *doc, int32_t x, int32_t y);
/* Paint the editor proper (text, scrollbars) inside clip. */
void view_paint_text(struct view *v, const struct document *doc, struct gfx_rect clip);
void view_paint_scrollbars(struct view *v);

/* -------------------------------------- the application (main.c) -- */

/* Everything the menus can do (also reached by keyboard shortcuts). */
enum command {
    CMD_NONE, CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_SAVE_AS, CMD_EXIT,
    CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_DELETE, CMD_SELECT_ALL,
    CMD_RECENT_FIRST,                   /* File menu: the recent files,    */
    CMD_RECENT_LAST = CMD_RECENT_FIRST + 3, /* newest first (RECENT_MAX) */
};

/* Files opened or saved lately, remembered in the settings (recent.files)
 * and listed in the File menu. */
#define RECENT_MAX 4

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
    struct text_field field;            /* DIALOG_PROMPT                    */
    char             error[200];        /* DIALOG_PROMPT: shown under it    */
    struct gfx_rect  rect;              /* where it is (dialog_layout)      */
};

#define MENU_COUNT 2

struct app {
    struct document doc;
    struct view     view;
    char           *clipboard;          /* Cut/Copy put text here           */
    size_t          clipboard_length;
    int             menu_open;          /* -1, or which menu is down        */
    int             menu_hover;         /* item under the pointer/keyboard  */
    int             menu_bar_hover;     /* title under the pointer, or -1   */
    struct dialog   dialog;
    char            status[200];        /* a passing message in the status bar */
    bool            status_is_error;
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
