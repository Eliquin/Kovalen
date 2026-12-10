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
 * It is Notepad's field editing (notepad/widgets.c), lifted here so the
 * desktop's in-place rename uses the same code; Files, Notepad and
 * Settings still have copies of their own (PLAN.md K300).
 *
 * The text lives in the caller's buffer, so a field can be as long as
 * its use needs (a file name: FILE_NAME_MAX). Nothing is allocated but a
 * paste's copy of the clipboard, and nothing is kept outside the struct.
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
};

/* Use `buffer` (`size` bytes) for the text, at most `limit` bytes of it
 * (0: as much as fits), and start with `text` (cut at a character edge
 * if longer), the caret at its end and nothing selected. */
void look_edit_init(struct look_edit *e, char *buffer, size_t size, size_t limit,
                    const char *text);
/* Select [from, to): the caret goes to `to` (both kept within the text). */
void look_edit_select(struct look_edit *e, size_t from, size_t to);
/* A key: true if the text, the caret or the selection changed. */
bool look_edit_key(struct look_edit *e, const struct input_event *ev);
/* The caret where x was clicked in the field drawn in r (look_field's
 * rectangle); with `extend` the anchor stays (Shift+click, dragging). */
void look_edit_click(struct look_edit *e, struct gfx_rect r, int32_t x, bool extend);
/* look_field for it (the frame, the text, the selection, the caret). */
void look_edit_draw(struct gfx_surface *s, struct gfx_rect r, const struct look_edit *e,
                    const char *placeholder, unsigned flags);

#endif
