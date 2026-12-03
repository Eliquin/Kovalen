/*
 * ui.c - the Task Manager's drawing pieces: fonts, the heat tint, vector
 * icons, buttons and the history graphs.
 *
 * The look follows Windows 11's Task Manager in its light theme: a quiet
 * grey "Mica" background, a lighter page panel with a rounded corner,
 * thin #E5E5E5 separators, the Windows blue as accent, and graphs drawn as
 * a line over a translucent fill on a faint grid. Everything is drawn
 * here from shapes - no picture files - so it scales to any size and
 * nothing can fail to load.
 *
 * Coordinates in the icon functions are given for a 16-pixel design and
 * scaled by size / 16, so the same icon works in the 16-pixel navigation
 * rail and anywhere else. The smooth-line calls take fractional
 * coordinates; x.5 is the CENTRE of a pixel, which is what makes a
 * one-pixel line crisp instead of a two-pixel blur.
 */
#include "taskmgr.h"

struct fonts fonts;

void ui_init(void)
{
    fonts.small = gfx_font_get(GFX_FONT_SANS, 11);
    fonts.normal = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    fonts.medium = gfx_font_get(GFX_FONT_SANS_BOLD, 16);
    fonts.title = gfx_font_get(GFX_FONT_SANS_BOLD, 20);
    fonts.large = gfx_font_get(GFX_FONT_SANS_BOLD, 28);
    fonts.value = gfx_font_get(GFX_FONT_SANS, 20);
}

/* --------------------------------------------------------------- heat -- */

uint32_t heat_color(uint32_t permille)
{
    /* Three stops, as Windows 11 tints busy cells: barely-there cream at
     * 0%, a clear yellow around 30%, a warm orange at 100%. Between stops
     * the colour is mixed linearly. */
    const uint32_t cool = gfx_rgb(0xFF, 0xF7, 0xDB);
    const uint32_t warm = gfx_rgb(0xFF, 0xE3, 0x8F);
    const uint32_t hot = gfx_rgb(0xFF, 0xA3, 0x4A);
    if (permille > PERMILLE_MAX)
        permille = PERMILLE_MAX;
    if (permille <= 300)
        return gfx_mix(cool, warm, permille * 255 / 300);
    return gfx_mix(warm, hot, (permille - 300) * 255 / 700);
}

/* -------------------------------------------------------------- icons -- */

/* Scale a 16-unit design coordinate to the icon's size, as a float. */
#define SX(v) ((float)x + (float)(v) * (float)size / 16.0f)
#define SY(v) ((float)y + (float)(v) * (float)size / 16.0f)
#define LINE(x0, y0, x1, y1, w) \
    gfx_draw_line_smooth(s, SX(x0), SY(y0), SX(x1), SY(y1), (w), color)

void icon_processes(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                    uint32_t color)
{
    /* Windows 11's Processes icon: four tiles, like an app list. */
    int32_t tile = size * 6 / 16, gap = size - 2 * tile - 2;
    if (gap < 1)
        gap = 1;
    for (int i = 0; i < 4; i++) {
        int32_t tx = x + 1 + (i % 2) * (tile + gap), ty = y + 1 + (i / 2) * (tile + gap);
        gfx_draw_round_rect(s, gfx_rect_make(tx, ty, tile, tile), 2, 1, color);
    }
}

