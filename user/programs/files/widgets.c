/*
 * widgets.c - the small drawing pieces of the explorer: fonts, icons,
 * buttons, highlights, arrows and the one-line text field.
 *
 * The look follows Windows 7 (the desktop's own pieces in
 * user/programs/desktop/ui.c use the same colours); the code is a copy
 * adapted to a program's needs rather than shared, because the desktop's
 * versions draw with the desktop's global state (its fonts, its damage
 * list) - a program has its own.
 *
 * ICONS come from /res (folder.bmp, file.bmp, image.bmp, app.bmp,
 * disk.bmp), loaded once at start-up and shrunk to 16 x 16 by averaging
 * (see icon_shrink()). If one is missing or broken the explorer still works:
 * a simple drawn shape stands in.
 */
#include "files.h"

struct ui_fonts fonts;

/* ------------------------------------------------------------- icons -- */

static struct gfx_surface icons[ICON_COUNT];
static uint32_t icon_pixels[ICON_COUNT][ICON_SIZE * ICON_SIZE];
static const char *const icon_files[ICON_COUNT] = {
    "/res/folder.bmp", "/res/file.bmp", "/res/image.bmp", "/res/app.bmp", "/res/disk.bmp",
};

/*
 * Shrink src into dst (dst smaller) by averaging: each new pixel is the
 * mean of a 4 x 4 grid of samples over the source pixels it covers.
 * Plain bilinear scaling looks at only 4 source pixels, so shrinking
 * 48 -> 16 would skip most of them and look ragged. Pixels are
 * premultiplied, so averaging them directly is correct, transparency
 * included. (The same method as the desktop's apps.c.)
 */
void icon_shrink(struct gfx_surface *dst, const struct gfx_surface *src)
{
    for (int32_t y = 0; y < dst->height; y++) {
        for (int32_t x = 0; x < dst->width; x++) {
            uint32_t sum[4] = { 0, 0, 0, 0 };
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    int32_t px = (int32_t)(((int64_t)x * 4 + sx) * src->width / (dst->width * 4));
                    int32_t py = (int32_t)(((int64_t)y * 4 + sy) * src->height /
                                           (dst->height * 4));
                    uint32_t p = src->pixels[py * src->stride + px];
                    for (int c = 0; c < 4; c++)
                        sum[c] += (p >> (c * 8)) & 0xFF;
                }
            }
            uint32_t out = 0;
            for (int c = 0; c < 4; c++)
                out |= ((sum[c] + 8) / 16) << (c * 8);
            dst->pixels[y * dst->stride + x] = out;
        }
    }
}

/* A stand-in drawn with shapes, for an icon whose file is missing. */
static void draw_fallback_icon(struct gfx_surface *s, enum icon_id id)
{
    switch (id) {
    case ICON_FOLDER:
        gfx_fill_round_rect(s, gfx_rect_make(1, 3, 7, 4), 1, gfx_rgb(0xD9, 0xA4, 0x41));
        gfx_fill_round_rect(s, gfx_rect_make(1, 5, 14, 9), 1, gfx_rgb(0xF0, 0xC4, 0x5C));
        break;
    case ICON_DISK:
        gfx_fill_round_rect(s, gfx_rect_make(1, 5, 14, 7), 2, gfx_rgb(0x8A, 0x96, 0xA8));
        gfx_fill_rect(s, gfx_rect_make(11, 9, 2, 1), gfx_rgb(0x4C, 0xD0, 0x50));
        break;
    case ICON_APP:
        gfx_fill_round_rect(s, gfx_rect_make(1, 2, 14, 12), 1, gfx_rgb(0x3C, 0x7F, 0xB1));
        gfx_fill_rect(s, gfx_rect_make(2, 5, 12, 8), gfx_rgb(0xF4, 0xF8, 0xFC));
        break;
    case ICON_IMAGE:
        gfx_fill_rect(s, gfx_rect_make(1, 2, 14, 12), gfx_rgb(0x6F, 0xA8, 0xDC));
        gfx_fill_rect(s, gfx_rect_make(1, 10, 14, 4), gfx_rgb(0x5F, 0xA0, 0x48));
        break;
    case ICON_FILE:
    case ICON_COUNT:
        gfx_fill_rect(s, gfx_rect_make(3, 1, 10, 14), gfx_rgb(0xFF, 0xFF, 0xFF));
        gfx_draw_rect(s, gfx_rect_make(3, 1, 10, 14), 1, gfx_rgb(0x8C, 0x8C, 0x8C));
        break;
    }
}

