/*
 * look.c - the Pantheon look: shapes and controls every app can draw.
 * See look.h for what it is and how it is meant to be used.
 *
 * Everything is drawn from shapes (rounded rectangles, circles, smooth
 * lines) with the palette in look.h - no picture files - so nothing can
 * fail to load and everything is sharp at any size. The designs follow
 * the desktop's own flat pieces (desktop/ui.c draw_flyout and
 * draw_flat_hover, the panel's power pop-over) and the Settings app's
 * controls, which came first: a switch here is the same switch there.
 *
 * Coordinates with .5 are pixel centres: a 1-pixel smooth line drawn
 * through them stays one crisp pixel instead of a two-pixel blur.
 */
#include "look/look.h"

/* --------------------------------------------------------------- fonts -- */

const struct gfx_font *look_font(enum look_font which)
{
    switch (which) {
    case LOOK_FONT_SMALL:  return gfx_font_get(GFX_FONT_SANS, 11);
    case LOOK_FONT_BOLD:   return gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    case LOOK_FONT_MEDIUM: return gfx_font_get(GFX_FONT_SANS_BOLD, 16);
    case LOOK_FONT_TITLE:  return gfx_font_get(GFX_FONT_SANS_BOLD, 20);
    case LOOK_FONT_NORMAL:
    default:               return gfx_font_get(GFX_FONT_SANS, 13);
    }
}

/* -------------------------------------------------------------- shapes -- */

void look_card(struct gfx_surface *s, struct gfx_rect r)
{
    gfx_fill_round_rect(s, r, LOOK_CARD_RADIUS, LOOK_CARD);
    gfx_draw_round_rect(s, r, LOOK_CARD_RADIUS, 1, LOOK_CARD_BORDER);
}

void look_separator(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    gfx_draw_hline(s, x, y, w, LOOK_SEPARATOR);
}

void look_separator_v(struct gfx_surface *s, int32_t x, int32_t y, int32_t h)
{
    gfx_draw_vline(s, x, y, h, LOOK_SEPARATOR);
}

