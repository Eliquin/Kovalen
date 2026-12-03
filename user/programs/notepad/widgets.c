/*
 * widgets.c - the small controls Notepad draws: buttons, a one-line text
 * field, scrollbars, and the shapes they are made of.
 *
 * They look like Windows 7's (the colours are the ones the desktop's own
 * controls use, see user/programs/desktop/ui.c - fill_round_gradient and
 * the button are adapted from there). Each control is a plain struct plus
 * functions to draw it into a rectangle and to feed it input; none of them
 * keeps hidden state or allocates memory, so a control can't fail.
 */
#include "notepad.h"

struct fonts fonts;

/* ------------------------------------------------------------ shapes -- */

/*
 * A rounded rectangle filled with a vertical gradient. Nothing in gfx
 * does both at once, so: the straight middle rows are plain gradient
 * rows; each row in the rounded top and bottom is a rounded rectangle
 * clipped to that one row (in its row's colour) - the corners stay
 * smooth.
 */
void fill_round_gradient(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                         uint32_t top, uint32_t bottom)
{
    if (gfx_rect_empty(r))
        return;
    if (radius * 2 > r.h)
        radius = r.h / 2;
    struct gfx_rect saved = s->clip;
    int32_t y0 = saved.y > r.y ? saved.y : r.y;
    int32_t y1 = saved.y + saved.h < r.y + r.h ? saved.y + saved.h : r.y + r.h;
    for (int32_t y = y0; y < y1; y++) {
        uint32_t t = r.h > 1 ? (uint32_t)((y - r.y) * 255 / (r.h - 1)) : 0;
        uint32_t color = gfx_mix(top, bottom, t);
        bool in_corner = y < r.y + radius || y >= r.y + r.h - radius;
        if (in_corner && radius > 0) {
            gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_make(r.x, y, r.w, 1)));
            gfx_fill_round_rect(s, r, radius, color);
            s->clip = saved;
        } else {
            gfx_fill_rect(s, gfx_rect_make(r.x, y, r.w, 1), color);
        }
    }
}

void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label, bool hover,
                 bool pressed, bool is_default)
{
    uint32_t border, top, bottom;
    if (pressed) {
        border = gfx_rgb(0x2C, 0x62, 0x8B);
        top = gfx_rgb(0xE5, 0xF4, 0xFC);
        bottom = gfx_rgb(0x98, 0xD1, 0xEF);
    } else if (hover) {
        border = gfx_rgb(0x3C, 0x7F, 0xB1);
        top = gfx_rgb(0xEA, 0xF6, 0xFD);
        bottom = gfx_rgb(0xBE, 0xE6, 0xFD);
    } else {
        border = is_default ? gfx_rgb(0x3C, 0x7F, 0xB1) : gfx_rgb(0x70, 0x70, 0x70);
        top = gfx_rgb(0xF4, 0xF4, 0xF4);
        bottom = gfx_rgb(0xD5, 0xD5, 0xD5);
    }
    fill_round_gradient(s, r, 3, top, bottom);
    gfx_draw_round_rect(s, r, 3, 1, border);
    /* The inner glow: blue on the default button (Enter presses it). */
    if (is_default && !pressed)
        gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 2, 1, gfx_rgba(0x48, 0xC4, 0xFF, 0x90));
    else
        gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 2, 1, gfx_rgba(255, 255, 255, 0xA0));
    gfx_draw_text_in(s, fonts.ui, r, label, GFX_ALIGN_CENTER, COLOR_TEXT);
}

/* The light-blue box of a hovered menu entry. */
void draw_hover(struct gfx_surface *s, struct gfx_rect r)
{
    fill_round_gradient(s, r, 3, gfx_rgb(0xFA, 0xFC, 0xFF), gfx_rgb(0xDC, 0xEB, 0xFC));
    gfx_draw_round_rect(s, r, 3, 1, gfx_rgb(0x7D, 0xA2, 0xCE));
}

