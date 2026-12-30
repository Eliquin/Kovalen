/*
 * look.c - what both KCalculator views draw the same way: the colours of
 * each theme, the keys' labels with their little markup (superscripts,
 * subscripts, drawn signs), the icons, and the header with the view
 * drop-down.
 *
 * THE COLOURS are the Calculator's (user/programs/calc/view.c) in dark and
 * light - its key faces, its display box - and the theme's tokens for the
 * rest: the accent (SHIFT, the variables and memory keys, "="; the person's
 * accent colour, followed live), the warning colour (AC, backspace), text
 * and separators. In high contrast every colour is the theme's: black
 * faces with white outlines, the theme's accent and warning.
 */
#include "app.h"
#include "kcalc_font.h"
#include <math.h>

/* ------------------------------------------------------------ colours -- */

static uint32_t with_alpha(uint32_t argb, uint32_t alpha)
{
    return (argb & 0x00FFFFFFu) | alpha << 24;
}

void kc_palette_make(struct kc_palette *p, const struct kui_theme *theme, bool dark)
{
    const uint32_t *c = theme->color;
    bool hc = kui_theme_is_high_contrast(theme);
    p->high_contrast = hc;
    p->window = c[KUI_C_WINDOW];
    p->text = c[KUI_C_TEXT];
    p->text_2 = c[KUI_C_TEXT_2];
    p->text_3 = c[KUI_C_TEXT_3];
    p->accent = c[KUI_C_ACCENT];
    p->accent_pressed = c[KUI_C_ACCENT_PRESSED];
    p->on_accent = c[KUI_C_ON_ACCENT];
    p->warning = c[KUI_C_WARNING];
    p->sidebar = c[KUI_C_SIDEBAR];
    p->hover = c[KUI_C_HOVER];
    p->pressed = c[KUI_C_PRESSED];
    if (hc) {
        p->display = c[KUI_C_EDITOR];
        p->display_border = c[KUI_C_CARD_BORDER];
        for (int i = 0; i < 3; i++)
            p->digit[i] = p->function[i] = i == 0 ? c[KUI_C_BUTTON]
                                        : i == 1 ? c[KUI_C_BUTTON_HOVER] : c[KUI_C_BUTTON_PRESSED];
        p->key_border = c[KUI_C_TEXT];
        p->text_pressed = c[KUI_C_TEXT];
        p->text_disabled = c[KUI_C_DISABLED];
        p->accent_text = c[KUI_C_ACCENT];
        p->chip = c[KUI_C_ACCENT];
        p->pill = 0;
        p->panel_line = c[KUI_C_CARD_BORDER];
        return;
    }
    p->key_border = 0;
    if (dark) {
        p->display = 0xFF212121u;
        p->display_border = c[KUI_C_CARD_BORDER];
        p->digit[0] = 0xFF464646u, p->digit[1] = 0xFF505050u, p->digit[2] = 0xFF3C3C3Cu;
        p->function[0] = 0xFF383838u, p->function[1] = 0xFF424242u, p->function[2] = 0xFF303030u;
        p->text_pressed = 0xFFD8D8D8u;
        p->text_disabled = 0xFF707070u;
        p->accent_text = c[KUI_C_ACCENT_HOVER];         /* the mockup's lighter blue */
        p->chip = with_alpha(c[KUI_C_ACCENT], 0x60);
        p->pill = 0x20FFFFFFu;
        p->panel_line = 0x60000000u;
    } else {
        p->display = 0xFFFFFFFFu;
        p->display_border = c[KUI_C_CARD_BORDER];
        p->digit[0] = 0xFFFFFFFFu, p->digit[1] = 0xFFF5F5F5u, p->digit[2] = 0xFFEBEBEBu;
        p->function[0] = 0xFFF7F7F7u, p->function[1] = 0xFFEEEEEEu, p->function[2] = 0xFFE4E4E4u;
        p->text_pressed = 0xFF5C5C5Cu;
        p->text_disabled = 0xFFA3A3A3u;
        p->accent_text = c[KUI_C_ACCENT];
        p->chip = with_alpha(c[KUI_C_ACCENT], 0x40);
        p->pill = 0x0F000000u;
        p->panel_line = 0x18000000u;
    }
}

uint64_t kc_hash(uint64_t h, const char *text)
{
    for (; text != NULL && *text != '\0'; text++)
        h = (h ^ (uint8_t)*text) * 0x100000001B3ull;
    return h * 0x100000001B3ull;
}