void look_hover(struct gfx_surface *s, struct gfx_rect r, int32_t radius, unsigned flags)
{
    if (flags & LOOK_OFF)
        return;
    if (flags & (LOOK_DOWN | LOOK_ON))
        gfx_fill_round_rect(s, r, radius, gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
    else if (flags & LOOK_HOT)
        gfx_fill_round_rect(s, r, radius, gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
}

void look_focus_ring(struct gfx_surface *s, struct gfx_rect r, int32_t radius)
{
    gfx_draw_round_rect(s, gfx_rect_inset(r, 3), radius + 3, 2, gfx_rgba(0x2D, 0x7D, 0xD2, 0xD0));
}

void look_flyout(struct gfx_surface *s, struct gfx_rect r, int32_t radius)
{
    struct gfx_rect shadow = r;
    shadow.y += 3;
    gfx_draw_shadow(s, shadow, radius, 12, gfx_rgba(0, 0, 0, 0x80));
    gfx_fill_round_rect(s, r, radius, LOOK_FLYOUT);
    gfx_draw_round_rect(s, r, radius, 1, gfx_rgba(0x50, 0x50, 0x50, 0x90));
}

struct gfx_rect look_flyout_extent(struct gfx_rect r)
{
    return gfx_rect_make(r.x - 14, r.y - 12, r.w + 28, r.h + 30);
}

void look_check(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    gfx_draw_line_smooth(s, cx - 4.5f, cy + 0.2f, cx - 1.5f, cy + 3.4f, 1.6f, color);
    gfx_draw_line_smooth(s, cx - 1.5f, cy + 3.4f, cx + 4.5f, cy - 3.6f, 1.6f, color);
}

void look_chevron(struct gfx_surface *s, float cx, float cy, int direction, uint32_t color)
{
    const float a = 4.0f, b = 2.0f, w = 1.4f;
    switch (direction) {
    case 0:     /* up */
        gfx_draw_line_smooth(s, cx - a, cy + b, cx, cy - b, w, color);
        gfx_draw_line_smooth(s, cx, cy - b, cx + a, cy + b, w, color);
        break;
    case 1:     /* down */
        gfx_draw_line_smooth(s, cx - a, cy - b, cx, cy + b, w, color);
        gfx_draw_line_smooth(s, cx, cy + b, cx + a, cy - b, w, color);
        break;
    case 2:     /* left */
        gfx_draw_line_smooth(s, cx + b, cy - a, cx - b, cy, w, color);
        gfx_draw_line_smooth(s, cx - b, cy, cx + b, cy + a, w, color);
        break;
    default:    /* right */
        gfx_draw_line_smooth(s, cx - b, cy - a, cx + b, cy, w, color);
        gfx_draw_line_smooth(s, cx + b, cy, cx - b, cy + a, w, color);
        break;
    }
}

/* ------------------------------------------------------------- buttons -- */

uint32_t look_button(struct gfx_surface *s, struct gfx_rect r, const char *label,
                     enum look_button_style style, unsigned flags)
{
    bool enabled = !(flags & LOOK_OFF);
    bool pressed = enabled && (flags & LOOK_DOWN);
    bool hover = enabled && (flags & LOOK_HOT);
    uint32_t fill = 0, text = enabled ? LOOK_TEXT : LOOK_DISABLED;
    switch (style) {
    case LOOK_BUTTON_PRIMARY:
        fill = !enabled ? gfx_rgba(0x2D, 0x7D, 0xD2, 0x60)
             : pressed  ? LOOK_ACCENT_PRESSED
             : hover    ? LOOK_ACCENT_HOVER : LOOK_ACCENT;
        if (!enabled)
            text = gfx_rgba(0xFF, 0xFF, 0xFF, 0x90);
        break;
    case LOOK_BUTTON_DANGER:
        fill = !enabled ? gfx_rgba(0xC8, 0x3C, 0x3C, 0x50)
             : pressed  ? gfx_rgb(0xA8, 0x30, 0x30)
             : hover    ? gfx_rgb(0xD8, 0x48, 0x48) : gfx_rgb(0xC8, 0x3C, 0x3C);
        break;
    case LOOK_BUTTON_FLAT:
        fill = pressed ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x30)
             : hover   ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x20) : 0;
        break;
    case LOOK_BUTTON_NORMAL:
    default:
        fill = pressed ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x30)
             : hover   ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x26) : gfx_rgba(0xFF, 0xFF, 0xFF, 0x14);
        break;
    }
    if (fill != 0)
        gfx_fill_round_rect(s, r, LOOK_RADIUS, fill);
    if (style == LOOK_BUTTON_NORMAL)
        gfx_draw_round_rect(s, r, LOOK_RADIUS, 1, LOOK_SEPARATOR);
    if (label != NULL)
        gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), r, label, GFX_ALIGN_CENTER, text);
    if (flags & LOOK_FOCUS)
        look_focus_ring(s, r, LOOK_RADIUS);
    return text;
}

int32_t look_button_width(const char *label)
{
    return gfx_text_width(look_font(LOOK_FONT_NORMAL), label) + 32;
}

/* ---------------------------------------------------------- text field -- */

#define FIELD_PAD 10                /* text inset from the field's edges    */
#define SECRET_DOT 10               /* LOOK_SECRET: one dot per 10 pixels   */

/* Where byte offset `at` of the text is drawn, in pixels from its start:
 * the text's width, or for a secret field 10 pixels a character. */
static int32_t field_x(const struct gfx_font *f, const char *text, size_t at, unsigned flags)
{
    if (!(flags & LOOK_SECRET))
        return gfx_text_width_n(f, text, at);
    int32_t characters = 0;
    for (size_t i = 0; i < at; i++)
        if (((uint8_t)text[i] & 0xC0) != 0x80)
            characters++;
    return characters * SECRET_DOT;
}

/* How far the text is scrolled (pixels) so the caret shows. */
static int32_t field_scroll(const struct gfx_font *f, const char *text, size_t cursor,
                            int32_t inner_w, unsigned flags)
{
    int32_t x = field_x(f, text, cursor, flags);
    return x > inner_w - 2 ? x - (inner_w - 2) : 0;
}