void icon_performance(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                      uint32_t color)
{
    /* A heartbeat line. */
    static const float points[][2] = {
        { 0.5f, 9.0f }, { 4.0f, 9.0f }, { 6.0f, 3.0f }, { 9.0f, 14.0f },
        { 11.5f, 6.5f }, { 13.0f, 9.0f }, { 15.5f, 9.0f },
    };
    for (size_t i = 1; i < sizeof points / sizeof points[0]; i++)
        LINE(points[i - 1][0], points[i - 1][1], points[i][0], points[i][1], 1.3f);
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

void icon_end_task(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    /* A circle with a slash: "stop this". */
    gfx_draw_circle(s, SX(8.0f), SY(8.0f), (float)size * 6.5f / 16.0f, 1.3f, color);
    LINE(3.6f, 12.4f, 12.4f, 3.6f, 1.3f);
}

void icon_close(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    LINE(3.5f, 3.5f, 12.5f, 12.5f, 1.2f);
    LINE(12.5f, 3.5f, 3.5f, 12.5f, 1.2f);
}

void icon_app(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, bool system)
{
    /* A small window: coloured frame, white page, a title strip. Programs
     * from the boot image (/bin) are blue, others (from a disk) teal. */
    uint32_t top = system ? gfx_rgb(0x2B, 0x88, 0xD8) : gfx_rgb(0x1C, 0xA3, 0x8C);
    uint32_t bottom = system ? gfx_rgb(0x00, 0x5F, 0xB8) : gfx_rgb(0x0E, 0x7A, 0x69);
    struct gfx_rect r = gfx_rect_make(x + 1, y + 1, size - 2, size - 2);
    gfx_fill_round_rect(s, r, 3, bottom);
    gfx_fill_rect(s, gfx_rect_make(r.x + 1, r.y + 1, r.w - 2, r.h / 3), top);
    gfx_fill_rect(s, gfx_rect_make(r.x + 2, r.y + r.h / 3 + 1, r.w - 4, r.h - r.h / 3 - 3),
                  gfx_rgb(0xFF, 0xFF, 0xFF));
}

void icon_info(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, bool error)
{
    uint32_t color = gfx_rgb(0xFF, 0xFF, 0xFF);
    gfx_fill_circle(s, SX(8.0f), SY(8.0f), (float)size / 2.0f,
                    error ? COLOR_DANGER : COLOR_ACCENT);
    if (error) {                        /* "!" */
        LINE(8.0f, 4.0f, 8.0f, 9.0f, 1.6f);
        gfx_fill_circle(s, SX(8.0f), SY(11.8f), 1.0f, color);
    } else {                            /* "i" */
        gfx_fill_circle(s, SX(8.0f), SY(4.6f), 1.0f, color);
        LINE(8.0f, 7.2f, 8.0f, 12.0f, 1.6f);
    }
}

void icon_chevron(struct gfx_surface *s, int32_t cx, int32_t cy, bool up, uint32_t color)
{
    float x = (float)cx, y = (float)cy + 0.5f;
    float d = up ? -1.5f : 1.5f;
    gfx_draw_line_smooth(s, x - 4.0f, y - d, x, y + d, 1.1f, color);
    gfx_draw_line_smooth(s, x, y + d, x + 4.0f, y - d, 1.1f, color);
}

#undef SX
#undef SY
#undef LINE

/* ------------------------------------------------------------ buttons -- */

void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label,
                 enum button_style style, bool hover, bool enabled)
{
    uint32_t text = enabled ? COLOR_TEXT : COLOR_TEXT_DISABLED;
    switch (style) {
    case BUTTON_ACCENT:
        gfx_fill_round_rect(s, r, 4, !enabled ? gfx_rgb(0xBF, 0xBF, 0xBF)
                                    : hover ? gfx_rgb(0x19, 0x6E, 0xBF) : COLOR_ACCENT);
        text = gfx_rgb(0xFF, 0xFF, 0xFF);
        break;
    case BUTTON_STANDARD:
        gfx_fill_round_rect(s, r, 4, hover && enabled ? gfx_rgb(0xF6, 0xF6, 0xF6) : COLOR_CARD);
        gfx_draw_round_rect(s, r, 4, 1, COLOR_STROKE_STRONG);
        break;
    case BUTTON_FLAT:
        if (hover && enabled)
            gfx_fill_round_rect(s, r, 4, COLOR_HOVER);
        break;
    }
    if (label != NULL)
        gfx_draw_text_in(s, fonts.normal, r, label, GFX_ALIGN_CENTER, text);
}