static void load_icon(enum icon_id id)
{
    struct gfx_surface *dst = &icons[id];
    gfx_surface_init(dst, icon_pixels[id], ICON_SIZE, ICON_SIZE, ICON_SIZE);
    gfx_clear(dst, 0);
    struct gfx_surface image;
    if (gfx_image_load(icon_files[id], &image, NULL) == 0) {
        bool usable = image.width >= ICON_SIZE && image.height >= ICON_SIZE &&
                      image.width <= 512 && image.height <= 512;
        if (usable)
            icon_shrink(dst, &image);
        gfx_surface_free(&image);
        if (usable)
            return;
    }
    draw_fallback_icon(dst, id);
}

void ui_init(void)
{
    fonts.normal = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    fonts.small = gfx_font_get(GFX_FONT_SANS, 11);
    for (int i = 0; i < ICON_COUNT; i++)
        load_icon((enum icon_id)i);
}

const char *icon_file(enum icon_id id)
{
    return icon_files[id < ICON_COUNT ? id : ICON_FILE];
}

const struct gfx_surface *icon(enum icon_id id)
{
    return &icons[id < ICON_COUNT ? id : ICON_FILE];
}

enum icon_id icon_for_kind(enum item_kind kind)
{
    switch (kind) {
    case KIND_FOLDER:  return ICON_FOLDER;
    case KIND_IMAGE:   return ICON_IMAGE;
    case KIND_PROGRAM: return ICON_APP;
    case KIND_TEXT:
    case KIND_FILE:
    case KIND_COUNT:
        break;
    }
    return ICON_FILE;
}

/* ------------------------------------------------------------ shapes -- */

/*
 * A rounded rectangle filled with a vertical gradient. Nothing in gfx
 * does both at once, so: the straight middle rows are plain gradient
 * rows; each row in the rounded top and bottom is a rounded rectangle
 * clipped to that one row (in its row's colour) - the corners stay
 * smooth. Only rows inside the clip are drawn.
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

void draw_highlight(struct gfx_surface *s, struct gfx_rect r, bool strong, bool focused)
{
    if (strong) {
        /* Selected: Explorer's light blue, deeper when the list has
         * the keyboard. */
        if (focused) {
            fill_round_gradient(s, r, 3, gfx_rgb(0xDC, 0xEB, 0xFC), gfx_rgb(0xC1, 0xDB, 0xFC));
            gfx_draw_round_rect(s, r, 3, 1, gfx_rgb(0x7D, 0xA2, 0xCE));
        } else {
            fill_round_gradient(s, r, 3, gfx_rgb(0xF8, 0xF8, 0xF8), gfx_rgb(0xE5, 0xE5, 0xE5));
            gfx_draw_round_rect(s, r, 3, 1, gfx_rgb(0xD9, 0xD9, 0xD9));
        }
    } else {
        /* Hover. */
        fill_round_gradient(s, r, 3, gfx_rgb(0xFA, 0xFB, 0xFD), gfx_rgb(0xEB, 0xF3, 0xFD));
        gfx_draw_round_rect(s, r, 3, 1, gfx_rgb(0xB8, 0xD6, 0xFB));
    }
}