/* ------------------------------------------------------------- shapes -- */

/* A filled triangle, smoothed by 4x4 supersampling into a small mask. */
static void fill_triangle(struct gfx_surface *s, float ax, float ay, float bx, float by,
                          float cx, float cy, uint32_t color)
{
    float x0 = fminf(ax, fminf(bx, cx)), y0 = fminf(ay, fminf(by, cy));
    float x1 = fmaxf(ax, fmaxf(bx, cx)), y1 = fmaxf(ay, fmaxf(by, cy));
    int32_t left = (int32_t)floorf(x0), top = (int32_t)floorf(y0);
    int32_t w = (int32_t)ceilf(x1) - left + 1, h = (int32_t)ceilf(y1) - top + 1;
    enum { MAX = 96 };
    if (w <= 0 || h <= 0 || w > MAX || h > MAX)
        return;
    static uint8_t mask[MAX * MAX];
    float area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (area == 0)
        return;
    float sign = area > 0 ? 1.0f : -1.0f;
    for (int32_t y = 0; y < h; y++)
        for (int32_t x = 0; x < w; x++) {
            int inside = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    float px = (float)(left + x) + (sx + 0.5f) / 4.0f;
                    float py = (float)(top + y) + (sy + 0.5f) / 4.0f;
                    float e0 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) * sign;
                    float e1 = ((cx - bx) * (py - by) - (cy - by) * (px - bx)) * sign;
                    float e2 = ((ax - cx) * (py - cy) - (ay - cy) * (px - cx)) * sign;
                    if (e0 >= 0 && e1 >= 0 && e2 >= 0)
                        inside++;
                }
            mask[y * w + x] = (uint8_t)(inside * 255 / 16);
        }
    gfx_fill_mask(s, left, top, mask, w, h, w, color);
}

void kc_draw_backspace(struct gfx_surface *s, float cx, float cy, float size, uint32_t color)
{
    /* the Calculator's sign: an arrow-shaped outline with an x in it */
    float h = size * 0.80f, w = size * 1.20f;
    float x0 = cx - w / 2.0f, x1 = cx + w / 2.0f, xm = x0 + h / 2.0f;
    float top = cy - h / 2.0f, bottom = cy + h / 2.0f;
    float line = size / 16.0f < 1.1f ? 1.1f : size / 16.0f;
    gfx_draw_line_smooth(s, x0, cy, xm, top, line, color);
    gfx_draw_line_smooth(s, xm, top, x1, top, line, color);
    gfx_draw_line_smooth(s, x1, top, x1, bottom, line, color);
    gfx_draw_line_smooth(s, x1, bottom, xm, bottom, line, color);
    gfx_draw_line_smooth(s, xm, bottom, x0, cy, line, color);
    float xc = (xm + x1) / 2.0f, d = h * 0.18f;
    gfx_draw_line_smooth(s, xc - d, cy - d, xc + d, cy + d, line, color);
    gfx_draw_line_smooth(s, xc - d, cy + d, xc + d, cy - d, line, color);
}

void kc_draw_clock(struct gfx_surface *s, float cx, float cy, float r, uint32_t color)
{
    float line = r / 5.0f < 1.2f ? 1.2f : r / 5.0f;
    gfx_draw_circle(s, cx, cy, r, line, color);
    gfx_draw_line_smooth(s, cx, cy - r * 0.55f, cx, cy, line, color);
    gfx_draw_line_smooth(s, cx, cy, cx + r * 0.42f, cy + r * 0.3f, line, color);
}

void kc_draw_dots(struct gfx_surface *s, float cx, float cy, float scale, uint32_t color)
{
    for (int i = -1; i <= 1; i++)
        gfx_fill_circle(s, cx + (float)i * 5.0f * scale, cy, 1.5f * scale, color);
}

void kc_draw_info(struct gfx_surface *s, float cx, float cy, float r, uint32_t color,
                  const struct gfx_font *f)
{
    gfx_draw_circle(s, cx, cy, r, r / 6.5f < 1.1f ? 1.1f : r / 6.5f, color);
    float line = r / 6.0f < 1.2f ? 1.2f : r / 6.0f;
    gfx_draw_line_smooth(s, cx, cy - r * 0.08f, cx, cy + r * 0.5f, line, color);
    gfx_fill_circle(s, cx, cy - r * 0.42f, line * 0.75f, color);
    (void)f;
}

