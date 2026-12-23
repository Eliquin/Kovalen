/*
 * ui.c - the Task Manager's painters and pictures: what kui's own
 * elements don't show - the history graphs, the heat tint of a busy cell,
 * the memory composition's colours - and the icons.
 *
 * The graphs are the decided line graph (DEFAULT_LOOK batch 8, A: Task
 * Manager's own): on the editor colour, a 10 x 10 grid that scrolls with
 * the samples, the line over a flat see-through fill, a frame - in the
 * resource's colour (batch 4: one colour per resource, the same in every
 * app: the resource-* tokens). A second series (Write, Send) is a lighter
 * line without fill, so the main one stays readable. Everything is drawn
 * in the element's rectangle, in pixels: the painter gets the theme, so
 * it follows the window's size, scale, and the dark or light theme.
 *
 * The icons are drawn from shapes (icons_init) into 16-point pictures at
 * the window's scale, with see-through backgrounds (the surfaces are
 * premultiplied, so drawing over transparent black is exact): no picture
 * file can fail to load, and nothing is drawn again until the scale
 * changes. Coordinates are a 16-unit design.
 */
#include "taskmgr.h"

/* --------------------------------------------------------------- heat -- */

uint32_t heat_color(uint32_t permille)
{
    /* Amber laid over the row, more opaque the busier the cell: a trace at
     * a few per cent, clearly warm around 30%, a strong orange at 100%.
     * Nothing at all for an idle cell, so a quiet list stays calm. */
    if (permille > PERMILLE_MAX)
        permille = PERMILLE_MAX;
    if (permille < 5)
        return 0;
    uint32_t alpha = permille <= 300 ? 0x18 + permille * (0x48 - 0x18) / 300
                                     : 0x48 + (permille - 300) * (0xA0 - 0x48) / 700;
    return gfx_rgba(0xF0, 0x96, 0x28, alpha);
}

/* -------------------------------------------------- memory parts -- */

uint32_t mem_part_color(const struct kui_theme *theme, enum mem_part part)
{
    /* Programs in the memory colour (shared a lighter shade of it); the
     * kernel's parts in blues and greys (the system's own); the cache in
     * the disk colour (it is the disks' blocks, and reusable: the kernel
     * drops clean ones when RAM runs short); free and reserved grey. */
    uint32_t memory = kui_theme_color(theme, KUI_C_RESOURCE_MEMORY);
    switch (part) {
    case MEM_PROGRAMS:     return memory;
    case MEM_SHARED:       return gfx_mix(memory, 0xFFFFFFFFu, 0x60);
    case MEM_KERNEL_HEAP:  return gfx_rgb(0x2D, 0x7D, 0xD2);
    case MEM_PAGE_TABLES:  return gfx_rgb(0x5B, 0xA8, 0xF0);
    case MEM_KERNEL_OTHER: return gfx_rgb(0x8A, 0xA4, 0xC0);
    case MEM_FILE_CACHE:   return kui_theme_color(theme, KUI_C_RESOURCE_DISK);
    case MEM_FREE:         return gfx_rgb(0x3A, 0x3A, 0x3A);
    case MEM_RESERVED:     return gfx_rgb(0x55, 0x55, 0x55);
    case MEM_PART_COUNT:   break;
    }
    return kui_theme_color(theme, KUI_C_TEXT_2);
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

/* --------------------------------------------------------------- text -- */

int32_t text_width_points(kui_ui *ui, enum kui_font_token font, const char *text)
{
    /* The theme's font at 100%: points. Without one (it can't fail for a
     * built-in token, but a theme file is outside data) a fair guess. */
    const struct gfx_font *f = kui_theme_font(kui_get_theme(ui), font, 100);
    return f != NULL ? gfx_text_width(f, text) : (int32_t)strlen(text) * 7;
}

/* -------------------------------------------------------------- graphs -- */

struct gfx_rect graph_inner(struct gfx_rect r)
{
    return gfx_rect_inset(r, -1);       /* inside the 1-pixel frame */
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

void draw_graph(struct gfx_surface *s, struct gfx_rect r, const struct kui_theme *theme,
                const struct graph_series *series, size_t series_count, uint64_t scale,
                bool grid, uint64_t phase, int hover)
{
    if (r.w < 4 || r.h < 4 || series_count == 0)
        return;
    const uint32_t ground = kui_theme_color(theme, KUI_C_EDITOR);
    uint32_t color = kui_theme_color(theme, series[0].color);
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
    for (size_t k = series_count; k-- > 0;) {
        uint32_t c = kui_theme_color(theme, series[k].color);
        draw_series(s, inner, series[k].history, k == 0 ? c : gfx_mix(c, 0xFFFFFFFFu, 0x60),
                    scale, k == 0, grid ? 1.5f : 1.2f);
    }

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
            gfx_fill_circle(s, hx, hy, 2.2f, kui_theme_color(theme, series[k].color));
        }
    }

    s->clip = saved;
    gfx_draw_rect(s, r, 1, gfx_mix(ground, color, grid ? 0x90 : 0x70));
}

