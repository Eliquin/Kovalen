/*
 * ui.c - the System Monitor's drawing pieces: fonts, status colours,
 * sparklines, the history graph and the icons. The look is the shared
 * one (look/look.h), the layout the Task Manager's: a dark rail on the
 * left, the page panel with a rounded corner. Icons are drawn from
 * shapes on a 16-unit design, scaled to `size`.
 */
#include "sysmon.h"

struct fonts fonts;

void ui_init(void)
{
    fonts.small = gfx_font_get(GFX_FONT_SANS, 11);
    fonts.normal = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    fonts.medium = gfx_font_get(GFX_FONT_SANS_BOLD, 16);
    fonts.title = gfx_font_get(GFX_FONT_SANS_BOLD, 20);
    fonts.mono = gfx_font_get(GFX_FONT_MONO, 13);
}

uint32_t status_color(enum status s)
{
    switch (s) {
    case STATUS_OK:   return LOOK_GOOD;
    case STATUS_WARN: return LOOK_WARNING;
    case STATUS_BAD:  return LOOK_DANGER;
    default:          return COLOR_NONE;
    }
}

uint32_t severity_color(enum severity s)
{
    switch (s) {
    case SEV_OK:        return LOOK_GOOD;
    case SEV_INFO:      return LOOK_ACCENT;
    case SEV_ATTENTION: return LOOK_WARNING;
    case SEV_PROBLEM:   return LOOK_DANGER;
    default:            return COLOR_NONE;
    }
}

void draw_status_dot(struct gfx_surface *s, int32_t cx, int32_t cy, enum status st)
{
    gfx_fill_circle(s, (float)cx + 0.5f, (float)cy + 0.5f, 4.5f, status_color(st));
}

/* The lowest and highest valid value. */
static bool value_span(const int64_t *v, uint32_t n, int64_t *lo, int64_t *hi)
{
    bool any = false;
    for (uint32_t i = 0; i < n; i++) {
        if (v[i] == VALUE_INVALID)
            continue;
        if (!any || v[i] < *lo) *lo = v[i];
        if (!any || v[i] > *hi) *hi = v[i];
        any = true;
    }
    return any;
}

static float y_of(int64_t v, int64_t lo, int64_t hi, struct gfx_rect r)
{
    if (hi <= lo)
        return (float)r.y + (float)r.h / 2.0f;
    double t = (double)(v - lo) / (double)(hi - lo);
    return (float)(r.y + r.h - 1) - (float)t * (float)(r.h - 2) + 0.5f;
}

void draw_sparkline(struct gfx_surface *s, struct gfx_rect r, const int64_t *values,
                    uint32_t count, uint32_t color)
{
    int64_t lo = 0, hi = 0;
    if (count < 2 || r.w < 8 || !value_span(values, count, &lo, &hi))
        return;
    if (hi == lo) {
        lo -= 1000;
        hi += 1000;
    }
    float step = (float)(r.w - 1) / (float)(SPARK_LENGTH - 1);
    float x0 = (float)(r.x + r.w) - 0.5f - step * (float)(count - 1);
    bool have = false;
    float px = 0, py = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (values[i] == VALUE_INVALID) {
            have = false;
            continue;
        }
        float x = x0 + step * (float)i, y = y_of(values[i], lo, hi, r);
        if (have)
            gfx_draw_line_smooth(s, px, py, x, y, 1.2f, color);
        px = x;
        py = y;
        have = true;
    }
}

