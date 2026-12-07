/*
 * widgets.c - the one-line text field of Notepad's dialogs and find bar,
 * and the document font at each zoom step.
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

/* ------------------------------------------------------------- the zoom -- */

/*
 * The document font comes in these sizes: the library's Mono 14 and 16,
 * and Notepad's own 12, 20 and 24 (font_mono_*.c, made by
 * tools/make_font.py from the same JetBrains Mono). Real sizes, not
 * scaled pictures: the letters stay sharp at every zoom step.
 */
extern const struct gfx_font notepad_font_mono_12, notepad_font_mono_20, notepad_font_mono_24;
const int32_t zoom_sizes[ZOOM_STEPS] = { 12, 14, 16, 20, 24 };

int32_t fonts_set_text_size(int32_t size)
{
    int best = 0;
    for (int i = 1; i < ZOOM_STEPS; i++) {
        int32_t d = zoom_sizes[i] - size, d_best = zoom_sizes[best] - size;
        if ((d < 0 ? -d : d) < (d_best < 0 ? -d_best : d_best))
            best = i;
    }
    size = zoom_sizes[best];
    if (size == 12)
        fonts.text = &notepad_font_mono_12;
    else if (size == 20)
        fonts.text = &notepad_font_mono_20;
    else if (size == 24)
        fonts.text = &notepad_font_mono_24;
    else
        fonts.text = gfx_font_get(GFX_FONT_MONO, size);
    /* One cell = the advance of a space (fonts measure in 1/16 pixels),
     * rounded up so neighbouring letters never touch. */
    fonts.cell = (gfx_font_glyph(fonts.text, ' ')->advance + 15) / 16;
    if (fonts.cell < 1)
        fonts.cell = 1;
    fonts.line = fonts.text->line_height + LINE_GAP;
    return size;
}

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

static size_t field_limit(const struct text_field *f)
{
    return f->limit > 0 && f->limit < sizeof f->text ? f->limit : sizeof f->text - 1;
}

void field_set(struct text_field *f, const char *text)
{
    size_t limit = field_limit(f);
    strlcpy(f->text, text, limit + 1 < sizeof f->text ? limit + 1 : sizeof f->text);
    f->length = strlen(f->text);
    f->cursor = f->length;
    f->anchor = 0;                      /* all selected: typing replaces it */
}

/* Put text at the cursor (replacing the selection), as much as fits,
 * cut at a character boundary; control characters become spaces. */
static void field_insert(struct text_field *f, const char *text, size_t n)
{
    size_t a = f->anchor < f->cursor ? f->anchor : f->cursor;
    size_t b = f->anchor < f->cursor ? f->cursor : f->anchor;
    size_t room = field_limit(f) - (f->length - (b - a));
    if (n > room) {
        n = room;
        while (n > 0 && ((uint8_t)text[n] & 0xC0) == 0x80)
            n--;
    }
    memmove(f->text + a + n, f->text + b, f->length - b + 1);
    for (size_t i = 0; i < n; i++)
        f->text[a + i] = (uint8_t)text[i] < 0x20 ? ' ' : text[i];
    f->length = f->length - (b - a) + n;
    f->cursor = f->anchor = a + n;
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
    /* The letter of a Ctrl shortcut in any layout (as main.c does). */
    uint32_t c = e->codepoint | 0x20;
    char letter = c >= 'a' && c <= 'z' ? (char)c
                : e->key >= KEY_A && e->key <= KEY_Z ? (char)('a' + (e->key - KEY_A)) : 0;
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
    } else if (ctrl && letter == 'a') {
        f->anchor = 0;
        f->cursor = f->length;
    } else if (ctrl && (letter == 'c' || letter == 'x')) {
        size_t a = f->anchor < f->cursor ? f->anchor : f->cursor;
        size_t b = f->anchor < f->cursor ? f->cursor : f->anchor;
        if (b > a && clipboard_put_text(f->text + a, b - a) == 0 &&
            letter == 'x')
            field_delete_selection(f);
    } else if (ctrl && letter == 'v') {
        size_t n;
        int err;
        char *clip = clipboard_get_text(&n, &err);
        if (clip != NULL) {
            /* One line only: stop at the first line break. */
            const char *nl = np_find_byte(clip, n, '\n');
            field_insert(f, clip, nl != NULL ? (size_t)(nl - clip) : n);
            free(clip);
        }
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
        if (f->length - (b - a) + n <= field_limit(f))
            field_insert(f, bytes, n);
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
                bool focused, const char *placeholder)
{
    look_field(s, r, f->text, f->length, f->cursor, f->anchor, placeholder,
               focused ? LOOK_FOCUS : 0);
}