void kc_draw_bin(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    float line = 1.2f;
    gfx_draw_line_smooth(s, cx - 7, cy - 5, cx + 7, cy - 5, line, color);
    gfx_draw_line_smooth(s, cx - 2.5f, cy - 7.5f, cx + 2.5f, cy - 7.5f, line, color);
    gfx_draw_line_smooth(s, cx - 5.5f, cy - 5, cx - 4.5f, cy + 8, line, color);
    gfx_draw_line_smooth(s, cx + 5.5f, cy - 5, cx + 4.5f, cy + 8, line, color);
    gfx_draw_line_smooth(s, cx - 4.5f, cy + 8, cx + 4.5f, cy + 8, line, color);
    gfx_draw_line_smooth(s, cx - 1.8f, cy - 2, cx - 1.6f, cy + 5, line, color);
    gfx_draw_line_smooth(s, cx + 1.8f, cy - 2, cx + 1.6f, cy + 5, line, color);
}

/* The angle sign ∠, which no font of ours has: `size` pixels text. */
static float draw_angle(struct gfx_surface *s, float x, float cy, float size, uint32_t color)
{
    float a = size * 0.62f;
    float line = size / 13.0f < 1.1f ? 1.1f : size / 13.0f;
    gfx_draw_line_smooth(s, x + a, cy - a * 0.55f, x + 0.6f, cy + a * 0.42f, line, color);
    gfx_draw_line_smooth(s, x + 0.6f, cy + a * 0.42f, x + a, cy + a * 0.42f, line, color);
    return size * 0.75f;
}

static void draw_icon(struct gfx_surface *s, const char *name, size_t len, float cx, float cy,
                      float size, uint32_t color)
{
#define IS(n) (len == sizeof(n) - 1 && memcmp(name, n, len) == 0)
    float a = size * 0.42f;
    if (IS("LEFT")) {
        fill_triangle(s, cx + a * 0.55f, cy - a, cx - a * 0.75f, cy, cx + a * 0.55f, cy + a,
                      color);
    } else if (IS("RIGHT")) {
        fill_triangle(s, cx - a * 0.55f, cy - a, cx + a * 0.75f, cy, cx - a * 0.55f, cy + a,
                      color);
    } else if (IS("BACK")) {
        kc_draw_backspace(s, cx, cy, size, color);
    } else if (IS("MTRX")) {
        float h = size * 0.95f, w = size * 1.15f, lw = size / 14.0f;
        if (lw < 1.1f)
            lw = 1.1f;
        float x0 = cx - w / 2, y0 = cy - h / 2;
        gfx_draw_line_smooth(s, x0 + 3, y0, x0, y0, lw, color);
        gfx_draw_line_smooth(s, x0, y0, x0, y0 + h, lw, color);
        gfx_draw_line_smooth(s, x0, y0 + h, x0 + 3, y0 + h, lw, color);
        gfx_draw_line_smooth(s, x0 + w - 3, y0, x0 + w, y0, lw, color);
        gfx_draw_line_smooth(s, x0 + w, y0, x0 + w, y0 + h, lw, color);
        gfx_draw_line_smooth(s, x0 + w, y0 + h, x0 + w - 3, y0 + h, lw, color);
        float cell = size * 0.26f;
        for (int i = 0; i < 2; i++)
            for (int j = 0; j < 2; j++) {
                struct gfx_rect r = gfx_rect_make((int32_t)(cx - cell - 1.5f + (float)j * (cell + 3)),
                                                  (int32_t)(cy - cell - 1.5f + (float)i * (cell + 3)),
                                                  (int32_t)cell, (int32_t)cell);
                gfx_draw_round_rect(s, r, 1, 1, color);
            }
    } else if (IS("ANG")) {
        draw_angle(s, cx - size * 0.375f, cy, size, color);
    } else if (IS("REC")) {
        /* a recurring decimal: 123 with a bar over it */
        const struct gfx_font *f = kcalc_sans_pick((int32_t)size);
        int32_t w = gfx_text_width(f, "123");
        int32_t x = (int32_t)(cx - (float)w / 2), y = (int32_t)(cy - (float)f->line_height / 2);
        gfx_draw_text(s, f, x, y, "123", color);
        float bar = (float)y + (float)f->ascent - (float)f->size * 0.78f;
        gfx_draw_line_smooth(s, (float)x, bar, (float)(x + w), bar, 1.0f, color);
    }
#undef IS
}