void draw_history(struct gfx_surface *s, struct gfx_rect r, const int64_t *values,
                  uint32_t count, const struct range *range, enum unit u, uint32_t color)
{
    gfx_fill_rect(s, r, COLOR_GRAPH);
    gfx_draw_rect(s, r, 1, gfx_mix(COLOR_GRAPH, color, 0x70));
    struct gfx_rect in = gfx_rect_inset(r, 1);
    int64_t lo = 0, hi = 0;
    bool any = value_span(values, count, &lo, &hi);
    /* Show the limit too when it is near the data, so the eye sees how
     * close the value came. */
    if (range->flags & RANGE_HIGH) {
        if (!any) { lo = range->high; hi = range->high; any = true; }
        if (range->high > hi && range->high - hi <= (hi - lo) * 2 + 10000) hi = range->high;
    }
    if (range->flags & RANGE_LOW) {
        if (range->low < lo && lo - range->low <= (hi - lo) * 2 + 10000) lo = range->low;
    }
    if (!any) {
        gfx_draw_text_in(s, fonts.normal, in, "No readings yet", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    int64_t pad = (hi - lo) / 10;
    if (pad == 0) pad = 1000;
    lo -= pad;
    hi += pad;
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, in);
    /* Grid and labels: top and bottom value. */
    for (int k = 1; k < 4; k++)
        gfx_draw_hline(s, in.x, in.y + in.h * k / 4, in.w, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
    if (range->flags & RANGE_HIGH) {
        float y = y_of(range->high, lo, hi, in);
        if (y >= (float)in.y)
            gfx_fill_rect(s, gfx_rect_make(in.x, in.y, in.w, (int32_t)y - in.y),
                          gfx_rgba(0xE5, 0x4B, 0x4B, 0x22));
        gfx_draw_hline(s, in.x, (int32_t)y, in.w, gfx_rgba(0xE5, 0x4B, 0x4B, 0xA0));
    }
    if (range->flags & RANGE_LOW) {
        float y = y_of(range->low, lo, hi, in);
        if (y <= (float)(in.y + in.h))
            gfx_fill_rect(s, gfx_rect_make(in.x, (int32_t)y, in.w, in.y + in.h - (int32_t)y),
                          gfx_rgba(0xE5, 0x4B, 0x4B, 0x22));
        gfx_draw_hline(s, in.x, (int32_t)y, in.w, gfx_rgba(0xE5, 0x4B, 0x4B, 0xA0));
    }
    float step = (float)(in.w - 1) / (float)(RING_LENGTH - 1);
    float x0 = (float)(in.x + in.w) - 0.5f - step * (float)(count > 0 ? count - 1 : 0);
    bool have = false;
    float px = 0, py = 0;
    uint32_t fill = gfx_with_alpha(color, 0x40);
    for (uint32_t i = 0; i < count; i++) {
        if (values[i] == VALUE_INVALID) {
            have = false;
            continue;
        }
        float x = x0 + step * (float)i, y = y_of(values[i], lo, hi, in);
        if (have) {
            for (int32_t cx = (int32_t)px; cx < (int32_t)x; cx++) {
                float t = (x > px) ? ((float)cx - px) / (x - px) : 0.0f;
                int32_t top = (int32_t)(py + (y - py) * t + 0.5f);
                gfx_fill_rect(s, gfx_rect_make(cx, top, 1, in.y + in.h - top), fill);
            }
            gfx_draw_line_smooth(s, px, py, x, y, 1.5f, color);
        }
        px = x;
        py = y;
        have = true;
    }
    s->clip = saved;
    char a[40], b[40];
    format_value(u, hi - pad, a, sizeof a);
    format_value(u, lo + pad, b, sizeof b);
    gfx_draw_text(s, fonts.small, in.x + 6, in.y + 4, a, LOOK_TEXT_3);
    gfx_draw_text(s, fonts.small, in.x + 6, in.y + in.h - 18, b, LOOK_TEXT_3);
    char span[48];
    uint32_t seconds = count;           /* labelled by samples; the caller knows the rate */
    (void)seconds;
    snprintf(span, sizeof span, "last %u samples", count);
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(in.x, in.y + in.h - 18, in.w - 6, 16), span,
                     GFX_ALIGN_RIGHT, LOOK_TEXT_3);
}

/* -------------------------------------------------------------- icons -- */

#define SX(v) ((float)x + (float)(v) * (float)size / 16.0f)
#define SY(v) ((float)y + (float)(v) * (float)size / 16.0f)
#define LINE(x0, y0, x1, y1, w) \
    gfx_draw_line_smooth(s, SX(x0), SY(y0), SX(x1), SY(y1), (w), color)

void icon_page(struct gfx_surface *s, enum page p, int32_t x, int32_t y, int32_t size,
               uint32_t color)
{
    float k = (float)size / 16.0f;
    switch (p) {
    case PAGE_SUMMARY:                  /* a gauge */
        gfx_draw_circle(s, SX(8), SY(9), 6.5f * k, 1.3f, color);
        LINE(8, 9, 11.5f, 5.0f, 1.5f);
        gfx_fill_circle(s, SX(8), SY(9), 1.4f * k, color);
        break;
    case PAGE_SENSORS:                  /* a thermometer */
        gfx_draw_circle(s, SX(8), SY(12), 2.8f * k, 1.3f, color);
        LINE(6.6f, 9.8f, 6.6f, 2.5f, 1.2f);
        LINE(9.4f, 9.8f, 9.4f, 2.5f, 1.2f);
        LINE(6.6f, 2.5f, 9.4f, 2.5f, 1.2f);
        LINE(8, 11, 8, 6, 1.6f);
        break;
    case PAGE_DEVICES:                  /* a chip */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)SX(4), (int32_t)SY(4), (int32_t)(8 * k),
                                             (int32_t)(8 * k)), 2, 1, color);
        for (int i = 0; i < 3; i++) {
            float c = 5.5f + 2.5f * (float)i;
            LINE(c, 1.5f, c, 4, 1.1f);
            LINE(c, 12, c, 14.5f, 1.1f);
            LINE(1.5f, c, 4, c, 1.1f);
            LINE(12, c, 14.5f, c, 1.1f);
        }
        break;
    case PAGE_DIAGNOSTICS:              /* a shield with a check */
        LINE(8, 1.5f, 14, 4, 1.2f);
        LINE(8, 1.5f, 2, 4, 1.2f);
        LINE(2, 4, 3, 10, 1.2f);
        LINE(14, 4, 13, 10, 1.2f);
        LINE(3, 10, 8, 14.5f, 1.2f);
        LINE(13, 10, 8, 14.5f, 1.2f);
        LINE(5.2f, 8, 7.4f, 10.2f, 1.4f);
        LINE(7.4f, 10.2f, 11, 5.8f, 1.4f);
        break;
    case PAGE_EVENTS:                   /* a list with a clock */
        LINE(1.5f, 3.5f, 9, 3.5f, 1.2f);
        LINE(1.5f, 7.5f, 7, 7.5f, 1.2f);
        LINE(1.5f, 11.5f, 6, 11.5f, 1.2f);
        gfx_draw_circle(s, SX(11.5f), SY(10.5f), 3.8f * k, 1.2f, color);
        LINE(11.5f, 10.5f, 11.5f, 8.2f, 1.1f);
        LINE(11.5f, 10.5f, 13.2f, 10.5f, 1.1f);
        break;
    case PAGE_DRIVERS:                  /* a plug: two prongs, a body, a cord */
        LINE(6, 1.5f, 6, 5, 1.4f);
        LINE(10, 1.5f, 10, 5, 1.4f);
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)SX(3.5f), (int32_t)SY(5), (int32_t)(9 * k),
                                             (int32_t)(5.5f * k)), 2, 1, color);
        LINE(8, 10.5f, 8, 12.5f, 1.3f);
        LINE(8, 12.5f, 11.5f, 14.5f, 1.3f);
        break;
    case PAGE_SERVICES:                 /* a gear: eight teeth on a ring */
        gfx_draw_circle(s, SX(8), SY(8), 4.4f * k, 1.3f, color);
        gfx_fill_circle(s, SX(8), SY(8), 1.6f * k, color);
        LINE(8, 1.0f, 8, 3.4f, 1.8f);
        LINE(8, 12.6f, 8, 15.0f, 1.8f);
        LINE(1.0f, 8, 3.4f, 8, 1.8f);
        LINE(12.6f, 8, 15.0f, 8, 1.8f);
        LINE(3.05f, 3.05f, 4.75f, 4.75f, 1.8f);
        LINE(11.25f, 11.25f, 12.95f, 12.95f, 1.8f);
        LINE(12.95f, 3.05f, 11.25f, 4.75f, 1.8f);
        LINE(4.75f, 11.25f, 3.05f, 12.95f, 1.8f);
        break;
    case PAGE_THERMAL:                  /* a flame */
        LINE(8, 1.5f, 12, 7.5f, 1.3f);
        LINE(12, 7.5f, 12.5f, 10.5f, 1.3f);
        LINE(12.5f, 10.5f, 8, 14.5f, 1.3f);
        LINE(8, 14.5f, 3.5f, 10.5f, 1.3f);
        LINE(3.5f, 10.5f, 4.5f, 6.5f, 1.3f);
        LINE(4.5f, 6.5f, 6.5f, 8.5f, 1.3f);
        LINE(6.5f, 8.5f, 8, 1.5f, 1.3f);
        gfx_fill_circle(s, SX(8), SY(11), 1.6f * k, color);
        break;
    case PAGE_POWER:                    /* a battery with a bolt */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)SX(1.5f), (int32_t)SY(4.5f),
                                             (int32_t)(11.5f * k), (int32_t)(7.5f * k)), 2, 1,
                            color);
        LINE(14.2f, 6.8f, 14.2f, 9.6f, 1.6f);
        LINE(8.2f, 5.6f, 5.8f, 8.4f, 1.3f);
        LINE(5.8f, 8.4f, 8.2f, 8.4f, 1.3f);
        LINE(8.2f, 8.4f, 5.8f, 11.0f, 1.3f);
        break;
    case PAGE_FIRMWARE:                 /* a document with code brackets */
        LINE(3, 1.5f, 10, 1.5f, 1.2f);
        LINE(10, 1.5f, 13, 4.5f, 1.2f);
        LINE(13, 4.5f, 13, 14.5f, 1.2f);
        LINE(13, 14.5f, 3, 14.5f, 1.2f);
        LINE(3, 14.5f, 3, 1.5f, 1.2f);
        LINE(7, 7, 5.2f, 9, 1.2f);
        LINE(5.2f, 9, 7, 11, 1.2f);
        LINE(9, 7, 10.8f, 9, 1.2f);
        LINE(10.8f, 9, 9, 11, 1.2f);
        break;
    case PAGE_COUNT:
        break;
    }
}

