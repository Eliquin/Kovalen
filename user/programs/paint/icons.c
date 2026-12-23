/*
 * icons.c - Paint's pictograms for the ribbon and its menus.
 *
 * Kovalen's own simple drawings (no image files): each is drawn with the
 * gfx library's smooth lines and shapes in a 20 x 20 grid, scaled to the
 * window's scale, into a picture kui shows as a button's image (drawn as
 * it is, so the coloured parts - the pencil's wood, the fill's paint, the
 * colour wheel - keep their colours). The lines take the theme's text
 * colour, or its disabled colour for the second copy of each icon, so
 * the icons follow the person's dark or light theme.
 *
 * They are made again only when the scale or the theme changes
 * (icons_make), into one block of memory; icons_version changes then, so
 * kui draws the new pixels (its image_version).
 */
#include "paint.h"

#define GRID 20                         /* the drawings' own units          */

static uint32_t *block;                 /* every icon's pixels               */
static struct gfx_surface icons[IC_COUNT][2];   /* [icon][enabled]           */
static uint32_t made_scale;
static bool     made_dark;
static uint32_t made_ink, made_off, made_accent;
static uint64_t version;

/* ------------------------------------------------- drawing in the grid -- */

static struct gfx_surface *icon_s;
static float    icon_k;                 /* pixels per grid unit              */
static uint32_t icon_c;                 /* the lines' colour                 */

static float S(float v)
{
    return v * icon_k;
}

static void Lc(float x0, float y0, float x1, float y1, float w, uint32_t c)
{
    gfx_draw_line_smooth(icon_s, S(x0), S(y0), S(x1), S(y1), S(w), c);
}

static void L(float x0, float y0, float x1, float y1, float w)
{
    Lc(x0, y0, x1, y1, w, icon_c);
}

static struct gfx_rect box(float x, float y, float w, float h)
{
    return gfx_rect_make((int32_t)S(x), (int32_t)S(y), (int32_t)(S(w) + 0.5f),
                         (int32_t)(S(h) + 0.5f));
}

static void R(float x, float y, float w, float h, uint32_t c)
{
    gfx_fill_rect(icon_s, box(x, y, w, h), c);
}

/* Make a rectangle transparent again (the copy icon's back page shows
 * through nothing). */
static void clear(float x, float y, float w, float h)
{
    struct gfx_rect r = gfx_rect_intersect(box(x, y, w, h), gfx_surface_rect(icon_s));
    for (int32_t row = r.y; row < r.y + r.h; row++)
        memset(icon_s->pixels + (size_t)row * icon_s->stride + r.x, 0, (size_t)r.w * 4);
}

static void outline(float x, float y, float w, float h)
{
    gfx_draw_rect(icon_s, box(x, y, w, h), icon_k >= 2.0f ? 2 : 1, icon_c);
}

static void circle(float cx, float cy, float r, float w, uint32_t c)
{
    gfx_draw_circle(icon_s, S(cx), S(cy), S(r), S(w), c);
}

static void dot(float cx, float cy, float r, uint32_t c)
{
    gfx_fill_circle(icon_s, S(cx), S(cy), S(r), c);
}

static void dashed_line(float x0, float y0, float x1, float y1)
{
    for (int i = 0; i < 6; i += 2) {
        float a = (float)i / 6.0f, b = (float)(i + 1) / 6.0f;
        L(x0 + (x1 - x0) * a, y0 + (y1 - y0) * a, x0 + (x1 - x0) * b, y0 + (y1 - y0) * b, 1.3f);
    }
}

static void draw_shape(enum shape_kind k)
{
    float w = 1.4f;
    switch (k) {
    case SHAPE_LINE:
        L(3, 17, 17, 3, w);
        break;
    case SHAPE_CURVE: {
        float px = 3, py = 16;
        for (int i = 1; i <= 12; i++) {
            float u = (float)i / 12.0f, v = 1 - u;
            float x = v * v * v * 3 + 3 * u * v * v * 6 + 3 * u * u * v * 14 + u * u * u * 17;
            float y = v * v * v * 16 + 3 * u * v * v * -2 + 3 * u * u * v * 22 + u * u * u * 4;
            L(px, py, x, y, w);
            px = x;
            py = y;
        }
        break;
    }
    case SHAPE_RECT:
        L(3, 5, 17, 5, w); L(17, 5, 17, 15, w); L(17, 15, 3, 15, w); L(3, 15, 3, 5, w);
        break;
    case SHAPE_ROUND_RECT:
        gfx_draw_round_rect(icon_s, box(2, 4, 16, 12), (int32_t)S(4), icon_k >= 2.0f ? 2 : 1,
                            icon_c);
        break;
    case SHAPE_ELLIPSE:
        circle(10, 10, 7.0f, w, icon_c);
        break;
    case SHAPE_POLYGON:
        L(3, 15, 6, 4, w); L(6, 4, 14, 7, w); L(14, 7, 17, 15, w); L(17, 15, 9, 12, w);
        L(9, 12, 3, 15, w);
        break;
    default: {
        struct fpoint p[12];
        int n = shape_outline(k, 3, 3, 17, 17, p);
        for (int i = 0; i < n; i++)
            L(p[i].x, p[i].y, p[(i + 1) % n].x, p[(i + 1) % n].y, w);
        break;
    }
    }
}