void look_field(struct gfx_surface *s, struct gfx_rect r, const char *text, size_t length,
                size_t cursor, size_t anchor, const char *placeholder, unsigned flags)
{
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    bool focused = (flags & LOOK_FOCUS) && !(flags & LOOK_OFF);
    gfx_fill_round_rect(s, r, LOOK_RADIUS, LOOK_FIELD);
    if (focused)
        gfx_draw_round_rect(s, r, LOOK_RADIUS, 2, LOOK_ACCENT);
    else
        gfx_draw_round_rect(s, r, LOOK_RADIUS, 1, (flags & LOOK_HOT) && !(flags & LOOK_OFF)
                                                      ? gfx_rgba(0xA0, 0xA0, 0xA0, 0x80)
                                                      : LOOK_FIELD_BORDER);
    struct gfx_rect inner = gfx_rect_make(r.x + FIELD_PAD, r.y + 2, r.w - 2 * FIELD_PAD, r.h - 4);
    int32_t y = r.y + (r.h - f->line_height) / 2;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_inset(inner, 1)));
    if (length == 0) {
        if (placeholder != NULL)
            gfx_draw_text(s, f, inner.x, y, placeholder, LOOK_TEXT_3);
    } else {
        if (cursor > length)
            cursor = length;
        if (anchor > length)
            anchor = length;
        size_t a = anchor < cursor ? anchor : cursor;
        size_t b = anchor < cursor ? cursor : anchor;
        int32_t x = inner.x - field_scroll(f, text, cursor, inner.w, flags);
        if (a != b) {
            int32_t x0 = field_x(f, text, a, flags), x1 = field_x(f, text, b, flags);
            gfx_fill_round_rect(s, gfx_rect_make(x + x0, y, x1 - x0, f->line_height), 2,
                                focused ? LOOK_SELECTION : LOOK_SELECTION_DIM);
        }
        uint32_t color = (flags & LOOK_OFF) ? LOOK_DISABLED : LOOK_TEXT;
        if (flags & LOOK_SECRET) {
            /* One dot per character; never the password itself. */
            float cy = (float)r.y + (float)r.h / 2.0f;
            int32_t n = field_x(f, text, length, flags) / SECRET_DOT;
            for (int32_t i = 0; i < n; i++)
                gfx_fill_circle(s, (float)(x + i * SECRET_DOT) + 4.0f, cy, 3.2f, color);
        } else {
            gfx_draw_text_n(s, f, x, y, text, length, color);
        }
    }
    if (focused) {
        int32_t cx = inner.x - (length ? field_scroll(f, text, cursor, inner.w, flags) : 0) +
                     (length ? field_x(f, text, cursor, flags) : 0);
        gfx_fill_rect(s, gfx_rect_make(cx, y + 1, 1, f->line_height - 2), LOOK_TEXT);
    }
    s->clip = saved;
}

/* The character edge of the text nearest to pixel `want` (from the
 * text's start; UTF-8: skip continuation bytes, so the answer is always
 * on a character boundary). */
static size_t nearest_edge(const struct gfx_font *f, const char *text, size_t length,
                           int32_t want, unsigned flags)
{
    size_t best = 0;
    int32_t best_distance = INT32_MAX;
    for (size_t at = 0;;) {
        int32_t d = field_x(f, text, at, flags) - want;
        if (d < 0)
            d = -d;
        if (d < best_distance) {
            best_distance = d;
            best = at;
        }
        if (at >= length)
            break;
        at++;
        while (at < length && ((uint8_t)text[at] & 0xC0) == 0x80)
            at++;
    }
    return best;
}

size_t look_field_offset_flags(struct gfx_rect r, const char *text, size_t length,
                               size_t cursor, int32_t x, unsigned flags)
{
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    int32_t inner_w = r.w - 2 * FIELD_PAD;
    if (cursor > length)
        cursor = length;
    int32_t want = x - (r.x + FIELD_PAD) + field_scroll(f, text, cursor, inner_w, flags);
    return nearest_edge(f, text, length, want, flags);
}

size_t look_field_offset(struct gfx_rect r, const char *text, size_t length, size_t cursor,
                         int32_t x)
{
    return look_field_offset_flags(r, text, length, cursor, x, 0);
}

size_t look_text_offset(const struct gfx_font *f, const char *text, size_t length, int32_t x)
{
    return nearest_edge(f, text, length, x, 0);
}

/* ---------------------------------------------- switch, slider, tabs -- */

struct gfx_rect look_switch(struct gfx_surface *s, int32_t right, int32_t cy, bool on,
                            unsigned flags)
{
    struct gfx_rect r = gfx_rect_make(right - 40, cy - 11, 40, 22);
    bool enabled = !(flags & LOOK_OFF);
    uint32_t track = on ? LOOK_ACCENT : gfx_rgba(0x78, 0x78, 0x78, 0x80);
    if (!enabled)
        track = gfx_with_alpha(track, 0x60);
    else if ((flags & LOOK_HOT) && on)
        track = LOOK_ACCENT_HOVER;
    gfx_fill_round_rect(s, r, 11, track);
    float knob_x = on ? (float)(r.x + r.w - 11) : (float)(r.x + 11);
    gfx_fill_circle(s, knob_x, (float)cy, 9.0f,
                    enabled ? gfx_rgb(0xFF, 0xFF, 0xFF) : gfx_rgb(0xA0, 0xA0, 0xA0));
    if (flags & LOOK_FOCUS)
        look_focus_ring(s, r, 11);
    return r;
}

