/*
 * ui.c - the Task Manager's drawing pieces: fonts, the heat tint, the
 * memory bar's colours, vector icons, the history graphs and their
 * tooltips.
 *
 * The layout follows Windows 11's Task Manager; the look is the desktop's
 * dark, flat Pantheon one (look/look.h): a darker rail and top bar, the
 * page panel one step lighter with a rounded corner, faint separators,
 * the Kovalen blue as accent, and graphs drawn as a line over a
 * translucent fill on a faint grid, on a near-black ground. Everything
 * is drawn here from shapes - no picture files - so it scales to any
 * size and nothing can fail to load.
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
    /* Amber laid over the dark row, more opaque the busier the cell: a
     * trace at a few per cent, clearly warm around 30%, a strong orange at
     * 100%. Nothing at all for an idle cell, so a quiet list stays calm. */
    if (permille > PERMILLE_MAX)
        permille = PERMILLE_MAX;
    if (permille < 5)
        return 0;
    uint32_t alpha = permille <= 300 ? 0x18 + permille * (0x48 - 0x18) / 300
                                     : 0x48 + (permille - 300) * (0xA0 - 0x48) / 700;
    return gfx_rgba(0xF0, 0x96, 0x28, alpha);
}

/* -------------------------------------------------- memory parts -- */

uint32_t mem_part_color(enum mem_part part)
{
    /* Programs in the memory colour; the kernel's parts in blues and
     * greys (the system's own); the cache green (it is reusable: the
     * kernel can drop clean cached blocks when RAM runs short); free as
     * the graph's ground; reserved hatched-looking dark grey. */
    switch (part) {
    case MEM_PROGRAMS:     return COLOR_MEMORY;
    case MEM_SHARED:       return gfx_rgb(0xD0, 0x9C, 0xF0);
    case MEM_KERNEL_HEAP:  return gfx_rgb(0x2D, 0x7D, 0xD2);
    case MEM_PAGE_TABLES:  return gfx_rgb(0x5B, 0xA8, 0xF0);
    case MEM_KERNEL_OTHER: return gfx_rgb(0x8A, 0xA4, 0xC0);
    case MEM_FILE_CACHE:   return COLOR_DISK;
    case MEM_FREE:         return gfx_rgb(0x3A, 0x3A, 0x3A);
    case MEM_RESERVED:     return gfx_rgb(0x55, 0x55, 0x55);
    case MEM_PART_COUNT:   break;
    }
    return COLOR_TEXT_2;
}