/* -------------------------------------------------------------- icons -- */

/* Up to 300%: 48 x 48 pixels each. */
#define ICON_MAX 48
static uint32_t icon_pixels[ICON_COUNT][ICON_MAX * ICON_MAX];
static struct gfx_surface icons[ICON_COUNT];
static uint32_t icons_scale;            /* the scale they were drawn at, 0 none */
static int32_t size;                    /* their side, pixels                    */

/* Scale a 16-unit design coordinate to the icon's size. */
#define SX(v) ((float)(v) * (float)size / 16.0f)
#define SY(v) ((float)(v) * (float)size / 16.0f)
#define SW(w) ((w) * (float)size / 16.0f)
#define LINE(x0, y0, x1, y1, w) \
    gfx_draw_line_smooth(s, SX(x0), SY(y0), SX(x1), SY(y1), SW(w), color)

static void draw_processes(struct gfx_surface *s, uint32_t color)
{
    /* Windows 11's Processes icon: four tiles, like an app list. */
    int32_t tile = size * 6 / 16, gap = size - 2 * tile - 2;
    if (gap < 1)
        gap = 1;
    for (int i = 0; i < 4; i++) {
        int32_t tx = 1 + (i % 2) * (tile + gap), ty = 1 + (i / 2) * (tile + gap);
        gfx_draw_round_rect(s, gfx_rect_make(tx, ty, tile, tile), size / 8, size / 16, color);
    }
}

static void draw_performance(struct gfx_surface *s, uint32_t color)
{
    /* A heartbeat line. */
    static const float points[][2] = {
        { 0.5f, 9.0f }, { 4.0f, 9.0f }, { 6.0f, 3.0f }, { 9.0f, 14.0f },
        { 11.5f, 6.5f }, { 13.0f, 9.0f }, { 15.5f, 9.0f },
    };
    for (size_t i = 1; i < sizeof points / sizeof points[0]; i++)
        LINE(points[i - 1][0], points[i - 1][1], points[i][0], points[i][1], 1.3f);
}

static void draw_settings(struct gfx_surface *s, uint32_t color)
{
    /* A gear: a ring with six short teeth. */
    static const float teeth[6][2] = {
        { 0.0f, -1.0f }, { 0.866f, -0.5f }, { 0.866f, 0.5f },
        { 0.0f, 1.0f }, { -0.866f, 0.5f }, { -0.866f, -0.5f },
    };
    gfx_draw_circle(s, SX(8.0f), SY(8.0f), SW(4.2f), SW(1.4f), color);
    gfx_draw_circle(s, SX(8.0f), SY(8.0f), SW(1.6f), SW(1.2f), color);
    for (int i = 0; i < 6; i++)
        LINE(8.0f + teeth[i][0] * 4.6f, 8.0f + teeth[i][1] * 4.6f,
             8.0f + teeth[i][0] * 7.0f, 8.0f + teeth[i][1] * 7.0f, 1.8f);
}

static void draw_services(struct gfx_surface *s, uint32_t color)
{
    /* Two small cogs side by side: things that run by themselves. */
    gfx_draw_circle(s, SX(5.5f), SY(10.0f), SW(3.0f), SW(1.3f), color);
    gfx_draw_circle(s, SX(11.5f), SY(5.0f), SW(2.4f), SW(1.3f), color);
    LINE(5.5f, 5.0f, 5.5f, 6.4f, 1.6f);
    LINE(5.5f, 13.6f, 5.5f, 15.0f, 1.6f);
    LINE(1.0f, 10.0f, 2.4f, 10.0f, 1.6f);
    LINE(8.6f, 10.0f, 10.0f, 10.0f, 1.6f);
    LINE(11.5f, 1.0f, 11.5f, 2.2f, 1.6f);
    LINE(14.5f, 5.0f, 15.5f, 5.0f, 1.6f);
}

static void draw_startup(struct gfx_surface *s, uint32_t color)
{
    /* A speedometer: a half circle with a needle - "starts with you". */
    static const float arc[][2] = {
        { 1.5f, 12.0f }, { 2.4f, 8.2f }, { 4.8f, 5.3f }, { 8.0f, 4.2f },
        { 11.2f, 5.3f }, { 13.6f, 8.2f }, { 14.5f, 12.0f },
    };
    for (size_t i = 1; i < sizeof arc / sizeof arc[0]; i++)
        LINE(arc[i - 1][0], arc[i - 1][1], arc[i][0], arc[i][1], 1.3f);
    LINE(8.0f, 12.0f, 11.5f, 7.5f, 1.5f);
    gfx_fill_circle(s, SX(8.0f), SY(12.0f), SW(1.3f), color);
}