#define KNOB_R 9                    /* the slider's knob radius            */

/* The slider's track: inset by the knob's radius, so the knob never sticks
 * out of r at either end. */
static struct gfx_rect slider_track(struct gfx_rect r)
{
    return gfx_rect_make(r.x + KNOB_R, r.y + r.h / 2 - 3, r.w - 2 * KNOB_R, 6);
}

void look_slider(struct gfx_surface *s, struct gfx_rect r, uint32_t permille, unsigned flags)
{
    if (permille > 1000)
        permille = 1000;
    bool enabled = !(flags & LOOK_OFF);
    struct gfx_rect t = slider_track(r);
    if (t.w <= 0)
        return;
    int32_t fill = (int32_t)((int64_t)t.w * permille / 1000);
    gfx_fill_round_rect(s, t, 3, gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
    if (fill > 0)
        gfx_fill_round_rect(s, gfx_rect_make(t.x, t.y, fill > 6 ? fill : 6, t.h), 3,
                            enabled ? LOOK_ACCENT : gfx_rgba(0x80, 0x80, 0x80, 0x80));
    float kx = (float)(t.x + fill), ky = (float)t.y + 3.0f;
    bool hot = enabled && (flags & (LOOK_HOT | LOOK_DOWN));
    float radius = hot ? (float)KNOB_R : (float)KNOB_R - 1.0f;
    gfx_fill_circle(s, kx, ky + 1.0f, radius + 0.5f, gfx_rgba(0, 0, 0, 0x50));
    gfx_fill_circle(s, kx, ky, radius, enabled ? gfx_rgb(0xF4, 0xF4, 0xF4)
                                               : gfx_rgb(0x90, 0x90, 0x90));
    if (flags & LOOK_FOCUS)
        gfx_draw_circle(s, kx, ky, radius + 3.0f, 2.0f, gfx_rgba(0x2D, 0x7D, 0xD2, 0xD0));
}

uint32_t look_slider_value_at(struct gfx_rect r, int32_t x)
{
    struct gfx_rect t = slider_track(r);
    if (t.w <= 0)
        return 0;
    int32_t at = x - t.x;
    if (at < 0)
        at = 0;
    if (at > t.w)
        at = t.w;
    return (uint32_t)((int64_t)at * 1000 / t.w);
}

void look_tab(struct gfx_surface *s, struct gfx_rect r, const char *label, unsigned flags)
{
    bool on = flags & LOOK_ON;
    if (on)
        gfx_fill_round_rect(s, r, LOOK_RADIUS, gfx_rgba(0xFF, 0xFF, 0xFF, 0x1C));
    else
        look_hover(s, r, LOOK_RADIUS, flags);
    uint32_t color = (flags & LOOK_OFF) ? LOOK_DISABLED : on ? LOOK_TEXT : LOOK_TEXT_2;
    gfx_draw_text_in(s, look_font(on ? LOOK_FONT_BOLD : LOOK_FONT_NORMAL), r, label,
                     GFX_ALIGN_CENTER, color);
    if (on)
        gfx_fill_round_rect(s, gfx_rect_make(r.x + r.w / 2 - 12, r.y + r.h - 3, 24, 3), 1,
                            LOOK_ACCENT);
    if (flags & LOOK_FOCUS)
        look_focus_ring(s, r, LOOK_RADIUS);
}

void look_nav_item(struct gfx_surface *s, struct gfx_rect r, unsigned flags)
{
    if (flags & LOOK_ON)
        gfx_fill_round_rect(s, r, LOOK_RADIUS, (flags & LOOK_DOWN) ? LOOK_ACCENT_PRESSED
                                                                   : LOOK_ACCENT);
    else
        look_hover(s, r, LOOK_RADIUS, flags);
    if (flags & LOOK_FOCUS)
        look_focus_ring(s, r, LOOK_RADIUS);
}

/* ------------------------------------------------------ menu bar, menus -- */

void look_menu_bar(struct gfx_surface *s, struct gfx_rect r)
{
    gfx_fill_rect(s, r, LOOK_WINDOW);
    gfx_draw_hline(s, r.x, r.y + r.h - 1, r.w, gfx_rgba(0x00, 0x00, 0x00, 0x60));
}

void look_menu_title(struct gfx_surface *s, struct gfx_rect r, const char *label,
                     unsigned flags)
{
    look_hover(s, r, 6, flags);
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), r, label, GFX_ALIGN_CENTER,
                     (flags & LOOK_OFF) ? LOOK_DISABLED : LOOK_TEXT);
}