const char *mem_part_name(enum mem_part part)
{
    switch (part) {
    case MEM_PROGRAMS:     return "Programs";
    case MEM_SHARED:       return "Shared memory";
    case MEM_KERNEL_HEAP:  return "Kernel heap";
    case MEM_PAGE_TABLES:  return "Page tables";
    case MEM_KERNEL_OTHER: return "Kernel, other";
    case MEM_FILE_CACHE:   return "Disk cache";
    case MEM_FREE:         return "Free";
    case MEM_RESERVED:     return "Reserved";
    case MEM_PART_COUNT:   break;
    }
    return "";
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

void icon_settings(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    /* A gear: a ring with six short teeth. */
    static const float teeth[6][2] = {
        { 0.0f, -1.0f }, { 0.866f, -0.5f }, { 0.866f, 0.5f },
        { 0.0f, 1.0f }, { -0.866f, 0.5f }, { -0.866f, -0.5f },
    };
    gfx_draw_circle(s, SX(8.0f), SY(8.0f), (float)size * 4.2f / 16.0f, 1.4f, color);
    gfx_draw_circle(s, SX(8.0f), SY(8.0f), (float)size * 1.6f / 16.0f, 1.2f, color);
    for (int i = 0; i < 6; i++)
        LINE(8.0f + teeth[i][0] * 4.6f, 8.0f + teeth[i][1] * 4.6f,
             8.0f + teeth[i][0] * 7.0f, 8.0f + teeth[i][1] * 7.0f, 1.8f);
}

void icon_services(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    /* Two small cogs side by side: things that run by themselves. */
    gfx_draw_circle(s, SX(5.5f), SY(10.0f), (float)size * 3.0f / 16.0f, 1.3f, color);
    gfx_draw_circle(s, SX(11.5f), SY(5.0f), (float)size * 2.4f / 16.0f, 1.3f, color);
    LINE(5.5f, 5.0f, 5.5f, 6.4f, 1.6f);
    LINE(5.5f, 13.6f, 5.5f, 15.0f, 1.6f);
    LINE(1.0f, 10.0f, 2.4f, 10.0f, 1.6f);
    LINE(8.6f, 10.0f, 10.0f, 10.0f, 1.6f);
    LINE(11.5f, 1.0f, 11.5f, 2.2f, 1.6f);
    LINE(14.5f, 5.0f, 15.5f, 5.0f, 1.6f);
}

void icon_startup(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color)
{
    /* A speedometer: a half circle with a needle - "starts with you". */
    static const float arc[][2] = {
        { 1.5f, 12.0f }, { 2.4f, 8.2f }, { 4.8f, 5.3f }, { 8.0f, 4.2f },
        { 11.2f, 5.3f }, { 13.6f, 8.2f }, { 14.5f, 12.0f },
    };
    for (size_t i = 1; i < sizeof arc / sizeof arc[0]; i++)
        LINE(arc[i - 1][0], arc[i - 1][1], arc[i][0], arc[i][1], 1.3f);
    LINE(8.0f, 12.0f, 11.5f, 7.5f, 1.5f);
    gfx_fill_circle(s, SX(8.0f), SY(12.0f), (float)size * 1.3f / 16.0f, color);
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
    /* A small window: coloured frame, light page, a title strip. Programs
     * from the boot image (/bin) are blue, others (from a disk) teal. */
    uint32_t top = system ? gfx_rgb(0x2B, 0x88, 0xD8) : gfx_rgb(0x1C, 0xA3, 0x8C);
    uint32_t bottom = system ? gfx_rgb(0x00, 0x5F, 0xB8) : gfx_rgb(0x0E, 0x7A, 0x69);
    struct gfx_rect r = gfx_rect_make(x + 1, y + 1, size - 2, size - 2);
    gfx_fill_round_rect(s, r, 3, bottom);
    gfx_fill_rect(s, gfx_rect_make(r.x + 1, r.y + 1, r.w - 2, r.h / 3), top);
    gfx_fill_rect(s, gfx_rect_make(r.x + 2, r.y + r.h / 3 + 1, r.w - 4, r.h - r.h / 3 - 3),
                  gfx_rgb(0xE8, 0xEC, 0xF0));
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

struct gfx_rect graph_inner(struct gfx_rect r)
{
    return gfx_rect_inset(r, -1);       /* inside the 1-pixel border */
}

/* Where sample i of `count` is drawn, and its height for `value`. */
static float sample_x(struct gfx_rect inner, uint32_t count, uint32_t i)
{
    float step = (float)(inner.w - 1) / (float)(HISTORY_LENGTH - 1);
    float right = (float)(inner.x + inner.w) - 0.5f;
    return right - (float)(count - 1 - i) * step;
}

static float sample_y(struct gfx_rect inner, uint64_t value, uint64_t scale)
{
    if (value > scale)
        value = scale;
    float bottom = (float)(inner.y + inner.h) - 0.5f;
    float height = (float)(inner.h - 1);
    /* Through a fraction in 1/65536ths: a 64-bit value can't be turned
     * into a float exactly, but the ratio can. */
    uint64_t fraction = scale > 0 ? (uint64_t)((value * 65536.0) / (double)scale) : 0;
    return bottom - (float)fraction * height / 65536.0f;
}

/* One series: an optional fill under it (one pixel column at a time, at
 * the line's height in that column), then the smooth line. */
static void draw_series(struct gfx_surface *s, struct gfx_rect inner, const struct ring *h,
                        uint32_t color, uint64_t scale, bool fill, float width)
{
    uint32_t count = h->count;
    if (count == 0)
        return;
    uint32_t fill_color = gfx_with_alpha(color, 0x48);
    float prev_x = 0.0f, prev_y = 0.0f;
    for (uint32_t i = 0; i < count; i++) {
        float px = sample_x(inner, count, i);
        float py = sample_y(inner, ring_get(h, i), scale);
        if (i > 0) {
            if (fill) {
                int32_t x0 = (int32_t)prev_x, x1 = (int32_t)px;
                for (int32_t cx = x0; cx < x1; cx++) {
                    float t = (x1 > x0) ? ((float)cx - prev_x) / (px - prev_x) : 0.0f;
                    if (t < 0.0f)
                        t = 0.0f;
                    float cy = prev_y + (py - prev_y) * t;
                    int32_t top = (int32_t)(cy + 0.5f);
                    gfx_fill_rect(s, gfx_rect_make(cx, top, 1, inner.y + inner.h - top),
                                  fill_color);
                }
            }
            gfx_draw_line_smooth(s, prev_x, prev_y, px, py, width, color);
        }
        prev_x = px;
        prev_y = py;
    }
    if (count == 1)                     /* a single sample: a dot */
        gfx_fill_circle(s, prev_x, prev_y, 1.5f, color);
}

void draw_graph(struct gfx_surface *s, struct gfx_rect r, const struct graph_series *series,
                size_t series_count, uint64_t scale, bool grid, uint64_t phase, int hover)
{
    if (r.w < 4 || r.h < 4 || series_count == 0)
        return;
    const uint32_t ground = COLOR_GRAPH;
    uint32_t color = series[0].color;
    gfx_fill_rect(s, r, ground);
    struct gfx_rect inner = graph_inner(r);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, inner);

    if (grid) {
        /* A 10 x 10 grid; the vertical lines are 6 samples apart and move
         * left one step per sample, so the grid scrolls with the data. */
        float step = (float)(inner.w - 1) / (float)(HISTORY_LENGTH - 1);
        float right = (float)(inner.x + inner.w) - 0.5f;
        uint32_t line = gfx_mix(ground, color, 0x30);
        for (int k = 1; k < 10; k++)
            gfx_draw_hline(s, inner.x, inner.y + inner.h * k / 10, inner.w, line);
        float offset = (float)(phase % 6) * step;
        for (float gx = right - offset; gx >= (float)inner.x; gx -= 6.0f * step)
            gfx_draw_vline(s, (int32_t)gx, inner.y, inner.h, line);
    }

    /* The second series (Send, Write) first, as a lighter line, so the
     * main one with its fill stays readable on top. */
    for (size_t k = series_count; k-- > 0;)
        draw_series(s, inner, series[k].history,
                    k == 0 ? series[k].color : gfx_mix(series[k].color, 0xFFFFFFFFu, 0x60),
                    scale, k == 0, grid ? 1.5f : 1.2f);

    /* The sample under the pointer: a guide line and a dot per series. */
    if (hover >= 0 && (uint32_t)hover < series[0].history->count) {
        uint32_t count = series[0].history->count;
        float hx = sample_x(inner, count, (uint32_t)hover);
        gfx_draw_vline(s, (int32_t)hx, inner.y, inner.h, gfx_rgba(0xFF, 0xFF, 0xFF, 0x70));
        for (size_t k = 0; k < series_count; k++) {
            const struct ring *h = series[k].history;
            if ((uint32_t)hover >= h->count)
                continue;
            float hy = sample_y(inner, ring_get(h, (uint32_t)hover), scale);
            gfx_fill_circle(s, hx, hy, 3.5f, gfx_rgb(0xFF, 0xFF, 0xFF));
            gfx_fill_circle(s, hx, hy, 2.2f, series[k].color);
        }
    }

    s->clip = saved;
    gfx_draw_rect(s, r, 1, gfx_mix(ground, color, grid ? 0x90 : 0x70));
}

void draw_tooltip(struct gfx_surface *s, struct gfx_rect bounds, int32_t x, int32_t y,
                  const char *const *lines, size_t count)
{
    if (count == 0)
        return;
    if (count > 4)
        count = 4;
    int32_t w = 0;
    for (size_t i = 0; i < count; i++) {
        int32_t lw = gfx_text_width(i == 0 ? fonts.bold : fonts.normal, lines[i]);
        if (lw > w)
            w = lw;
    }
    w += 20;
    int32_t h = (int32_t)count * 18 + 12;
    /* Beside the pointer, flipped to the other side near an edge. */
    int32_t tx = x + 16, ty = y + 16;
    if (tx + w > bounds.x + bounds.w)
        tx = x - 12 - w;
    if (ty + h > bounds.y + bounds.h)
        ty = y - 8 - h;
    if (tx < bounds.x)
        tx = bounds.x;
    if (ty < bounds.y)
        ty = bounds.y;
    struct gfx_rect r = gfx_rect_make(tx, ty, w, h);
    look_flyout(s, r, 6);
    for (size_t i = 0; i < count; i++)
        gfx_draw_text_in(s, i == 0 ? fonts.bold : fonts.normal,
                         gfx_rect_make(r.x + 10, r.y + 6 + (int32_t)i * 18, w - 20, 18),
                         lines[i], GFX_ALIGN_LEFT, i == 0 ? COLOR_TEXT : COLOR_TEXT_2);
}