/*
 * A small solid triangle centred in r, pointing up (0), down (1), left
 * (2) or right (3): rows of growing length, so the edges are crisp.
 */
void draw_arrow(struct gfx_surface *s, struct gfx_rect r, int direction, uint32_t color)
{
    const int32_t size = 4;                 /* rows from tip to base */
    int32_t cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    for (int32_t i = 0; i < size; i++) {
        int32_t half = i;
        switch (direction) {
        case 0: gfx_draw_hline(s, cx - half, cy - size / 2 + i, 2 * half + 1, color); break;
        case 1: gfx_draw_hline(s, cx - half, cy + size / 2 - i, 2 * half + 1, color); break;
        case 2: gfx_draw_vline(s, cx - size / 2 + i, cy - half, 2 * half + 1, color); break;
        default: gfx_draw_vline(s, cx + size / 2 - i, cy - half, 2 * half + 1, color); break;
        }
    }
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

/* How far the text is scrolled so the cursor shows (pixels). */
static int32_t field_scroll(const struct text_field *f, int32_t inner_width)
{
    int32_t cursor_x = gfx_text_width_n(fonts.ui, f->text, f->cursor);
    return cursor_x > inner_width - 2 ? cursor_x - (inner_width - 2) : 0;
}

void field_click(struct text_field *f, struct gfx_rect r, int32_t x, bool extend)
{
    int32_t inner = r.w - 10;
    int32_t want = x - (r.x + 5) + field_scroll(f, inner);
    /* The character edge nearest to the click. */
    size_t best = 0;
    int32_t best_distance = INT32_MAX;
    for (size_t at = 0;; at = field_next(f, at)) {
        int32_t d = gfx_text_width_n(fonts.ui, f->text, at) - want;
        if (d < 0)
            d = -d;
        if (d < best_distance) {
            best_distance = d;
            best = at;
        }
        if (at >= f->length)
            break;
    }
    f->cursor = best;
    if (!extend)
        f->anchor = best;
}

void field_draw(struct gfx_surface *s, struct gfx_rect r, const struct text_field *f,
                bool focused)
{
    gfx_fill_rect(s, r, COLOR_PAPER);
    gfx_draw_rect(s, r, 1, focused ? gfx_rgb(0x3D, 0x7B, 0xAD) : gfx_rgb(0xAB, 0xAD, 0xB3));
    struct gfx_rect inner = gfx_rect_make(r.x + 5, r.y + 1, r.w - 10, r.h - 2);
    const struct gfx_font *font = fonts.ui;
    int32_t y = r.y + (r.h - font->line_height) / 2;
    int32_t scroll = field_scroll(f, inner.w);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, inner));
    size_t a = f->anchor < f->cursor ? f->anchor : f->cursor;
    size_t b = f->anchor < f->cursor ? f->cursor : f->anchor;
    if (a != b) {
        int32_t x0 = gfx_text_width_n(font, f->text, a), x1 = gfx_text_width_n(font, f->text, b);
        gfx_fill_rect(s, gfx_rect_make(inner.x - scroll + x0, y, x1 - x0, font->line_height),
                      focused ? COLOR_SELECTION : COLOR_SELECTION_DIM);
    }
    /* Three runs: before, inside and after the selection. */
    int32_t x = inner.x - scroll;
    x = gfx_draw_text_n(s, font, x, y, f->text, a, COLOR_TEXT);
    x = gfx_draw_text_n(s, font, x, y, f->text + a, b - a, focused ? COLOR_PAPER : COLOR_TEXT);
    gfx_draw_text_n(s, font, x, y, f->text + b, f->length - b, COLOR_TEXT);
    if (focused)
        gfx_draw_vline(s, inner.x - scroll + gfx_text_width_n(font, f->text, f->cursor), y + 1,
                       font->line_height - 2, COLOR_TEXT);
    s->clip = saved;
}

