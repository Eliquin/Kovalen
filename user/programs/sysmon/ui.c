/*
 * ui.c - the System Monitor's drawn pieces, as kui painters: the
 * sparklines, the history graphs, the verdict and finding marks, and the
 * pages' icons for the rail.
 *
 * Painters draw in pixels at the window's scale, with the theme's
 * colours and fonts (kui_theme_color, kui_theme_font), so a light theme,
 * another accent, a larger text size or 150 % follow without anything
 * here knowing. Each painter's struct carries what it draws and a
 * version (the snapshot's sequence number): kui draws it again only when
 * the version or the element changes.
 *
 * THE DATA a painter points at belongs to the held snapshot (sparklines)
 * or is copied at paint time under the sampler's lock (histories,
 * sensor_history): the window is described again after every new
 * snapshot, before anything is drawn, so a painter never reads a
 * snapshot the sampler is writing.
 */
#include "sysmon.h"

/* ------------------------------------------------------------ colours -- */

enum kui_color_token status_token(enum status s)
{
    switch (s) {
    case STATUS_OK:   return KUI_C_GOOD;
    case STATUS_WARN: return KUI_C_WARNING;
    case STATUS_BAD:  return KUI_C_DANGER;
    default:          return KUI_C_DISABLED;
    }
}

enum kui_color_token severity_token(enum severity s)
{
    switch (s) {
    case SEV_OK:        return KUI_C_GOOD;
    case SEV_INFO:      return KUI_C_ACCENT;
    case SEV_ATTENTION: return KUI_C_WARNING;
    case SEV_PROBLEM:   return KUI_C_DANGER;
    default:            return KUI_C_DISABLED;
    }
}

enum kui_color_token verdict_token(enum verdict v)
{
    return v == VERDICT_PROBLEM ? KUI_C_DANGER : v == VERDICT_ATTENTION ? KUI_C_WARNING
                                                                       : KUI_C_GOOD;
}

/* ------------------------------------------------------------- graphs -- */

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

static float px(float points, uint32_t scale)
{
    return points * (float)scale / 100.0f;
}

static void paint_spark(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale)
{
    const struct spark_paint *p = user;
    const int64_t *values = p->values;
    uint32_t count = p->count;
    int64_t lo = 0, hi = 0;
    if (values == NULL || count < 2 || r.w < 8 || !value_span(values, count, &lo, &hi))
        return;
    if (hi == lo) {
        lo -= 1000;
        hi += 1000;
    }
    uint32_t color = kui_theme_color(theme, p->color);
    /* The newest at the right edge; a minute is the whole width. */
    float step = (float)(r.w - 1) / (float)(SPARK_LENGTH - 1);
    float x0 = (float)(r.x + r.w) - 0.5f - step * (float)(count - 1);
    bool have = false;
    float lx = 0, ly = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (values[i] == VALUE_INVALID) {
            have = false;
            continue;
        }
        float x = x0 + step * (float)i, y = y_of(values[i], lo, hi, r);
        if (have)
            gfx_draw_line_smooth(s, lx, ly, x, y, px(1.2f, scale), color);
        lx = x;
        ly = y;
        have = true;
    }
}

void spark_painter(struct spark_paint *p, const int64_t *values, uint32_t count,
                   enum kui_color_token color, uint64_t version)
{
    p->values = values;
    p->count = count > SPARK_LENGTH ? SPARK_LENGTH : count;
    p->color = color;
    p->painter = (struct kui_painter){ .paint = paint_spark, .user = p, .version = version };
}

/* A sensor's history (RING_LENGTH values at most, oldest first) with its
 * range as red bands, the top and bottom values and how many samples.
 * High contrast (TK9, K582): the ground and grid are tokens anyway (black
 * and white there); the edge is the theme's solid CARD_BORDER instead of
 * a mix of the ground and the series, and the see-through fills (under
 * the line, the range's band) are left out - the series' line and the
 * range's edge, in their colours (content), stay. */
