/*
 * field.c - a one-line text field for the Calendar app: the search box
 * and the editor's fields. The look is look_field() (look.h); this file
 * keeps the text and edits it. The cursor is a byte offset that always
 * sits between two UTF-8 characters, never inside one.
 */
#include "calapp.h"

void field_set(struct field *f, const char *text, size_t max)
{
    if (max > FIELD_MAX || max == 0)
        max = FIELD_MAX;
    f->max = max;
    size_t n = strlen(text);
    if (n >= max) {
        n = max - 1;
        while (n > 0 && ((uint8_t)text[n] & 0xC0) == 0x80)
            n--;                        /* text[n] continues a character   */
    }
    memcpy(f->text, text, n);
    f->text[n] = '\0';
    f->length = n;
    f->cursor = n;
}

static size_t previous_char(const struct field *f, size_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && ((uint8_t)f->text[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static size_t next_char(const struct field *f, size_t at)
{
    if (at >= f->length)
        return f->length;
    at++;
    while (at < f->length && ((uint8_t)f->text[at] & 0xC0) == 0x80)
        at++;
    return at;
}

static void erase(struct field *f, size_t from, size_t to)
{
    memmove(f->text + from, f->text + to, f->length - to + 1);
    f->length -= to - from;
    f->cursor = from;
}

/* Insert bytes at the cursor, if they fit. */
static bool insert(struct field *f, const char *bytes, size_t n)
{
    if (f->length + n + 1 > f->max)
        return false;
    memmove(f->text + f->cursor + n, f->text + f->cursor, f->length - f->cursor + 1);
    memcpy(f->text + f->cursor, bytes, n);
    f->length += n;
    f->cursor += n;
    return true;
}

static bool paste(struct field *f)
{
    size_t length;
    char *text = clipboard_get_text(&length, NULL);
    if (text == NULL)
        return false;
    /* The first line only, without control characters; whole characters
     * only (it stops before one that doesn't fit). */
    bool changed = false;
    const char *p = text, *end = text + length;
    while (p < end && *p != '\n' && *p != '\r') {
        const char *start = p;
        uint32_t c = gfx_utf8_next(&p, end);
        if (p == start)
            break;                      /* (can't happen: it always moves) */
        if (c < 0x20 || c == 0x7F)
            continue;
        if (!insert(f, start, (size_t)(p - start)))
            break;
        changed = true;
    }
    free(text);
    return changed;
}

bool field_key(struct field *f, const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return false;
    size_t old_cursor = f->cursor, old_length = f->length;
    bool ctrl = (e->modifiers & (MOD_LEFT_CTRL | MOD_RIGHT_CTRL)) != 0;
    if (ctrl) {
        if (e->key == KEY_V)
            return paste(f);
        if (e->key == KEY_C)
            clipboard_put_text(f->text, f->length);
        return false;
    }
    switch (e->key) {
    case KEY_BACKSPACE:
        if (f->cursor > 0)
            erase(f, previous_char(f, f->cursor), f->cursor);
        break;
    case KEY_DELETE:
        if (f->cursor < f->length)
            erase(f, f->cursor, next_char(f, f->cursor));
        break;
    case KEY_LEFT:  f->cursor = previous_char(f, f->cursor); break;
    case KEY_RIGHT: f->cursor = next_char(f, f->cursor); break;
    case KEY_HOME:  f->cursor = 0; break;
    case KEY_END:   f->cursor = f->length; break;
    default:
        if (e->codepoint >= 0x20 && e->codepoint != 0x7F && !(e->modifiers & MOD_LEFT_ALT)) {
            char bytes[8];
            size_t n = 0;
            if (e->accent != 0)
                n += gfx_utf8_encode(e->accent, bytes);
            n += gfx_utf8_encode(e->codepoint, bytes + n);
            insert(f, bytes, n);
        }
        break;
    }
    return f->cursor != old_cursor || f->length != old_length;
}

void field_draw(struct gfx_surface *s, struct gfx_rect r, const struct field *f,
                const char *placeholder, unsigned flags)
{
    look_field(s, r, f->text, f->length, f->cursor, f->cursor, placeholder, flags);
}

void field_click(struct field *f, struct gfx_rect r, int32_t x)
{
    f->cursor = look_field_offset(r, f->text, f->length, f->cursor, x);
}