/* --------------------------------------------------------- scrollbars -- */

/*
 * A scrollbar is: [arrow] [ track ... thumb ... track ] [arrow]. The
 * thumb's LENGTH shows how much of the content is visible, its PLACE where
 * the view is. All the arithmetic is in 64 bits: `total` can be millions
 * of pixels (a long line) or lines.
 */

/* The track: between the two arrow buttons (start, length). */
static void track(const struct scrollbar *sb, int32_t *start, int32_t *length)
{
    int32_t along = sb->vertical ? sb->rect.h : sb->rect.w;
    int32_t button = SCROLLBAR_SIZE;
    if (2 * button > along)
        button = along / 2;
    *start = (sb->vertical ? sb->rect.y : sb->rect.x) + button;
    *length = along - 2 * button;
}

struct gfx_rect scrollbar_thumb(const struct scrollbar *sb)
{
    int32_t start, length;
    track(sb, &start, &length);
    if (sb->total <= sb->visible || length < 8)
        return gfx_rect_make(0, 0, 0, 0);   /* nothing to scroll: no thumb */
    int64_t thumb = (int64_t)length * sb->visible / sb->total;
    if (thumb < 18)
        thumb = 18;                         /* always big enough to grab */
    if (thumb > length)
        thumb = length;
    int64_t range = sb->total - sb->visible;
    int64_t position = sb->position < 0 ? 0 : sb->position > range ? range : sb->position;
    int32_t at = start + (int32_t)((length - thumb) * position / range);
    if (sb->vertical)
        return gfx_rect_make(sb->rect.x + 2, at, sb->rect.w - 4, (int32_t)thumb);
    return gfx_rect_make(at, sb->rect.y + 2, (int32_t)thumb, sb->rect.h - 4);
}

enum scroll_part scrollbar_hit(const struct scrollbar *sb, int32_t x, int32_t y)
{
    if (gfx_rect_empty(sb->rect) || !gfx_rect_contains(sb->rect, x, y))
        return SCROLL_NONE;
    int32_t start, length;
    track(sb, &start, &length);
    int32_t at = sb->vertical ? y : x;
    if (at < start)
        return SCROLL_BACK;
    if (at >= start + length)
        return SCROLL_FORWARD;
    struct gfx_rect thumb = scrollbar_thumb(sb);
    if (gfx_rect_empty(thumb))
        return SCROLL_NONE;
    int32_t t0 = sb->vertical ? thumb.y : thumb.x;
    int32_t t1 = t0 + (sb->vertical ? thumb.h : thumb.w);
    return at < t0 ? SCROLL_PAGE_BACK : at >= t1 ? SCROLL_PAGE_FORWARD : SCROLL_THUMB;
}

int64_t scrollbar_position_at(const struct scrollbar *sb, int32_t at)
{
    int32_t start, length;
    track(sb, &start, &length);
    struct gfx_rect thumb = scrollbar_thumb(sb);
    int32_t thumb_length = sb->vertical ? thumb.h : thumb.w;
    int64_t range = sb->total - sb->visible;
    if (range <= 0 || length <= thumb_length)
        return 0;
    int64_t p = (int64_t)(at - start) * range / (length - thumb_length);
    return p < 0 ? 0 : p > range ? range : p;
}

