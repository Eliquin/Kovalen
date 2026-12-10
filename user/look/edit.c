/*
 * edit.c - the editing behind a one-line text field (see edit.h).
 *
 * Notepad's field editing, on a buffer the caller owns. Offsets are bytes and always on a character's first byte: the
 * caret moves by whole UTF-8 characters, and text that would not fit is
 * cut before a character, never in the middle of one.
 */
#include "look/edit.h"
#include "clipboard.h"

static size_t edit_limit(const struct look_edit *e)
{
    return e->limit > 0 && e->limit < e->size ? e->limit : e->size - 1;
}

static size_t edit_prev(const struct look_edit *e, size_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && ((uint8_t)e->text[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static size_t edit_next(const struct look_edit *e, size_t at)
{
    if (at >= e->length)
        return e->length;
    at++;
    while (at < e->length && ((uint8_t)e->text[at] & 0xC0) == 0x80)
        at++;
    return at;
}

/* At most n bytes of text, cut back to a character's first byte. */
static size_t whole_characters(const char *text, size_t length, size_t n)
{
    if (n >= length)
        return length;
    while (n > 0 && ((uint8_t)text[n] & 0xC0) == 0x80)
        n--;
    return n;
}

void look_edit_init(struct look_edit *e, char *buffer, size_t size, size_t limit,
                    const char *text)
{
    e->text = buffer;
    e->size = size;
    e->limit = limit;
    e->flags = 0;
    e->length = 0;
    look_edit_set(e, text);
}

void look_edit_set(struct look_edit *e, const char *text)
{
    size_t old_length = e->length;
    size_t n = whole_characters(text, strlen(text), edit_limit(e));
    memmove(e->text, text, n);
    e->text[n] = '\0';
    if (old_length > n)
        memset(e->text + n + 1, 0, old_length - n);
    e->length = e->cursor = e->anchor = n;
}

void look_edit_select(struct look_edit *e, size_t from, size_t to)
{
    e->anchor = from <= e->length ? from : e->length;
    e->cursor = to <= e->length ? to : e->length;
}

/* Put text at the caret (replacing the selection), as much as fits, cut
 * at a character boundary; control characters become spaces. */
static void edit_insert(struct look_edit *e, const char *text, size_t n)
{
    size_t a = e->anchor < e->cursor ? e->anchor : e->cursor;
    size_t b = e->anchor < e->cursor ? e->cursor : e->anchor;
    size_t room = edit_limit(e) - (e->length - (b - a));
    n = whole_characters(text, n, room);
    memmove(e->text + a + n, e->text + b, e->length - b + 1);
    for (size_t i = 0; i < n; i++)
        e->text[a + i] = (uint8_t)text[i] < 0x20 ? ' ' : text[i];
    e->length = e->length - (b - a) + n;
    e->cursor = e->anchor = a + n;
}

/* Remove the selection; true if there was one. */
static bool edit_delete_selection(struct look_edit *e)
{
    size_t a = e->anchor < e->cursor ? e->anchor : e->cursor;
    size_t b = e->anchor < e->cursor ? e->cursor : e->anchor;
    if (a == b)
        return false;
    memmove(e->text + a, e->text + b, e->length - b + 1);
    e->length -= b - a;
    e->cursor = e->anchor = a;
    return true;
}

bool look_edit_key(struct look_edit *e, const struct input_event *ev)
{
    if (ev->type != INPUT_EVENT_KEY || ev->action == KEY_ACTION_RELEASE)
        return false;
    size_t old_cursor = e->cursor, old_anchor = e->anchor, old_length = e->length;
    bool shift = ev->modifiers & MOD_SHIFT;
    bool ctrl = ev->modifiers & MOD_CTRL;
    /* The letter of a Ctrl shortcut in any layout (as Notepad finds it). */
    uint32_t c = ev->codepoint | 0x20;
    char letter = c >= 'a' && c <= 'z' ? (char)c
                : ev->key >= KEY_A && ev->key <= KEY_Z ? (char)('a' + (ev->key - KEY_A)) : 0;
    size_t to = e->cursor;
    bool move = true;
    switch (ev->key) {
    case KEY_LEFT:  to = edit_prev(e, e->cursor); break;
    case KEY_RIGHT: to = edit_next(e, e->cursor); break;
    case KEY_HOME:  to = 0; break;
    case KEY_END:   to = e->length; break;
    default:        move = false; break;
    }
    if (move) {
        /* Without Shift, Left/Right on a selection go to its edge. */
        if (!shift && e->anchor != e->cursor && (ev->key == KEY_LEFT || ev->key == KEY_RIGHT))
            to = (ev->key == KEY_LEFT) == (e->anchor < e->cursor) ? e->anchor : e->cursor;
        e->cursor = to;
        if (!shift)
            e->anchor = to;
    } else if (ev->key == KEY_BACKSPACE || ev->key == KEY_DELETE) {
        if (!edit_delete_selection(e)) {
            size_t from = ev->key == KEY_BACKSPACE ? edit_prev(e, e->cursor) : e->cursor;
            size_t end = ev->key == KEY_BACKSPACE ? e->cursor : edit_next(e, e->cursor);
            if (end > from) {
                memmove(e->text + from, e->text + end, e->length - end + 1);
                e->length -= end - from;
                e->cursor = e->anchor = from;
            }
        }
    } else if (ctrl && letter == 'a') {
        e->anchor = 0;
        e->cursor = e->length;
    } else if (ctrl && (letter == 'c' || letter == 'x')) {
        /* A password is never copied out (nor cut, which would lose it). */
        size_t a = e->anchor < e->cursor ? e->anchor : e->cursor;
        size_t b = e->anchor < e->cursor ? e->cursor : e->anchor;
        if (b > a && !(e->flags & LOOK_EDIT_SECRET) &&
            clipboard_put_text(e->text + a, b - a) == 0 && letter == 'x')
            edit_delete_selection(e);
    } else if (ctrl && letter == 'v') {
        size_t n;
        int err;
        char *clip = clipboard_get_text(&n, &err);
        if (clip != NULL) {
            /* One line only: stop at the first line break. */
            const char *nl = memchr(clip, '\n', n);
            n = nl != NULL ? (size_t)(nl - clip) : n;
            if (e->flags & LOOK_EDIT_ASCII) {
                /* Leave out what isn't ASCII: all of a UTF-8 character's
                 * bytes are 0x80 or more, so whole characters go. */
                size_t kept = 0;
                for (size_t i = 0; i < n; i++)
                    if ((uint8_t)clip[i] < 0x80)
                        clip[kept++] = clip[i];
                n = kept;
            }
            edit_insert(e, clip, n);
            free(clip);
        }
    } else if (ev->codepoint >= 0x20 && ev->codepoint != 0x7F && !ctrl &&
               !(ev->modifiers & MOD_LEFT_ALT)) {
        /* A character (AltGr - the right Alt - is allowed: it types
         * characters like @ or { on many keyboards). An ASCII field
         * takes only ASCII (an accent that is, like ^, comes with it). */
        bool ascii = e->flags & LOOK_EDIT_ASCII;
        char bytes[8];
        size_t n = 0;
        if (!ascii || ev->codepoint < 0x7F) {
            if (ev->accent != 0 && (!ascii || ev->accent < 0x7F))
                n += gfx_utf8_encode(ev->accent, bytes);
            n += gfx_utf8_encode(ev->codepoint, bytes + n);
        }
        size_t a = e->anchor < e->cursor ? e->anchor : e->cursor;
        size_t b = e->anchor < e->cursor ? e->cursor : e->anchor;
        if (n > 0 && e->length - (b - a) + n <= edit_limit(e))
            edit_insert(e, bytes, n);
    }
    /* What the text gave up is zeroed (no password left behind). */
    if (e->length < old_length)
        memset(e->text + e->length + 1, 0, old_length - e->length);
    return e->cursor != old_cursor || e->anchor != old_anchor || e->length != old_length;
}

void look_edit_click(struct look_edit *e, struct gfx_rect r, int32_t x, bool extend)
{
    unsigned look = (e->flags & LOOK_EDIT_SECRET) ? LOOK_SECRET : 0;
    e->cursor = look_field_offset_flags(r, e->text, e->length, e->cursor, x, look);
    if (!extend)
        e->anchor = e->cursor;
}

void look_edit_draw(struct gfx_surface *s, struct gfx_rect r, const struct look_edit *e,
                    const char *placeholder, unsigned flags)
{
    if (e->flags & LOOK_EDIT_SECRET)
        flags |= LOOK_SECRET;
    look_field(s, r, e->text, e->length, e->cursor, e->anchor, placeholder, flags);
}
