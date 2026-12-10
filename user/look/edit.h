/*
 * edit.h - the editing behind a one-line text field, for any program.
 *
 * look.h draws a field (look_field) and says where a click lands in it
 * (look_field_offset); this is the other half - what the keys do: moving
 * the caret by characters (UTF-8), Shift to select, Home / End, typing
 * over the selection, Backspace / Delete, Ctrl+A to select all, and
 * Ctrl+C / X / V with the system clipboard (one line of it). Enter, Esc
 * and Tab are left to the owner: they mean different things in each
 * place. A press puts the caret where it was clicked (look_edit_click),
 * and the same call with `extend` while the button is held selects by
 * dragging.
 *
 * It was Notepad's field editing, lifted here for the desktop's in-place
 * rename; every one-line field of the desktop, Files, Notepad and
 * Settings edits with it now (PLAN.md K264, K300).
 *
 * The text lives in the caller's buffer, so a field can be as long as
 * its use needs (a file name: FILE_NAME_MAX, a path: FILE_PATH_MAX, a
 * Wi-Fi key: 72 bytes). Nothing is allocated but a paste's copy of the
 * clipboard, and nothing is kept outside the struct.
 *
 * Two flags, set in `flags` after look_edit_init (look_edit_set keeps
 * them), change a field for what it holds:
 *   LOOK_EDIT_ASCII   only printable ASCII is typed or pasted (other
 *                     characters are left out): Settings' fields, whose
 *                     text goes to the shell (account names, passwords).
 *   LOOK_EDIT_SECRET  a password: drawn as dots (look_field's
 *                     LOOK_SECRET), and Ctrl+C / Ctrl+X don't copy it.
 * Bytes past the text are kept zero as it shrinks, so a password's
 * deleted characters don't stay behind in the buffer.
 */
#ifndef LOOK_EDIT_H
#define LOOK_EDIT_H

#include "kovalen.h"
#include "look/look.h"

struct look_edit {
    char  *text;            /* the caller's buffer, always '\0'-ended    */
    size_t size;            /* its bytes                                 */
    size_t limit;           /* the most bytes of text (0: size - 1)      */
    size_t length;          /* bytes now                                 */
    size_t cursor;          /* the caret, a byte offset                  */
    size_t anchor;          /* the selection's other end: [min, max)     */
    unsigned flags;         /* LOOK_EDIT_* (0 after look_edit_init)      */
};

#define LOOK_EDIT_ASCII  (1u << 0)  /* printable ASCII only              */
#define LOOK_EDIT_SECRET (1u << 1)  /* dots, and no copying out          */

/* An empty field on the array `buffer` (all of it), for a static
 * struct's initializer: usable without look_edit_init. The array must
 * start zeroed (a static one is). */
#define LOOK_EDIT_ON(buffer) { .text = (buffer), .size = sizeof (buffer) }

/* Use `buffer` (`size` bytes) for the text, at most `limit` bytes of it
 * (0: as much as fits), and start with `text` (cut at a character edge
 * if longer), the caret at its end and nothing selected. */
void look_edit_init(struct look_edit *e, char *buffer, size_t size, size_t limit,
                    const char *text);
/* Replace the text with `text` (cut as look_edit_init does; it may be
 * the field's own text), the caret at its end and nothing selected. The
 * buffer, the limit and the flags stay. */
void look_edit_set(struct look_edit *e, const char *text);
/* Select [from, to): the caret goes to `to` (both kept within the text). */
void look_edit_select(struct look_edit *e, size_t from, size_t to);
/* A key: true if the text, the caret or the selection changed. */
bool look_edit_key(struct look_edit *e, const struct input_event *ev);
/* The caret where x was clicked in the field drawn in r (look_field's
 * rectangle); with `extend` the anchor stays (Shift+click, dragging).
 * A field an app draws itself places the caret with look_text_offset
 * (look.h) and look_edit_select. */
void look_edit_click(struct look_edit *e, struct gfx_rect r, int32_t x, bool extend);
/* look_field for it (the frame, the text, the selection, the caret). */
void look_edit_draw(struct gfx_surface *s, struct gfx_rect r, const struct look_edit *e,
                    const char *placeholder, unsigned flags);

#endif