void look_menu(struct gfx_surface *s, struct gfx_rect r)
{
    look_flyout(s, r, 8);
}

void look_menu_item(struct gfx_surface *s, struct gfx_rect row, const char *label,
                    const char *shortcut, unsigned flags)
{
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    bool enabled = !(flags & LOOK_OFF);
    if (enabled && (flags & LOOK_HOT))
        gfx_fill_round_rect(s, gfx_rect_make(row.x + 5, row.y, row.w - 10, row.h), 5,
                            (flags & LOOK_DOWN) ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x30)
                                                : gfx_rgba(0xFF, 0xFF, 0xFF, 0x22));
    if (flags & LOOK_ON)
        look_check(s, (float)row.x + 16.0f, (float)row.y + (float)row.h / 2.0f - 0.5f,
                   enabled ? LOOK_TEXT : LOOK_DISABLED);
    int32_t shortcut_w = shortcut != NULL && shortcut[0] ? gfx_text_width(f, shortcut) + 24 : 0;
    gfx_draw_text_in(s, f, gfx_rect_make(row.x + LOOK_MENU_INDENT, row.y,
                                         row.w - LOOK_MENU_INDENT - 14 - shortcut_w, row.h),
                     label, GFX_ALIGN_LEFT, enabled ? LOOK_TEXT : LOOK_DISABLED);
    if (shortcut_w > 0)
        gfx_draw_text_in(s, f, gfx_rect_make(row.x + row.w - 14 - shortcut_w, row.y, shortcut_w,
                                             row.h),
                         shortcut, GFX_ALIGN_RIGHT, enabled ? LOOK_TEXT_3 : LOOK_DISABLED);
}

void look_menu_separator(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    gfx_draw_hline(s, x + 10, y + LOOK_MENU_SEPARATOR / 2, w - 20, LOOK_SEPARATOR);
}

/* ---------------------------------------------------------- scroll bars -- */

/* The track runs the bar's whole length, less 2 pixels at each end. */
static void track(const struct look_scrollbar *sb, int32_t *start, int32_t *length)
{
    *start = (sb->vertical ? sb->rect.y : sb->rect.x) + 2;
    *length = (sb->vertical ? sb->rect.h : sb->rect.w) - 4;
}

struct gfx_rect look_scrollbar_thumb(const struct look_scrollbar *sb)
{
    int32_t start, length;
    track(sb, &start, &length);
    if (sb->total <= sb->visible || length < 8)
        return gfx_rect_make(0, 0, 0, 0);   /* nothing to scroll: no thumb */
    int64_t thumb = (int64_t)length * sb->visible / sb->total;
    if (thumb < 24)
        thumb = 24;                         /* always big enough to grab */
    if (thumb > length)
        thumb = length;
    int64_t range = sb->total - sb->visible;
    int64_t position = sb->position < 0 ? 0 : sb->position > range ? range : sb->position;
    int32_t at = start + (int32_t)((length - thumb) * position / range);
    /* The thumb's box is the bar's whole width (easy to hit); what is
     * DRAWN in it is a narrower pill. */
    if (sb->vertical)
        return gfx_rect_make(sb->rect.x, at, sb->rect.w, (int32_t)thumb);
    return gfx_rect_make(at, sb->rect.y, (int32_t)thumb, sb->rect.h);
}

enum look_scroll_part look_scrollbar_hit(const struct look_scrollbar *sb, int32_t x, int32_t y)
{
    if (gfx_rect_empty(sb->rect) || !gfx_rect_contains(sb->rect, x, y))
        return LOOK_SCROLL_NONE;
    struct gfx_rect thumb = look_scrollbar_thumb(sb);
    if (gfx_rect_empty(thumb))
        return LOOK_SCROLL_NONE;
    int32_t at = sb->vertical ? y : x;
    int32_t t0 = sb->vertical ? thumb.y : thumb.x;
    int32_t t1 = t0 + (sb->vertical ? thumb.h : thumb.w);
    return at < t0 ? LOOK_SCROLL_PAGE_BACK : at >= t1 ? LOOK_SCROLL_PAGE_FORWARD
                                                     : LOOK_SCROLL_THUMB;
}