static void paint_history(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *theme, uint32_t scale)
{
    const struct history_paint *p = user;
    static int64_t values[RING_LENGTH];         /* the UI thread's only */
    uint32_t count = sensor_history(p->key, values, RING_LENGTH);
    uint32_t color = kui_theme_color(theme, p->color);
    uint32_t ground = kui_theme_color(theme, KUI_C_EDITOR);
    uint32_t danger = kui_theme_color(theme, KUI_C_DANGER);
    uint32_t muted = kui_theme_color(theme, KUI_C_TEXT_3);
    const struct gfx_font *small = kui_theme_font(theme, KUI_F_CAPTION, scale);
    bool contrast = kui_theme_is_high_contrast(theme);
    gfx_fill_rect(s, r, ground);
    gfx_draw_rect(s, r, 1, contrast ? kui_theme_color(theme, KUI_C_CARD_BORDER)
                                    : gfx_mix(ground, color, 0x70));
    struct gfx_rect in = gfx_rect_inset(r, 1);
    const struct range *range = &p->range;
    int64_t lo = 0, hi = 0;
    bool any = value_span(values, count, &lo, &hi);
    /* Show the limit too when it is near the data, so the eye sees how
     * close the value came. */
    if (range->flags & RANGE_HIGH) {
        if (!any) { lo = range->high; hi = range->high; any = true; }
        if (range->high > hi && range->high - hi <= (hi - lo) * 2 + 10000) hi = range->high;
    }
    if ((range->flags & RANGE_LOW) && range->low < lo && lo - range->low <= (hi - lo) * 2 + 10000)
        lo = range->low;
    if (!any || count == 0) {
        gfx_draw_text_in(s, small, in, "No readings yet", GFX_ALIGN_CENTER, muted);
        return;
    }
    int64_t pad;
    if (p->zero_top > 0) {
        /* From 0 to the known top (K380): a 1.5 W wobble on a 12 W draw
         * looks like the eighth it is, not like the whole height. */
        lo = 0;
        if (hi < p->zero_top)
            hi = p->zero_top;
        pad = 0;
    } else {
        pad = (hi - lo) / 10;
        if (pad == 0) pad = 1000;
        lo -= pad;
        hi += pad;
    }
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, in);
    uint32_t grid = kui_theme_color(theme, KUI_C_GRID_LINE);
    for (int k = 1; k < 4; k++)
        gfx_draw_hline(s, in.x, in.y + in.h * k / 4, in.w, grid);
    uint32_t band = contrast ? 0 : gfx_with_alpha(danger, 0x22);
    uint32_t edge = contrast ? danger : gfx_with_alpha(danger, 0xA0);
    if (range->flags & RANGE_HIGH) {
        float y = y_of(range->high, lo, hi, in);
        if (y >= (float)in.y && band != 0)
            gfx_fill_rect(s, gfx_rect_make(in.x, in.y, in.w, (int32_t)y - in.y), band);
        gfx_draw_hline(s, in.x, (int32_t)y, in.w, edge);
    }
    if (range->flags & RANGE_LOW) {
        float y = y_of(range->low, lo, hi, in);
        if (y <= (float)(in.y + in.h) && band != 0)
            gfx_fill_rect(s, gfx_rect_make(in.x, (int32_t)y, in.w, in.y + in.h - (int32_t)y),
                          band);
        gfx_draw_hline(s, in.x, (int32_t)y, in.w, edge);
    }
    float step = (float)(in.w - 1) / (float)(RING_LENGTH - 1);
    float x0 = (float)(in.x + in.w) - 0.5f - step * (float)(count - 1);
    bool have = false;
    float lx = 0, ly = 0;
    uint32_t fill = contrast ? 0 : gfx_with_alpha(color, 0x40);
    for (uint32_t i = 0; i < count; i++) {
        if (values[i] == VALUE_INVALID) {
            have = false;
            continue;
        }
        float x = x0 + step * (float)i, y = y_of(values[i], lo, hi, in);
        if (have) {
            for (int32_t cx = (int32_t)lx; fill != 0 && cx < (int32_t)x; cx++) {
                float t = x > lx ? ((float)cx - lx) / (x - lx) : 0.0f;
                int32_t top = (int32_t)(ly + (y - ly) * t + 0.5f);
                gfx_fill_rect(s, gfx_rect_make(cx, top, 1, in.y + in.h - top), fill);
            }
            gfx_draw_line_smooth(s, lx, ly, x, y, px(1.5f, scale), color);
        }
        lx = x;
        ly = y;
        have = true;
    }
    s->clip = saved;
    char a[40], b[40], span[48];
    format_value(p->unit, hi - pad, a, sizeof a);
    format_value(p->unit, lo + pad, b, sizeof b);
    int32_t m = kui_scaled(6, scale), line = small->line_height;
    gfx_draw_text(s, small, in.x + m, in.y + kui_scaled(4, scale), a, muted);
    gfx_draw_text(s, small, in.x + m, in.y + in.h - line - kui_scaled(4, scale), b, muted);
    snprintf(span, sizeof span, "last %u samples", count);
    gfx_draw_text_in(s, small, gfx_rect_make(in.x, in.y + in.h - line - kui_scaled(4, scale),
                                             in.w - m, line),
                     span, GFX_ALIGN_RIGHT, muted);
    /* How far back it goes, when there is room (the Sensors panel). */
    uint32_t readings = 0;
    for (uint32_t i = 0; i < count; i++)
        readings += values[i] != VALUE_INVALID;
    if (readings > 0 && in.w >= kui_scaled(320, scale) && app.snap != NULL) {
        uint64_t every = app.snap->interval_ms != 0 ? app.snap->interval_ms : 1000;
        uint64_t seconds = (uint64_t)count * every / 1000;
        snprintf(span, sizeof span, "%lu min %02lu s of history",
                 (unsigned long)(seconds / 60), (unsigned long)(seconds % 60));
        gfx_draw_text_in(s, small, gfx_rect_make(in.x, in.y + kui_scaled(4, scale), in.w - m,
                                                 line),
                         span, GFX_ALIGN_RIGHT, muted);
    }
}

