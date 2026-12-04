/*
 * widgets.c - the one-line text field of Notepad's dialogs: the path to
 * open or save as.
 *
 * Only the EDITING is here (moving the cursor, selecting, typing UTF-8,
 * deleting). How it looks - and every other control Notepad draws: the
 * menus, the buttons, the slim scroll bars - comes from the shared
 * library look/look.h, the desktop's dark, flat Pantheon look, so
 * Notepad matches the other apps and the window frame around it. The
 * field is a plain struct plus functions; it keeps no hidden state and
 * allocates nothing, so it can't fail.
 */
#include "notepad.h"

struct fonts fonts;

/* -------------------------------------------------------- text field -- */

static size_t field_prev(const struct text_field *f, size_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && ((uint8_t)f->text[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static size_t field_next(const struct text_field *f, size_t at)
{
    if (at >= f->length)
        return f->length;
    at++;
    while (at < f->length && ((uint8_t)f->text[at] & 0xC0) == 0x80)
        at++;
    return at;
}

void field_set(struct text_field *f, const char *text)
{
    strlcpy(f->text, text, sizeof f->text);
    f->length = strlen(f->text);
    f->cursor = f->length;
    f->anchor = 0;                      /* all selected: typing replaces it */
}

/* Remove the selection; true if there was one. */
static bool field_delete_selection(struct text_field *f)
{
    size_t a = f->anchor < f->cursor ? f->anchor : f->cursor;
    size_t b = f->anchor < f->cursor ? f->cursor : f->anchor;
    if (a == b)
        return false;
    memmove(f->text + a, f->text + b, f->length - b + 1);
    f->length -= b - a;
    f->cursor = f->anchor = a;
    return true;
}

bool field_key(struct text_field *f, const struct input_event *e)
{
    if (e->type != INPUT_EVENT_KEY || e->action == KEY_ACTION_RELEASE)
        return false;
    size_t old_cursor = f->cursor, old_anchor = f->anchor, old_length = f->length;
    bool shift = e->modifiers & MOD_SHIFT;
    bool ctrl = e->modifiers & MOD_CTRL;
    size_t to = f->cursor;
    bool move = true;
    switch (e->key) {
    case KEY_LEFT:  to = field_prev(f, f->cursor); break;
    case KEY_RIGHT: to = field_next(f, f->cursor); break;
    case KEY_HOME:  to = 0; break;
    case KEY_END:   to = f->length; break;
    default:        move = false; break;
    }
    if (move) {
        /* Without Shift, Left/Right on a selection go to its edge. */
        if (!shift && f->anchor != f->cursor && (e->key == KEY_LEFT || e->key == KEY_RIGHT))
            to = (e->key == KEY_LEFT) == (f->anchor < f->cursor) ? f->anchor : f->cursor;
        f->cursor = to;
        if (!shift)
            f->anchor = to;
    } else if (e->key == KEY_BACKSPACE || e->key == KEY_DELETE) {
        if (!field_delete_selection(f)) {
            size_t from = e->key == KEY_BACKSPACE ? field_prev(f, f->cursor) : f->cursor;
            size_t end = e->key == KEY_BACKSPACE ? f->cursor : field_next(f, f->cursor);
            if (end > from) {
                memmove(f->text + from, f->text + end, f->length - end + 1);
                f->length -= end - from;
                f->cursor = f->anchor = from;
            }
        }
    } else if (ctrl && (e->codepoint == 'a' || (e->codepoint == 0 && e->key == KEY_A))) {
        f->anchor = 0;
        f->cursor = f->length;
    } else if (e->codepoint >= 0x20 && e->codepoint != 0x7F && !ctrl &&
               !(e->modifiers & MOD_LEFT_ALT)) {
        /* A character (AltGr - the right Alt - is allowed: it types
         * characters like @ or { on many keyboards). */
        char bytes[8];
        size_t n = 0;
        if (e->accent != 0)
            n += gfx_utf8_encode(e->accent, bytes);
        n += gfx_utf8_encode(e->codepoint, bytes + n);
        size_t a = f->anchor < f->cursor ? f->anchor : f->cursor;
        size_t b = f->anchor < f->cursor ? f->cursor : f->anchor;
        if (f->length - (b - a) + n < sizeof f->text) {
            field_delete_selection(f);
            memmove(f->text + f->cursor + n, f->text + f->cursor, f->length - f->cursor + 1);
            memcpy(f->text + f->cursor, bytes, n);
            f->length += n;
            f->cursor += n;
            f->anchor = f->cursor;
        }
    }
    return f->cursor != old_cursor || f->anchor != old_anchor || f->length != old_length;
}

/* The field's look (and so where a click lands) is the shared one. */
void field_click(struct text_field *f, struct gfx_rect r, int32_t x, bool extend)
{
    f->cursor = look_field_offset(r, f->text, f->length, f->cursor, x);
    if (!extend)
        f->anchor = f->cursor;
}

void field_draw(struct gfx_surface *s, struct gfx_rect r, const struct text_field *f,
                bool focused)
{
    look_field(s, r, f->text, f->length, f->cursor, f->anchor, NULL, focused ? LOOK_FOCUS : 0);
}