void icon_menu(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    for (int i = 0; i < 3; i++)
        LINE(1.5f, 3.5f + 4.5f * (float)i, 14.5f, 3.5f + 4.5f * (float)i, 1.2f);
}

void icon_search(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    gfx_draw_circle(s, SX(6.5f), SY(6.5f), (float)size * 5.0f / 16.0f, 1.3f, color);
    LINE(10.2f, 10.2f, 14.8f, 14.8f, 1.5f);
}

#undef SX
#undef SY
#undef LINE

void icon_chevron_right(struct gfx_surface *s, int32_t x, int32_t y, bool open, uint32_t color)
{
    float cx = (float)x + 0.5f, cy = (float)y + 0.5f;
    if (open) {
        gfx_draw_line_smooth(s, cx - 4, cy - 2, cx, cy + 2, 1.3f, color);
        gfx_draw_line_smooth(s, cx, cy + 2, cx + 4, cy - 2, 1.3f, color);
    } else {
        gfx_draw_line_smooth(s, cx - 2, cy - 4, cx + 2, cy, 1.3f, color);
        gfx_draw_line_smooth(s, cx + 2, cy, cx - 2, cy + 4, 1.3f, color);
    }
}

void fill_top_left_rounded(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                           uint32_t fill, uint32_t stroke)
{
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, r);
    struct gfx_rect big = gfx_rect_make(r.x, r.y, r.w + radius + 2, r.h + radius + 2);
    gfx_fill_round_rect(s, big, radius, fill);
    if (stroke != 0)
        gfx_draw_round_rect(s, big, radius, 1, stroke);
    s->clip = saved;
}