void history_painter(struct history_paint *p, const char *key, const struct range *range,
                     enum unit u, enum kui_color_token color, uint64_t version)
{
    strlcpy(p->key, key, sizeof p->key);
    p->range = *range;
    p->unit = u;
    p->color = color;
    p->zero_top = 0;
    p->painter = (struct kui_painter){ .paint = paint_history, .user = p, .version = version };
}

/* -------------------------------------------------------------- marks -- */

/* A filled circle in the colour with a white check or exclamation mark
 * (the verdict), or a tinted circle with the sign in the colour (a
 * finding): today's marks, drawn to the rectangle's size. */
static void paint_mark(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    const struct mark_paint *p = user;
    bool verdict = p->kind < 10;
    enum kui_color_token token = verdict ? verdict_token((enum verdict)p->kind)
                                         : severity_token((enum severity)(p->kind - 10));
    uint32_t color = kui_theme_color(theme, token);
    float k = (float)(r.w < r.h ? r.w : r.h) / 32.0f;          /* a 32-unit design */
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    uint32_t ink = verdict ? kui_theme_color(theme, KUI_C_ON_ACCENT) : color;
    gfx_fill_circle(s, cx, cy, 16.0f * k, verdict ? color : gfx_with_alpha(color, 0x40));
    float w = (verdict ? 2.2f : 1.8f) * (float)scale / 100.0f;
    int sign = verdict ? (p->kind == VERDICT_HEALTHY ? 0 : 1)
                       : (p->kind - 10 == SEV_OK ? 0
                          : p->kind - 10 == SEV_PROBLEM || p->kind - 10 == SEV_ATTENTION ? 1
                          : p->kind - 10 == SEV_INFO ? 2 : 3);
    float d = verdict ? 1.0f : 0.62f;           /* a finding's sign is smaller */
    switch (sign) {
    case 0:                                     /* a check */
        gfx_draw_line_smooth(s, cx - 7.5f * k * d, cy + 0.5f * k * d, cx - 2 * k * d,
                             cy + 6 * k * d, w, ink);
        gfx_draw_line_smooth(s, cx - 2 * k * d, cy + 6 * k * d, cx + 8 * k * d, cy - 6 * k * d,
                             w, ink);
        break;
    case 1:                                     /* ! */
        gfx_draw_line_smooth(s, cx, cy - 9.5f * k * d, cx, cy + 2.5f * k * d, w * 1.1f, ink);
        gfx_fill_circle(s, cx, cy + 8 * k * d, 1.6f * k * (verdict ? 1.0f : 1.3f), ink);
        break;
    case 2:                                     /* i */
        gfx_fill_circle(s, cx, cy - 8 * k * d, 1.6f * k * 1.3f, ink);
        gfx_draw_line_smooth(s, cx, cy - 2.5f * k * d, cx, cy + 9 * k * d, w * 1.1f, ink);
        break;
    default:                                    /* - */
        gfx_draw_line_smooth(s, cx - 8 * k * d, cy, cx + 8 * k * d, cy, w * 1.1f, ink);
        break;
    }
}