static void draw_menu(struct gfx_surface *s, uint32_t color)
{
    for (int i = 0; i < 3; i++)
        LINE(1.5f, 3.5f + 4.5f * (float)i, 14.5f, 3.5f + 4.5f * (float)i, 1.2f);
}

static void draw_end_task(struct gfx_surface *s, uint32_t color)
{
    /* A circle with a slash: "stop this". */
    gfx_draw_circle(s, SX(8.0f), SY(8.0f), SW(6.5f), SW(1.3f), color);
    LINE(3.6f, 12.4f, 12.4f, 3.6f, 1.3f);
}

static void draw_run(struct gfx_surface *s, uint32_t color)
{
    /* A window's outline with a plus: "start a new one". */
    LINE(2.5f, 3.5f, 13.5f, 3.5f, 1.3f);
    LINE(2.5f, 3.5f, 2.5f, 12.5f, 1.3f);
    LINE(2.5f, 12.5f, 8.0f, 12.5f, 1.3f);
    LINE(13.5f, 3.5f, 13.5f, 8.0f, 1.3f);
    LINE(2.5f, 6.0f, 13.5f, 6.0f, 1.3f);
    LINE(12.0f, 9.5f, 12.0f, 15.0f, 1.3f);
    LINE(9.25f, 12.25f, 14.75f, 12.25f, 1.3f);
}

static void draw_app(struct gfx_surface *s, bool system)
{
    /* A small window: coloured frame, light page, a title strip. Programs
     * from the boot image (/bin) are blue, others (from a disk) teal. */
    uint32_t top = system ? gfx_rgb(0x2B, 0x88, 0xD8) : gfx_rgb(0x1C, 0xA3, 0x8C);
    uint32_t bottom = system ? gfx_rgb(0x00, 0x5F, 0xB8) : gfx_rgb(0x0E, 0x7A, 0x69);
    int32_t in = size / 16 > 0 ? size / 16 : 1;
    struct gfx_rect r = gfx_rect_make(in, in, size - 2 * in, size - 2 * in);
    gfx_fill_round_rect(s, r, size * 3 / 16, bottom);
    gfx_fill_rect(s, gfx_rect_make(r.x + in, r.y + in, r.w - 2 * in, r.h / 3), top);
    gfx_fill_rect(s, gfx_rect_make(r.x + 2 * in, r.y + r.h / 3 + in, r.w - 4 * in,
                                  r.h - r.h / 3 - 3 * in),
                  gfx_rgb(0xE8, 0xEC, 0xF0));
}

#undef SX
#undef SY
#undef SW
#undef LINE

void icons_init(uint32_t scale)
{
    /* Drawn at the window's scale (16 points), so they stay crisp at 150%
     * or 200% instead of being stretched. The shapes are white: what a
     * tool button and the rail's template tint (an image as a shape in
     * the control's colour); the program icons keep their colours. */
    if (scale == 0)
        scale = 100;
    if (scale == icons_scale)
        return;
    size = (int32_t)(16 * scale / 100);
    if (size < 8)
        size = 8;
    if (size > ICON_MAX)
        size = ICON_MAX;
    icons_scale = scale;
    const uint32_t white = gfx_rgb(0xFF, 0xFF, 0xFF);
    for (int i = 0; i < ICON_COUNT; i++) {
        memset(icon_pixels[i], 0, sizeof icon_pixels[i]);
        gfx_surface_init(&icons[i], icon_pixels[i], size, size, size);
        struct gfx_surface *s = &icons[i];
        switch ((enum icon)i) {
        case ICON_APP:          draw_app(s, false); break;
        case ICON_APP_SYSTEM:   draw_app(s, true); break;
        case ICON_PROCESSES:    draw_processes(s, white); break;
        case ICON_PERFORMANCE:  draw_performance(s, white); break;
        case ICON_SERVICES:     draw_services(s, white); break;
        case ICON_STARTUP:      draw_startup(s, white); break;
        case ICON_SETTINGS:     draw_settings(s, white); break;
        case ICON_MENU:         draw_menu(s, white); break;
        case ICON_END_TASK:     draw_end_task(s, white); break;
        case ICON_RUN:          draw_run(s, white); break;
        case ICON_COUNT:        break;
        }
    }
}

const struct gfx_surface *icon(enum icon which)
{
    return which < ICON_COUNT && icons_scale != 0 ? &icons[which] : NULL;
}

uint32_t icons_version(void)
{
    return icons_scale;
}