static void draw(enum icon icon, uint32_t accent)
{
    if (icon >= IC_SHAPE_FIRST) {
        draw_shape((enum shape_kind)(icon - IC_SHAPE_FIRST));
        return;
    }
    uint32_t light = gfx_rgb(0xDD, 0xE6, 0xF2), pink = gfx_rgb(0xE8, 0x8A, 0x9A);
    switch (icon) {
    case IC_PASTE:
        gfx_draw_round_rect(icon_s, box(2, 3, 13, 16), (int32_t)S(2), icon_k >= 2.0f ? 2 : 1,
                            icon_c);
        R(5, 1, 7, 4, icon_c);
        R(8, 8, 10, 11, light);
        Lc(10, 11, 16, 11, 1, accent);
        Lc(10, 14, 16, 14, 1, accent);
        break;
    case IC_CUT:
        circle(6, 15, 2.6f, 1.5f, icon_c);
        circle(14, 15, 2.6f, 1.5f, icon_c);
        L(7.5f, 12.8f, 14, 2, 1.5f);
        L(12.5f, 12.8f, 6, 2, 1.5f);
        break;
    case IC_COPY:
        outline(2, 2, 10, 12);
        clear(7, 6, 11, 13);
        outline(7, 6, 11, 13);
        break;
    case IC_SELECT:
        dashed_line(2, 4, 18, 4); dashed_line(18, 4, 18, 16);
        dashed_line(18, 16, 2, 16); dashed_line(2, 16, 2, 4);
        break;
    case IC_SELECT_FREE:
        for (int i = 0; i < 16; i += 2) {
            float a0 = (float)i * 6.2832f / 16.0f, a1 = (float)(i + 1) * 6.2832f / 16.0f;
            L(10 + 8 * gfx_cos(a0), 10 + 6 * gfx_sin(a0), 10 + 8 * gfx_cos(a1),
              10 + 6 * gfx_sin(a1), 1.3f);
        }
        break;
    case IC_CROP:
        L(6, 1, 6, 14, 2); L(6, 14, 19, 14, 2);
        L(1, 6, 14, 6, 2); L(14, 6, 14, 19, 2);
        break;
    case IC_RESIZE:
        outline(1, 10, 9, 9);
        dashed_line(1, 2, 18, 2); dashed_line(18, 2, 18, 19);
        L(7, 13, 15, 5, 1.5f); L(15, 5, 10, 5, 1.5f); L(15, 5, 15, 10, 1.5f);
        break;
    case IC_ROTATE: {
        float px = 10 + 7 * gfx_cos(3.6f), py = 10 + 7 * gfx_sin(3.6f);
        for (int i = 1; i <= 12; i++) {
            float a = 3.6f + (float)i * 0.42f;
            float x = 10 + 7 * gfx_cos(a), y = 10 + 7 * gfx_sin(a);
            L(px, py, x, y, 1.6f);
            px = x;
            py = y;
        }
        L(px, py, px - 4, py - 1, 1.6f);
        L(px, py, px + 0.5f, py - 4.5f, 1.6f);
        break;
    }
    case IC_PENCIL:
        Lc(5, 15, 14, 6, 4.5f, gfx_rgb(0xF2, 0xB8, 0x3A));
        Lc(14, 6, 16.5f, 3.5f, 4.5f, pink);
        L(5, 15, 2.5f, 17.5f, 2.2f);
        break;
    case IC_FILL:
        L(3, 9, 9, 3, 1.5f); L(9, 3, 16, 10, 1.5f); L(16, 10, 10, 16, 1.5f); L(10, 16, 3, 9, 1.5f);
        Lc(5, 10, 14, 10, 2.5f, accent);
        dot(17, 15.5f, 2.2f, accent);
        break;
    case IC_TEXT: {
        const struct gfx_font *f = gfx_font_get(GFX_FONT_SANS_BOLD, (int32_t)S(20));
        gfx_draw_text_in(icon_s, f, gfx_surface_rect(icon_s), "A", GFX_ALIGN_CENTER, icon_c);
        break;
    }
    case IC_ERASER:
        Lc(5, 14, 9, 10, 6.5f, pink);
        Lc(9, 10, 15, 4, 6.5f, light);
        L(2, 18.5f, 18, 18.5f, 1);
        break;
    case IC_PICKER:
        L(3, 17, 12, 8, 1.8f);
        L(12, 8, 16, 4, 5);
        L(10, 6, 14, 10, 1.5f);
        break;
    case IC_MAGNIFIER:
        circle(8, 8, 5.5f, 2, icon_c);
        L(12, 12, 17.5f, 17.5f, 3);
        break;
    case IC_BRUSH:
        L(3, 16, 7, 10, 3); L(7, 10, 12, 12, 3); L(12, 12, 17, 4, 3);
        break;
    case IC_CALLI_1:
    case IC_CALLI_2:
        for (int i = 0; i < 4; i++) {
            float o = (float)i * 0.8f, oy = icon == IC_CALLI_1 ? -o : o;
            L(3 + o, 15 + oy, 8 + o, 8 + oy, 1);
            L(8 + o, 8 + oy, 12 + o, 13 + oy, 1);
            L(12 + o, 13 + oy, 16 + o, 6 + oy, 1);
        }
        break;
    case IC_AIRBRUSH: {
        static const int8_t dots[][2] = {
            { 10, 10 }, { 6, 8 }, { 13, 6 }, { 8, 13 }, { 14, 12 }, { 4, 11 }, { 11, 3 },
            { 16, 9 }, { 7, 4 }, { 12, 16 }, { 5, 15 }, { 16, 15 }, { 9, 7 }, { 3, 6 },
        };
        for (size_t i = 0; i < sizeof dots / sizeof dots[0]; i++)
            dot(dots[i][0], dots[i][1], 1.1f, icon_c);
        break;
    }
    case IC_MARKER:
        Lc(3, 13, 17, 7, 6, gfx_rgba(0xF2, 0xD0, 0x3A, 0xB0));
        L(3, 16, 17, 16, 1);
        break;
    case IC_SIZE:
        L(2, 4, 18, 4, 1); L(2, 8, 18, 8, 2); L(2, 12.5f, 18, 12.5f, 3); L(2, 17.5f, 18, 17.5f, 4);
        break;
    case IC_WHEEL: {
        static const uint32_t wheel[6] = { 0xFFE53935, 0xFFFDD835, 0xFF43A047, 0xFF00ACC1,
                                           0xFF1E88E5, 0xFF8E24AA };
        for (int i = 0; i < 6; i++) {
            float a = (float)i * 6.2832f / 6.0f - 1.5708f;
            dot(10 + 6 * gfx_cos(a), 10 + 6 * gfx_sin(a), 3.2f, wheel[i]);
        }
        break;
    }
    case IC_SHAPES:
        circle(7, 7, 5, 1.4f, icon_c);
        L(9, 17, 18, 17, 1.4f); L(18, 17, 18, 9, 1.4f); L(18, 9, 9, 9, 1.4f); L(9, 9, 9, 17, 1.4f);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------- the set -- */

int icons_make(uint32_t scale, bool dark, uint32_t ink, uint32_t off, uint32_t accent)
{
    if (scale < 50 || scale > 400)
        return -EINVAL;
    if (block != NULL && scale == made_scale && dark == made_dark && ink == made_ink &&
        off == made_off && accent == made_accent)
        return 0;
    int32_t px = (int32_t)((GRID * scale + 50) / 100);
    size_t one = (size_t)px * (size_t)px;
    uint32_t *next = calloc(one * IC_COUNT * 2, sizeof *next);
    if (next == NULL)
        return -ENOMEM;
    free(block);
    block = next;
    icon_k = (float)px / GRID;
    for (int i = 0; i < IC_COUNT; i++)
        for (int on = 0; on < 2; on++) {
            struct gfx_surface *s = &icons[i][on];
            if (!gfx_surface_init(s, block + one * (size_t)(i * 2 + on), px, px, px))
                return -EINVAL;     /* (px is 10-80: never) */
            icon_s = s;
            icon_c = on ? ink : off;
            draw((enum icon)i, accent);
        }
    made_scale = scale;
    made_dark = dark;
    made_ink = ink;
    made_off = off;
    made_accent = accent;
    version++;
    return 0;
}

const struct gfx_surface *icon_image(enum icon icon, bool enabled)
{
    if (block == NULL || icon <= IC_NONE || icon >= IC_COUNT)
        return NULL;
    return &icons[icon][enabled ? 1 : 0];
}

uint64_t icons_version(void)
{
    return version;
}

void icons_free(void)
{
    free(block);
    block = NULL;
    memset(icons, 0, sizeof icons);
    made_scale = 0;
}