static float icon_width(const char *name, size_t len, float size)
{
    if (len == 3 && memcmp(name, "ANG", 3) == 0)
        return size * 0.75f;
    if (len == 3 && memcmp(name, "REC", 3) == 0)
        return (float)gfx_text_width(kcalc_sans_pick((int32_t)size), "123");
    return size * 1.2f;
}

/* ------------------------------------------------------ text with ∠ -- */

#define ANGLE_UTF8 "\xE2\x88\xA0"

int32_t kc_text_width(const struct gfx_font *f, const char *text, size_t len)
{
    int32_t w = 0;
    size_t start = 0;
    for (size_t i = 0; i + 3 <= len; i++)
        if (memcmp(text + i, ANGLE_UTF8, 3) == 0) {
            w += gfx_text_width_n(f, text + start, i - start) + (int32_t)((float)f->size * 0.75f);
            start = i + 3;
            i += 2;
        }
    return w + gfx_text_width_n(f, text + start, len - start);
}

int32_t kc_text_draw(struct gfx_surface *s, const struct gfx_font *f, int32_t x, int32_t y,
                     const char *text, size_t len, uint32_t color)
{
    size_t start = 0;
    float cy = (float)y + (float)f->ascent - (float)f->size * 0.36f;
    for (size_t i = 0; i + 3 <= len; i++)
        if (memcmp(text + i, ANGLE_UTF8, 3) == 0) {
            x = gfx_draw_text_n(s, f, x, y, text + start, i - start, color);
            x += (int32_t)draw_angle(s, (float)x, cy, (float)f->size, color);
            start = i + 3;
            i += 2;
        }
    return gfx_draw_text_n(s, f, x, y, text + start, len - start, color);
}

/* ------------------------------------------------------------- labels -- */

/* One part of a label: plain text, ^{sup}, _{sub} or {ICON}. */
struct part {
    char kind;                          /* 't', '^', '_', 'i' */
    const char *text;
    size_t len;
};

static const char *next_part(const char *p, struct part *out)
{
    if ((p[0] == '^' || p[0] == '_') && p[1] == '{') {
        const char *end = strchr(p + 2, '}');
        if (end != NULL) {
            *out = (struct part){ p[0], p + 2, (size_t)(end - p - 2) };
            return end + 1;
        }
    }
    if (p[0] == '{') {
        const char *end = strchr(p + 1, '}');
        if (end != NULL) {
            *out = (struct part){ 'i', p + 1, (size_t)(end - p - 1) };
            return end + 1;
        }
    }
    const char *q = p;
    while (*q != '\0' && !((q[0] == '^' || q[0] == '_') && q[1] == '{') && q[0] != '{')
        q++;
    if (q == p)
        q = p + 1;
    *out = (struct part){ 't', p, (size_t)(q - p) };
    return q;
}

static const struct gfx_font *label_font(int32_t size, bool bold)
{
    /* digits and letters only in bold (the digit keys): the shared font */
    if (bold)
        return gfx_font_get(GFX_FONT_SANS_BOLD, size);
    return kcalc_sans_pick(size);
}

static int32_t small_size(int32_t size)
{
    int32_t s = size * 72 / 100;
    return s < 11 ? 11 : s;
}

int32_t kc_label_width(const char *label, int32_t size)
{
    float w = 0;
    struct part pt;
    for (const char *p = label; *p != '\0';) {
        p = next_part(p, &pt);
        if (pt.kind == 'i')
            w += icon_width(pt.text, pt.len, (float)size);
        else if (pt.kind == 't')
            w += (float)gfx_text_width_n(kcalc_sans_pick(size), pt.text, pt.len);
        else
            w += (float)gfx_text_width_n(kcalc_sans_pick(small_size(size)), pt.text, pt.len) + 0.5f;
    }
    return (int32_t)(w + 0.5f);
}