int64_t look_scrollbar_position_at(const struct look_scrollbar *sb, int32_t at)
{
    int32_t start, length;
    track(sb, &start, &length);
    struct gfx_rect thumb = look_scrollbar_thumb(sb);
    int32_t thumb_length = sb->vertical ? thumb.h : thumb.w;
    int64_t range = sb->total - sb->visible;
    if (range <= 0 || length <= thumb_length)
        return 0;
    int64_t p = (int64_t)(at - start) * range / (length - thumb_length);
    return p < 0 ? 0 : p > range ? range : p;
}

void look_scrollbar_draw(struct gfx_surface *s, const struct look_scrollbar *sb)
{
    struct gfx_rect r = sb->rect;
    if (gfx_rect_empty(r) || gfx_rect_empty(gfx_rect_intersect(r, s->clip)))
        return;
    bool active = sb->hot != LOOK_SCROLL_NONE || sb->pressed;
    /* The track shows only while the pointer is on the bar. */
    if (active) {
        struct gfx_rect t = gfx_rect_make(r.x + 2, r.y + 2, r.w - 4, r.h - 4);
        gfx_fill_round_rect(s, t, (sb->vertical ? t.w : t.h) / 2, gfx_rgba(0xFF, 0xFF, 0xFF, 0x0C));
    }
    struct gfx_rect thumb = look_scrollbar_thumb(sb);
    if (gfx_rect_empty(thumb))
        return;
    /* A pill 6 pixels thick, 8 under the pointer, along the far edge. */
    int32_t thick = active ? 8 : 6;
    struct gfx_rect pill;
    if (sb->vertical)
        pill = gfx_rect_make(r.x + r.w - 2 - thick, thumb.y, thick, thumb.h);
    else
        pill = gfx_rect_make(thumb.x, r.y + r.h - 2 - thick, thumb.w, thick);
    uint32_t color = sb->hot == LOOK_SCROLL_THUMB && sb->pressed ? gfx_rgba(0xFF, 0xFF, 0xFF, 0xB0)
                   : sb->hot == LOOK_SCROLL_THUMB                ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x90)
                   : active                                      ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x70)
                                                                 : gfx_rgba(0xFF, 0xFF, 0xFF, 0x50);
    gfx_fill_round_rect(s, pill, thick / 2, color);
}

/* --------------------------------------------------------------- dialogs -- */

void look_dim(struct gfx_surface *s, struct gfx_rect r)
{
    gfx_fill_rect(s, r, gfx_rgba(0, 0, 0, 0x80));
}

int32_t look_dialog(struct gfx_surface *s, struct gfx_rect box, const char *title)
{
    gfx_draw_shadow(s, box, LOOK_DIALOG_RADIUS, 18, gfx_rgba(0, 0, 0, 0x90));
    gfx_fill_round_rect(s, box, LOOK_DIALOG_RADIUS, LOOK_DIALOG);
    gfx_draw_round_rect(s, box, LOOK_DIALOG_RADIUS, 1, gfx_rgba(0x60, 0x60, 0x60, 0xA0));
    const struct gfx_font *f = look_font(LOOK_FONT_MEDIUM);
    if (title == NULL || title[0] == '\0')
        return box.y + 18;
    gfx_draw_text_fit(s, f, box.x + 22, box.y + 18, title, box.w - 44, LOOK_TEXT);
    return box.y + 18 + f->line_height;
}

void look_badge(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, enum look_badge kind)
{
    uint32_t color;
    const char *symbol;
    switch (kind) {
    case LOOK_BADGE_WARNING:  color = gfx_rgb(0xE0, 0x9A, 0x1E); symbol = "!"; break;
    case LOOK_BADGE_ERROR:    color = LOOK_DANGER;               symbol = "\xC3\x97"; break;
    case LOOK_BADGE_QUESTION: color = LOOK_ACCENT;               symbol = "?"; break;
    case LOOK_BADGE_INFO:
    default:                  color = LOOK_ACCENT;               symbol = "i"; break;
    }
    float c = (float)size / 2.0f;
    gfx_fill_circle(s, (float)x + c, (float)y + c, c - 0.5f, color);
    gfx_draw_text_in(s, gfx_font_get(GFX_FONT_SANS_BOLD, size >= 28 ? 20 : 16),
                     gfx_rect_make(x, y, size, size), symbol, GFX_ALIGN_CENTER,
                     gfx_rgb(0xFF, 0xFF, 0xFF));
}