void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label, bool hover,
                 bool pressed, bool is_default, bool enabled)
{
    uint32_t border, top, bottom;
    if (!enabled) {
        border = gfx_rgb(0xAD, 0xB2, 0xB5);
        top = bottom = gfx_rgb(0xF4, 0xF4, 0xF4);
    } else if (pressed) {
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
    if (enabled && is_default && !pressed)
        gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 2, 1, gfx_rgba(0x48, 0xC4, 0xFF, 0x90));
    else if (enabled)
        gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 2, 1, gfx_rgba(255, 255, 255, 0xA0));
    gfx_draw_text_in(s, fonts.normal, r, label, GFX_ALIGN_CENTER,
                     enabled ? COLOR_TEXT : COLOR_DISABLED);
}

void draw_flat_button(struct gfx_surface *s, struct gfx_rect r, bool hover, bool pressed)
{
    if (!hover && !pressed)
        return;
    if (pressed) {
        fill_round_gradient(s, r, 3, gfx_rgb(0xC2, 0xD8, 0xF0), gfx_rgb(0xD9, 0xE8, 0xF8));
        gfx_draw_round_rect(s, r, 3, 1, gfx_rgb(0x6E, 0x8D, 0xB4));
    } else {
        fill_round_gradient(s, r, 3, gfx_rgb(0xF6, 0xFA, 0xFF), gfx_rgb(0xDD, 0xEA, 0xF8));
        gfx_draw_round_rect(s, r, 3, 1, gfx_rgb(0x9C, 0xB8, 0xDA));
    }
}

void draw_arrow(struct gfx_surface *s, struct gfx_rect r, int dx, int dy, uint32_t color)
{
    /* A chevron-headed arrow: a shaft and two strokes, anti-aliased. */
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float len = 5.0f;
    float fx = (float)dx, fy = (float)dy;
    float tip_x = cx + fx * len, tip_y = cy + fy * len;
    gfx_draw_line_smooth(s, cx - fx * len, cy - fy * len, tip_x, tip_y, 2.0f, color);
    /* The head's strokes go back from the tip at 45 degrees. */
    float px = -fy, py = fx;            /* perpendicular */
    gfx_draw_line_smooth(s, tip_x, tip_y, tip_x - fx * 4.0f + px * 4.0f,
                         tip_y - fy * 4.0f + py * 4.0f, 2.0f, color);
    gfx_draw_line_smooth(s, tip_x, tip_y, tip_x - fx * 4.0f - px * 4.0f,
                         tip_y - fy * 4.0f - py * 4.0f, 2.0f, color);
}

void draw_round_nav_button(struct gfx_surface *s, struct gfx_rect r, int direction,
                           bool enabled, bool hover, bool pressed)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float radius = (float)(r.w < r.h ? r.w : r.h) / 2.0f - 1.0f;
    uint32_t ring, fill, shine;
    if (!enabled) {
        ring = gfx_rgb(0xB4, 0xC0, 0xCE);
        fill = gfx_rgb(0xD8, 0xE1, 0xEB);
        shine = gfx_rgba(255, 255, 255, 0x50);
    } else if (pressed) {
        ring = gfx_rgb(0x15, 0x3A, 0x6B);
        fill = gfx_rgb(0x1E, 0x55, 0x9A);
        shine = gfx_rgba(255, 255, 255, 0x30);
    } else if (hover) {
        ring = gfx_rgb(0x1C, 0x4B, 0x8A);
        fill = gfx_rgb(0x3A, 0x8C, 0xE6);
        shine = gfx_rgba(255, 255, 255, 0x70);
    } else {
        ring = gfx_rgb(0x1F, 0x4E, 0x88);
        fill = gfx_rgb(0x2D, 0x72, 0xC4);
        shine = gfx_rgba(255, 255, 255, 0x60);
    }
    gfx_fill_circle(s, cx, cy, radius, ring);
    gfx_fill_circle(s, cx, cy, radius - 1.0f, fill);
    /* Glassy highlight on the top half. */
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_make(r.x, r.y, r.w, r.h / 2)));
    gfx_fill_circle(s, cx, cy, radius - 2.0f, shine);
    s->clip = saved;
    draw_arrow(s, r, direction, 0, enabled ? gfx_rgb(0xFF, 0xFF, 0xFF)
                                           : gfx_rgb(0xF4, 0xF6, 0xF9));
}