void kc_label_draw(struct gfx_surface *s, const char *label, int32_t size, float cx, float cy,
                   uint32_t color, bool bold)
{
    const struct gfx_font *main = label_font(size, bold);
    if (bold) {
        /* a digit key: plain text in the shared bold font */
        int32_t w = gfx_text_width(main, label);
        gfx_draw_text(s, main, (int32_t)(cx - (float)w / 2.0f + 0.5f),
                      (int32_t)(cy - (float)main->line_height / 2.0f + 0.5f), label, color);
        return;
    }
    const struct gfx_font *small = kcalc_sans_pick(small_size(size));
    float x = cx - (float)kc_label_width(label, size) / 2.0f;
    struct part pt;
    for (const char *p = label; *p != '\0';) {
        p = next_part(p, &pt);
        if (pt.kind == 'i') {
            float w = icon_width(pt.text, pt.len, (float)size);
            draw_icon(s, pt.text, pt.len, x + w / 2.0f, cy, (float)size, color);
            x += w;
        } else if (pt.kind == 't') {
            int32_t y = (int32_t)(cy - (float)main->line_height / 2.0f + 0.5f);
            x = (float)gfx_draw_text_n(s, main, (int32_t)(x + 0.5f), y, pt.text, pt.len, color);
        } else {
            float dy = pt.kind == '^' ? -(float)size * 0.40f : (float)size * 0.26f;
            int32_t y = (int32_t)(cy + dy - (float)small->line_height / 2.0f + 0.5f);
            x = (float)gfx_draw_text_n(s, small, (int32_t)(x + 0.5f), y, pt.text, pt.len, color) + 0.5f;
        }
    }
}

const struct gfx_font *kcalc_sans_pick(int32_t pixels)
{
    static const struct gfx_font *const sizes[] = {
        &kcalc_sans_11, &kcalc_sans_13, &kcalc_sans_15, &kcalc_sans_17,
        &kcalc_sans_19, &kcalc_sans_22, &kcalc_sans_26, &kcalc_sans_30,
    };
    const struct gfx_font *best = sizes[0];
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        if (sizes[i]->size <= pixels)
            best = sizes[i];
    return best;
}

/* ------------------------------------------------------------ header -- */

static void paint_header_button(void *user, struct gfx_surface *s, struct gfx_rect r,
                                const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    bool clock = user != NULL;
    if (state & KUI_ST_HOT)
        gfx_fill_round_rect(s, r, 4 * (int32_t)scale / 100,
                            theme->color[(state & KUI_ST_PRESSED) ? KUI_C_PRESSED : KUI_C_HOVER]);
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float k = (float)scale / 100.0f;
    uint32_t color = theme->color[KUI_C_TEXT_2];
    if (clock)
        kc_draw_clock(s, cx, cy, 7.0f * k, color);
    else
        kc_draw_dots(s, cx, cy, k, color);
}

void kc_header(kui_ui *ui, const struct kc_app *a, bool history_button)
{
    static const char *const names[2] = { "Basic", "Scientific" };
    kui_row(ui, KUI_KEY("header"), .width = KUI_GROW, .height = KUI_FIXED(KC_HEADER_H),
            .pad = { .left = KC_MARGIN, .top = 4, .right = KC_MARGIN }, .gap = 4,
            .align_y = KUI_CENTER) {
        kui_dropdown(ui, names[a->view], KUI_KEY("view"), .height = KUI_FIXED(30),
                     .min_width = 140, .msg = MSG_VIEW_OPEN, .checked = a->layer == L_VIEWS,
                     .name = "View", .tooltip = "Basic or Scientific");
        kui_box(ui, .width = KUI_GROW);
        if (history_button) {
            static const struct kui_painter clock = { .paint_state = paint_header_button,
                                                      .user = (void *)1 };
            kui_custom(ui, KUI_KEY("history-button"), .width = KUI_FIXED(30),
                       .height = KUI_FIXED(30), .painter = &clock, .msg = MSG_HISTORY_BUTTON,
                       .flags = KUI_FOCUSABLE, .name = "History", .tooltip = "History (Ctrl+H)");
        }
        static const struct kui_painter more = { .paint_state = paint_header_button };
        kui_custom(ui, KUI_KEY("more"), .width = KUI_FIXED(30), .height = KUI_FIXED(30),
                   .painter = &more, .msg = MSG_MORE, .flags = KUI_FOCUSABLE,
                   .name = "More options", .tooltip = "Settings and more");
        if (a->standalone)                  /* no desktop, no title bar */
            kui_button(ui, "Close", KUI_KEY("close"), .variant = KUI_BUTTON_FLAT,
                       .msg = MSG_CLOSE, .name = "Close KCalculator");
    }
}