void scrollbar_draw(struct gfx_surface *s, const struct scrollbar *sb)
{
    struct gfx_rect r = sb->rect;
    if (gfx_rect_empty(r) || gfx_rect_empty(gfx_rect_intersect(r, s->clip)))
        return;
    /* The track: light, with a soft gradient across it. */
    gfx_fill_gradient(s, r, gfx_rgb(0xE6, 0xE6, 0xE6), gfx_rgb(0xF4, 0xF4, 0xF4),
                      sb->vertical ? GFX_HORIZONTAL : GFX_VERTICAL);
    if (sb->vertical)
        gfx_draw_vline(s, r.x, r.y, r.h, gfx_rgb(0xDC, 0xDC, 0xDC));
    else
        gfx_draw_hline(s, r.x, r.y, r.w, gfx_rgb(0xDC, 0xDC, 0xDC));

    bool enabled = sb->total > sb->visible;
    uint32_t arrow = enabled ? gfx_rgb(0x60, 0x60, 0x60) : gfx_rgb(0xB8, 0xB8, 0xB8);
    int32_t start, length;
    track(sb, &start, &length);
    struct gfx_rect back, forward;
    if (sb->vertical) {
        back = gfx_rect_make(r.x + 1, r.y, r.w - 1, start - r.y);
        forward = gfx_rect_make(r.x + 1, start + length, r.w - 1, r.y + r.h - start - length);
    } else {
        back = gfx_rect_make(r.x, r.y + 1, start - r.x, r.h - 1);
        forward = gfx_rect_make(start + length, r.y + 1, r.x + r.w - start - length, r.h - 1);
    }
    /* An arrow button lights up like a button when hovered or held. */
    for (int i = 0; i < 2; i++) {
        struct gfx_rect b = i == 0 ? back : forward;
        enum scroll_part part = i == 0 ? SCROLL_BACK : SCROLL_FORWARD;
        if (enabled && sb->hot == part) {
            struct gfx_rect face = gfx_rect_inset(b, -1);
            fill_round_gradient(s, face, 2,
                                sb->pressed ? gfx_rgb(0xC4, 0xE5, 0xF6) : gfx_rgb(0xE3, 0xF4, 0xFC),
                                sb->pressed ? gfx_rgb(0x98, 0xD1, 0xEF) : gfx_rgb(0xB1, 0xDB, 0xF4));
            gfx_draw_round_rect(s, face, 2, 1, gfx_rgb(0x3C, 0x7F, 0xB1));
        }
        int direction = sb->vertical ? (i == 0 ? 0 : 1) : (i == 0 ? 2 : 3);
        draw_arrow(s, b, direction, arrow);
    }

    struct gfx_rect thumb = scrollbar_thumb(sb);
    if (gfx_rect_empty(thumb))
        return;
    bool hot = sb->hot == SCROLL_THUMB;
    uint32_t a = hot ? gfx_rgb(0xE3, 0xF4, 0xFC) : gfx_rgb(0xF5, 0xF5, 0xF5);
    uint32_t b = hot ? gfx_rgb(0xA9, 0xDB, 0xF6) : gfx_rgb(0xD5, 0xD5, 0xD5);
    uint32_t border = hot ? gfx_rgb(0x3C, 0x7F, 0xB1) : gfx_rgb(0x97, 0x97, 0x97);
    if (sb->vertical) {
        gfx_fill_gradient(s, gfx_rect_inset(thumb, -1), a, b, GFX_HORIZONTAL);
    } else {
        fill_round_gradient(s, gfx_rect_inset(thumb, -1), 2, a, b);
    }
    gfx_draw_round_rect(s, thumb, 2, 1, border);
    gfx_draw_round_rect(s, gfx_rect_inset(thumb, -1), 1, 1, gfx_rgba(255, 255, 255, 0x90));
    /* The grip: three short lines in the middle, if there is room. */
    int32_t along = sb->vertical ? thumb.h : thumb.w;
    if (along >= 20) {
        uint32_t grip = hot ? gfx_rgb(0x3C, 0x7F, 0xB1) : gfx_rgb(0x80, 0x80, 0x80);
        for (int i = -1; i <= 1; i++) {
            if (sb->vertical)
                gfx_draw_hline(s, thumb.x + 4, thumb.y + thumb.h / 2 + 2 * i, thumb.w - 8, grip);
            else
                gfx_draw_vline(s, thumb.x + thumb.w / 2 + 2 * i, thumb.y + 4, thumb.h - 8, grip);
        }
    }
}