bool scroll_by(int64_t *scroll, int64_t delta, int64_t total, int64_t visible)
{
    int64_t max = total > visible ? total - visible : 0;
    int64_t v = *scroll + delta;
    if (v > max) v = max;
    if (v < 0) v = 0;
    if (v == *scroll)
        return false;
    *scroll = v;
    return true;
}

int32_t text_height(const struct gfx_font *font, int32_t width, const char *text)
{
    size_t length = strlen(text), at = 0;
    int32_t lines = 0;
    if (width < 8)
        width = 8;
    while (at < length) {
        size_t next = at;
        gfx_text_line(font, text + at, length - at, width, &next);
        lines++;
        at += next > 0 ? next : 1;
    }
    return (lines > 0 ? lines : 1) * font->line_height;
}

void draw_key_value(struct gfx_surface *s, int32_t x, int32_t y, int32_t label_w, int32_t w,
                    const char *label, const char *value, uint32_t value_color)
{
    gfx_draw_text_fit(s, fonts.normal, x, y, label, label_w - 8, LOOK_TEXT_3);
    gfx_draw_text_fit(s, fonts.normal, x + label_w, y, value, w - label_w, value_color);
}

bool page_scroll_pointer(int64_t *scroll, int64_t total, const struct layout *l,
                         const struct input_event *e)
{
    if (e->wheel == 0 || !gfx_rect_contains(l->body, e->x, e->y))
        return false;
    return scroll_by(scroll, -(int64_t)e->wheel * 48, total, l->body.h);
}