/* -------------------------------------------------------------- panels -- */

void fill_top_left_rounded(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                           uint32_t fill, uint32_t stroke)
{
    /* Draw a rounded rectangle that sticks out past r on the right and at
     * the bottom, clipped to r: only its top-left corner stays visible
     * rounded - the shape of Windows 11's page panel. The outline is
     * extended one more pixel, so r's right and bottom edges show none. */
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, r);
    struct gfx_rect big = gfx_rect_make(r.x, r.y, r.w + radius + 2, r.h + radius + 2);
    gfx_fill_round_rect(s, big, radius, fill);
    if (stroke != 0)
        gfx_draw_round_rect(s, big, radius, 1, stroke);
    s->clip = saved;
}

/* -------------------------------------------------------------- graphs -- */

void draw_graph(struct gfx_surface *s, struct gfx_rect r, const struct ring *history,
                uint32_t color, bool grid, uint64_t phase)
{
    if (r.w < 4 || r.h < 4)
        return;
    const uint32_t white = gfx_rgb(0xFF, 0xFF, 0xFF);
    gfx_fill_rect(s, r, white);

    /* Everything inside the 1-pixel border. */
    struct gfx_rect inner = gfx_rect_inset(r, -1);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, inner);

    /* Pixels from one sample to the next: the 60 samples span the width. */
    float step = (float)(inner.w - 1) / (float)(HISTORY_LENGTH - 1);
    float right = (float)(inner.x + inner.w) - 0.5f;
    float bottom = (float)(inner.y + inner.h) - 0.5f;
    float height = (float)(inner.h - 1);

    if (grid) {
        /* A 10 x 10 grid; the vertical lines are 6 samples apart and move
         * left one step per sample, so the grid scrolls with the data. */
        uint32_t line = gfx_mix(white, color, 0x28);
        for (int k = 1; k < 10; k++)
            gfx_draw_hline(s, inner.x, inner.y + inner.h * k / 10, inner.w, line);
        float offset = (float)(phase % 6) * step;
        for (float gx = right - offset; gx >= (float)inner.x; gx -= 6.0f * step)
            gfx_draw_vline(s, (int32_t)gx, inner.y, inner.h, line);
    }

    uint32_t count = history->count;
    if (count >= 1) {
        uint32_t fill = gfx_with_alpha(color, 0x30);
        /* Where sample i is drawn: the newest at the right edge. */
        float prev_x = 0.0f, prev_y = 0.0f;
        for (uint32_t i = 0; i < count; i++) {
            float px = right - (float)(count - 1 - i) * step;
            float py = bottom - (float)ring_get(history, i) * height / (float)PERMILLE_MAX;
            if (i > 0) {
                /* Fill under the segment, one pixel column at a time, at
                 * the height of the line in that column. */
                int32_t x0 = (int32_t)prev_x, x1 = (int32_t)px;
                for (int32_t cx = x0; cx < x1; cx++) {
                    float t = (x1 > x0) ? ((float)cx - prev_x) / (px - prev_x) : 0.0f;
                    if (t < 0.0f)
                        t = 0.0f;
                    float cy = prev_y + (py - prev_y) * t;
                    int32_t top = (int32_t)(cy + 0.5f);
                    gfx_fill_rect(s, gfx_rect_make(cx, top, 1, inner.y + inner.h - top), fill);
                }
                gfx_draw_line_smooth(s, prev_x, prev_y, px, py, grid ? 1.5f : 1.2f, color);
            }
            prev_x = px;
            prev_y = py;
        }
        if (count == 1)                 /* a single sample: a dot */
            gfx_fill_circle(s, prev_x, prev_y, 1.5f, color);
    }

    s->clip = saved;
    gfx_draw_rect(s, r, 1, gfx_mix(white, color, grid ? 0xA0 : 0x80));
}