/* -------------------------------------------------------- text field -- */

/* Byte offsets of the character before / after `at` (UTF-8 aware:
 * continuation bytes are 10xxxxxx). */
static size_t previous_char(const struct text_field *f, size_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && ((uint8_t)f->text[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static size_t next_char(const struct text_field *f, size_t at)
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
    memset(f, 0, sizeof *f);
    strlcpy(f->text, text, sizeof f->text);
    f->length = strlen(f->text);
    /* A text too long for the field was cut, maybe in the middle of a
     * multi-byte character: drop that broken last character, so the
     * text stays valid UTF-8. */
    if (strlen(text) >= sizeof f->text) {
        size_t lead = f->length;
        while (lead > 0 && ((uint8_t)f->text[lead - 1] & 0xC0) == 0x80)
            lead--;
        if (lead > 0) {
            uint8_t c = (uint8_t)f->text[lead - 1];
            size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
            if (f->length - (lead - 1) < need) {
                f->length = lead - 1;
                f->text[f->length] = '\0';
            }
        }
    }
    f->cursor = f->anchor = f->length;
}

void field_select(struct text_field *f, size_t from, size_t to)
{
    f->anchor = from <= f->length ? from : f->length;
    f->cursor = to <= f->length ? to : f->length;
}

static bool has_selection(const struct text_field *f)
{
    return f->anchor != f->cursor;
}

/* Remove the selected text; the cursor goes where it was. */
static void delete_selection(struct text_field *f)
{
    size_t from = f->anchor < f->cursor ? f->anchor : f->cursor;
    size_t to = f->anchor < f->cursor ? f->cursor : f->anchor;
    memmove(f->text + from, f->text + to, f->length - to + 1);
    f->length -= to - from;
    f->cursor = f->anchor = from;
}

bool field_key(struct text_field *f, const struct input_event *e)
{
    if (e->type != INPUT_EVENT_KEY || e->action == KEY_ACTION_RELEASE)
        return false;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    size_t old_cursor = f->cursor, old_anchor = f->anchor, old_length = f->length;
    size_t target = f->cursor;
    bool moving = true;
    switch (e->key) {
    case KEY_LEFT:
        if (has_selection(f) && !shift)
            target = f->anchor < f->cursor ? f->anchor : f->cursor;
        else
            target = previous_char(f, f->cursor);
        break;
    case KEY_RIGHT:
        if (has_selection(f) && !shift)
            target = f->anchor > f->cursor ? f->anchor : f->cursor;
        else
            target = next_char(f, f->cursor);
        break;
    case KEY_HOME: target = 0; break;
    case KEY_END:  target = f->length; break;
    default:
        moving = false;
        break;
    }
    if (moving) {
        f->cursor = target;
        if (!shift)
            f->anchor = target;
        return f->cursor != old_cursor || f->anchor != old_anchor;
    }

    if (ctrl && e->key == KEY_A) {
        field_select(f, 0, f->length);
    } else if (e->key == KEY_BACKSPACE || e->key == KEY_DELETE) {
        if (has_selection(f)) {
            delete_selection(f);
        } else {
            size_t from = e->key == KEY_BACKSPACE ? previous_char(f, f->cursor) : f->cursor;
            size_t to = e->key == KEY_BACKSPACE ? f->cursor : next_char(f, f->cursor);
            if (to > from) {
                memmove(f->text + from, f->text + to, f->length - to + 1);
                f->length -= to - from;
                f->cursor = f->anchor = from;
            }
        }
    } else if (e->codepoint >= 0x20 && e->codepoint != 0x7F &&
               !(e->modifiers & (MOD_CTRL | MOD_LEFT_ALT))) {
        /* A character to type (not with Ctrl or Alt: shortcuts). AltGr
         * (right Alt) types characters on European layouts, so it's
         * allowed. */
        char bytes[8];
        size_t n = 0;
        if (e->accent != 0)
            n += gfx_utf8_encode(e->accent, bytes);
        n += gfx_utf8_encode(e->codepoint, bytes + n);
        if (has_selection(f))
            delete_selection(f);
        if (n > 0 && f->length + n < sizeof f->text) {
            memmove(f->text + f->cursor + n, f->text + f->cursor, f->length - f->cursor + 1);
            memcpy(f->text + f->cursor, bytes, n);
            f->length += n;
            f->cursor += n;
            f->anchor = f->cursor;
        }
    } else {
        return false;
    }
    return f->cursor != old_cursor || f->anchor != old_anchor || f->length != old_length;
}

/* The inner text area of a field drawn in r. */
static struct gfx_rect field_inner(struct gfx_rect r)
{
    return gfx_rect_make(r.x + 5, r.y + 1, r.w - 10, r.h - 2);
}

void field_click(struct text_field *f, struct gfx_rect r, int32_t x, bool extend)
{
    struct gfx_rect inner = field_inner(r);
    int32_t want = x - inner.x + f->scroll;
    /* Walk the characters; stop at the one whose middle is past x. */
    size_t at = 0;
    while (at < f->length) {
        size_t next = next_char(f, at);
        int32_t left = gfx_text_width_n(fonts.normal, f->text, at);
        int32_t right = gfx_text_width_n(fonts.normal, f->text, next);
        if (want < (left + right) / 2)
            break;
        at = next;
    }
    f->cursor = at;
    if (!extend)
        f->anchor = at;
}

void field_draw(struct gfx_surface *s, struct gfx_rect r, struct text_field *f, bool focused)
{
    const struct gfx_font *font = fonts.normal;
    gfx_fill_rect(s, r, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_rect(s, r, 1, focused ? gfx_rgb(0x3D, 0x7B, 0xAD) : gfx_rgb(0xAB, 0xAD, 0xB3));
    struct gfx_rect inner = field_inner(r);
    if (inner.w <= 2)
        return;
    int32_t y = r.y + (r.h - font->line_height) / 2;

    /* Scroll so the cursor stays visible (only as much as needed). */
    int32_t cursor_x = gfx_text_width_n(font, f->text, f->cursor);
    if (cursor_x - f->scroll > inner.w - 2)
        f->scroll = cursor_x - (inner.w - 2);
    if (cursor_x - f->scroll < 0)
        f->scroll = cursor_x;
    int32_t total = gfx_text_width_n(font, f->text, f->length);
    if (f->scroll > 0 && total - f->scroll < inner.w - 2)
        f->scroll = total - (inner.w - 2) > 0 ? total - (inner.w - 2) : 0;

    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, inner));
    int32_t x0 = inner.x - f->scroll;
    if (focused && has_selection(f)) {
        size_t from = f->anchor < f->cursor ? f->anchor : f->cursor;
        size_t to = f->anchor < f->cursor ? f->cursor : f->anchor;
        int32_t a = gfx_text_width_n(font, f->text, from);
        int32_t b = gfx_text_width_n(font, f->text, to);
        /* Text before, the selection white on blue, text after. */
        gfx_draw_text_n(s, font, x0, y, f->text, from, COLOR_TEXT);
        gfx_fill_rect(s, gfx_rect_make(x0 + a, y, b - a, font->line_height),
                      gfx_rgb(0x33, 0x99, 0xFF));
        gfx_draw_text_n(s, font, x0 + a, y, f->text + from, to - from, gfx_rgb(255, 255, 255));
        gfx_draw_text_n(s, font, x0 + b, y, f->text + to, f->length - to, COLOR_TEXT);
    } else if (f->length > 0) {
        gfx_draw_text_n(s, font, x0, y, f->text, f->length, COLOR_TEXT);
    }
    if (focused)
        gfx_draw_vline(s, x0 + cursor_x, y + 1, font->line_height - 2, COLOR_TEXT);
    s->clip = saved;
}