void verdict_painter(struct mark_paint *p, enum verdict v)
{
    p->kind = (int)v;
    p->painter = (struct kui_painter){ .paint = paint_mark, .user = p, .version = (uint64_t)v };
}

void severity_painter(struct mark_paint *p, enum severity sev)
{
    p->kind = 10 + (int)sev;
    p->painter = (struct kui_painter){ .paint = paint_mark, .user = p,
                                       .version = 10 + (uint64_t)sev };
}

/* -------------------------------------------------------------- icons -- */

#define SX(v) ((float)x + (float)(v) * (float)size / 16.0f)
#define SY(v) ((float)y + (float)(v) * (float)size / 16.0f)
#define LINE(x0, y0, x1, y1, w) \
    gfx_draw_line_smooth(s, SX(x0), SY(y0), SX(x1), SY(y1), (w), color)

static void icon_page(struct gfx_surface *s, enum page p, int32_t x, int32_t y, int32_t size,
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

static void icon_menu(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    for (int i = 0; i < 3; i++)
        LINE(1.5f, 3.5f + 4.5f * (float)i, 14.5f, 3.5f + 4.5f * (float)i, 1.2f);
}

#undef SX
#undef SY
#undef LINE

/* Up to 300 %: 48 x 48 pixels each; white shapes the rail's template
 * tints with the text's colour (white on dark, black on light). */
#define ICON_MAX 48
static uint32_t icon_pixels[PAGE_COUNT + 1][ICON_MAX * ICON_MAX];
static struct gfx_surface icons[PAGE_COUNT + 1];
static uint32_t icons_scale;

void icons_draw(uint32_t scale)
{
    if (scale == 0)
        scale = 100;
    if (scale == icons_scale)
        return;
    int32_t size = (int32_t)(16 * scale / 100);
    if (size < 8)
        size = 8;
    if (size > ICON_MAX)
        size = ICON_MAX;
    icons_scale = scale;
    const uint32_t white = gfx_rgb(0xFF, 0xFF, 0xFF);
    for (int i = 0; i <= PAGE_COUNT; i++) {
        memset(icon_pixels[i], 0, sizeof icon_pixels[i]);
        gfx_surface_init(&icons[i], icon_pixels[i], size, size, size);
        if (i == PAGE_COUNT)
            icon_menu(&icons[i], 0, 0, size, white);
        else
            icon_page(&icons[i], (enum page)i, 0, 0, size, white);
    }
}

const struct gfx_surface *page_icon(enum page p)
{
    return p < PAGE_COUNT && icons_scale != 0 ? &icons[p] : NULL;
}

const struct gfx_surface *menu_icon(void)
{
    return icons_scale != 0 ? &icons[PAGE_COUNT] : NULL;
}
