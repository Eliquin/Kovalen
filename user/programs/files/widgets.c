/*
 * widgets.c - the pictures of the explorer: file icons and line-art
 * symbols, made for kui to show (TK7: everything else - buttons, fields,
 * bars, menus, boxes - is kui's own look now).
 *
 * ICONS of files come from /res (folder.bmp, file.bmp, image.bmp,
 * app.bmp, disk.bmp, 48 x 48), read once, and are made at the window's
 * scale: 16 points for the list (shrunk by averaging, icon_shrink), 48
 * for the icon view. If one is missing or broken the explorer still
 * works: a simple drawn shape stands in.
 *
 * GLYPHS - the sidebar's places and drives, the toolbar's buttons - are
 * thin line drawings made from smooth lines and circles, designed on a
 * 20-unit grid and drawn white at 16 points times the scale, on see-
 * through pixels: kui shows a white picture as a shape in its control's
 * colour (the text's, the accent's), so they follow the theme, dark or
 * light, and stay sharp at any scale. Nothing is drawn again until the
 * scale changes.
 */
#include "files.h"

/* The largest scale made for (250%); beyond it kui scales the pictures. */
#define SMALL_MAX 40
#define BIG_MAX   120

static struct gfx_surface icons[ICON_COUNT], big_icons[ICON_COUNT], glyphs[GLYPH_COUNT];
static uint32_t icon_pixels[ICON_COUNT][SMALL_MAX * SMALL_MAX];
static uint32_t big_icon_pixels[ICON_COUNT][BIG_MAX * BIG_MAX];
static uint32_t glyph_pixels[GLYPH_COUNT][SMALL_MAX * SMALL_MAX];
static struct gfx_surface sources[ICON_COUNT];     /* the files, as read */
static bool sources_read, source_ok[ICON_COUNT];
static uint32_t made_for;                           /* the scale, 0: none yet */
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

/* A stand-in drawn with shapes, for an icon whose file is missing
 * (designed at 16 x 16; `k` scales it). */
static void draw_fallback_icon(struct gfx_surface *s, enum icon_id id, int32_t k)
{
#define R(x, y, w, h) gfx_rect_make((x) * k, (y) * k, (w) * k, (h) * k)
    switch (id) {
    case ICON_FOLDER:
        gfx_fill_round_rect(s, R(1, 3, 7, 4), k, gfx_rgb(0xD9, 0xA4, 0x41));
        gfx_fill_round_rect(s, R(1, 5, 14, 9), k, gfx_rgb(0xF0, 0xC4, 0x5C));
        break;
    case ICON_DISK:
        gfx_fill_round_rect(s, R(1, 5, 14, 7), 2 * k, gfx_rgb(0x8A, 0x96, 0xA8));
        gfx_fill_rect(s, R(11, 9, 2, 1), gfx_rgb(0x4C, 0xD0, 0x50));
        break;
    case ICON_APP:
        gfx_fill_round_rect(s, R(1, 2, 14, 12), k, gfx_rgb(0x3C, 0x7F, 0xB1));
        gfx_fill_rect(s, R(2, 5, 12, 8), gfx_rgb(0xF4, 0xF8, 0xFC));
        break;
    case ICON_IMAGE:
        gfx_fill_rect(s, R(1, 2, 14, 12), gfx_rgb(0x6F, 0xA8, 0xDC));
        gfx_fill_rect(s, R(1, 10, 14, 4), gfx_rgb(0x5F, 0xA0, 0x48));
        break;
    case ICON_FILE:
    case ICON_COUNT:
        gfx_fill_rect(s, R(3, 1, 10, 14), gfx_rgb(0xF4, 0xF4, 0xF4));
        gfx_draw_rect(s, R(3, 1, 10, 14), 1, gfx_rgb(0x8C, 0x8C, 0x8C));
        break;
    }
#undef R
}

/* Read the pictures once (bounded: a broken or huge file is not used). */
static void read_sources(void)
{
    sources_read = true;
    for (int i = 0; i < ICON_COUNT; i++) {
        struct gfx_surface image;
        if (gfx_image_load(icon_files[i], &image, NULL) < 0)
            continue;
        if (image.width >= 16 && image.height >= 16 && image.width <= 512 &&
            image.height <= 512) {
            sources[i] = image;
            source_ok[i] = true;
        } else {
            gfx_surface_free(&image);
        }
    }
}

/* One icon at `px` pixels square from its picture (or the stand-in). */
static void make_icon(struct gfx_surface *dst, uint32_t *pixels, int32_t px, enum icon_id id)
{
    gfx_surface_init(dst, pixels, px, px, px);
    gfx_clear(dst, 0);
    if (source_ok[id]) {
        const struct gfx_surface *src = &sources[id];
        if (src->width > px && src->height > px)
            icon_shrink(dst, src);
        else if (src->width == px && src->height == px)
            gfx_blit(dst, 0, 0, src, gfx_surface_rect(src));
        else
            gfx_blit_scaled(dst, gfx_surface_rect(dst), src, gfx_surface_rect(src),
                            GFX_SCALE_SMOOTH);
        return;
    }
    int32_t k = px / 16 > 0 ? px / 16 : 1;
    draw_fallback_icon(dst, id, k);
}

static int32_t scaled(int32_t points, uint32_t scale, int32_t most)
{
    int64_t px = (int64_t)points * scale / 100;
    return px < 8 ? 8 : px > most ? most : (int32_t)px;
}

void icons_init(uint32_t scale)
{
    if (scale == 0)
        scale = 100;
    if (scale == made_for)
        return;
    if (!sources_read)
        read_sources();
    made_for = scale;
    int32_t small = scaled(16, scale, SMALL_MAX), big = scaled(48, scale, BIG_MAX);
    for (int i = 0; i < ICON_COUNT; i++) {
        make_icon(&icons[i], icon_pixels[i], small, (enum icon_id)i);
        make_icon(&big_icons[i], big_icon_pixels[i], big, (enum icon_id)i);
    }
    const uint32_t white = gfx_rgb(0xFF, 0xFF, 0xFF);
    for (int g = 0; g < GLYPH_COUNT; g++) {
        gfx_surface_init(&glyphs[g], glyph_pixels[g], small, small, small);
        gfx_clear(&glyphs[g], 0);
        draw_glyph(&glyphs[g], (enum glyph)g, (float)small / 2, (float)small / 2, (float)small,
                   white);
    }
}

const char *icon_file(enum icon_id id)
{
    return icon_files[id < ICON_COUNT ? id : ICON_FILE];
}

const struct gfx_surface *icon(enum icon_id id)
{
    if (made_for == 0)
        icons_init(100);
    return &icons[id < ICON_COUNT ? id : ICON_FILE];
}

const struct gfx_surface *icon_big(enum icon_id id)
{
    if (made_for == 0)
        icons_init(100);
    return &big_icons[id < ICON_COUNT ? id : ICON_FILE];
}

const struct gfx_surface *glyph_image(enum glyph g)
{
    if (made_for == 0)
        icons_init(100);
    return &glyphs[g < GLYPH_COUNT ? g : GLYPH_FOLDER];
}

enum icon_id icon_for_kind(enum item_kind kind)
{
    switch (kind) {
    case KIND_FOLDER:  return ICON_FOLDER;
    case KIND_IMAGE:   return ICON_IMAGE;
    case KIND_PROGRAM: return ICON_APP;
    case KIND_TEXT:
    case KIND_FILE:
    case KIND_AUDIO:
    case KIND_VIDEO:
    case KIND_SHORTCUT:
    case KIND_COUNT:
        break;
    }
    return ICON_FILE;
}

/* ------------------------------------------------------------ glyphs -- */

/* Positions on the 20-unit design grid, relative to the glyph's box. */
#define U(v)  ((float)(v) * size / 20.0f)
#define PX(v) (x0 + U(v))
#define PY(v) (y0 + U(v))
#define LINE(ax, ay, bx, by) gfx_draw_line_smooth(s, PX(ax), PY(ay), PX(bx), PY(by), w, color)

/* A filled polygon (even-odd rule, one sample per pixel centre): the
 * filled star. Its edges get a smooth outline on top. */
static void fill_polygon(struct gfx_surface *s, const float *xs, const float *ys, int n,
                         uint32_t color)
{
    float top = ys[0], bottom = ys[0];
    for (int i = 1; i < n; i++) {
        top = ys[i] < top ? ys[i] : top;
        bottom = ys[i] > bottom ? ys[i] : bottom;
    }
    for (int32_t y = (int32_t)top; y <= (int32_t)bottom + 1; y++) {
        float cy = (float)y + 0.5f;
        float cross[16];
        int count = 0;
        for (int i = 0, j = n - 1; i < n && count < 16; j = i++) {
            if ((ys[i] > cy) != (ys[j] > cy))
                cross[count++] = xs[i] + (cy - ys[i]) * (xs[j] - xs[i]) / (ys[j] - ys[i]);
        }
        for (int a = 1; a < count; a++)             /* sort the crossings */
            for (int b = a; b > 0 && cross[b - 1] > cross[b]; b--) {
                float t = cross[b];
                cross[b] = cross[b - 1];
                cross[b - 1] = t;
            }
        for (int k = 0; k + 1 < count; k += 2) {
            int32_t from = (int32_t)(cross[k] + 0.5f), to = (int32_t)(cross[k + 1] + 0.5f);
            if (to > from)
                gfx_fill_rect(s, gfx_rect_make(from, y, to - from, 1), color);
        }
    }
}

static void star(struct gfx_surface *s, float cx, float cy, float size, float w, uint32_t color,
                 bool filled)
{
    float xs[10], ys[10];
    float outer = size * 0.47f, inner = outer * 0.45f;
    for (int i = 0; i < 10; i++) {
        float angle = -1.5707963f + (float)i * 0.6283185f;
        float r = (i % 2 == 0) ? outer : inner;
        xs[i] = cx + r * gfx_cos(angle);
        ys[i] = cy + 0.6f + r * gfx_sin(angle);
    }
    if (filled)
        fill_polygon(s, xs, ys, 10, color);
    for (int i = 0; i < 10; i++) {
        int j = (i + 1) % 10;
        gfx_draw_line_smooth(s, xs[i], ys[i], xs[j], ys[j], w, color);
    }
}

void draw_glyph(struct gfx_surface *s, enum glyph g, float cx, float cy, float size,
                uint32_t color)
{
    float x0 = cx - size / 2.0f, y0 = cy - size / 2.0f;
    float w = size >= 24.0f ? 2.0f : 1.4f;          /* the stroke */
    switch (g) {
    case GLYPH_HOME:
        LINE(2.5, 10, 10, 3);
        LINE(10, 3, 17.5, 10);
        LINE(4.8, 8.2, 4.8, 16.8);
        LINE(15.2, 8.2, 15.2, 16.8);
        LINE(4.8, 16.8, 15.2, 16.8);
        LINE(8.4, 16.8, 8.4, 12);
        LINE(8.4, 12, 11.6, 12);
        LINE(11.6, 12, 11.6, 16.8);
        break;
    case GLYPH_RECENT:                  /* an hourglass */
        LINE(5, 2.8, 15, 2.8);
        LINE(5, 17.2, 15, 17.2);
        LINE(6.3, 2.8, 6.3, 5.6);
        LINE(13.7, 2.8, 13.7, 5.6);
        LINE(6.3, 5.6, 10, 10);
        LINE(13.7, 5.6, 10, 10);
        LINE(10, 10, 6.3, 14.4);
        LINE(10, 10, 13.7, 14.4);
        LINE(6.3, 14.4, 6.3, 17.2);
        LINE(13.7, 14.4, 13.7, 17.2);
        LINE(8, 15.6, 12, 15.6);         /* sand */
        break;
    case GLYPH_STAR:
        star(s, cx, cy, size, w, color, false);
        break;
    case GLYPH_STAR_FILLED:
        star(s, cx, cy, size, w, color, true);
        break;
    case GLYPH_TRASH:
    case GLYPH_TRASH_FULL:
        LINE(3.5, 5.2, 16.5, 5.2);
        LINE(8, 5.2, 8.4, 2.8);
        LINE(8.4, 2.8, 11.6, 2.8);
        LINE(11.6, 2.8, 12, 5.2);
        LINE(5.2, 5.2, 6.2, 17.2);
        LINE(14.8, 5.2, 13.8, 17.2);
        LINE(6.2, 17.2, 13.8, 17.2);
        if (g == GLYPH_TRASH_FULL) {
            LINE(8.6, 8.4, 8.8, 14.4);
            LINE(11.4, 8.4, 11.2, 14.4);
        }
        break;
    case GLYPH_FOLDER:
        LINE(2.5, 4.8, 7.8, 4.8);
        LINE(7.8, 4.8, 9.6, 6.8);
        LINE(9.6, 6.8, 17.5, 6.8);
        LINE(17.5, 6.8, 17.5, 15.8);
        LINE(17.5, 15.8, 2.5, 15.8);
        LINE(2.5, 15.8, 2.5, 4.8);
        LINE(2.5, 9, 17.5, 9);
        break;
    case GLYPH_COMPUTER:
        LINE(2.5, 4, 17.5, 4);
        LINE(17.5, 4, 17.5, 13.5);
        LINE(17.5, 13.5, 2.5, 13.5);
        LINE(2.5, 13.5, 2.5, 4);
        LINE(10, 13.5, 10, 16.5);
        LINE(6.5, 16.8, 13.5, 16.8);
        break;
    case GLYPH_MEMORY:                  /* a memory chip */
        LINE(5, 5, 15, 5);
        LINE(15, 5, 15, 15);
        LINE(15, 15, 5, 15);
        LINE(5, 15, 5, 5);
        for (int i = 0; i < 3; i++) {
            float p = 7.5f + (float)i * 2.5f;
            LINE(2.2, p, 5, p);
            LINE(15, p, 17.8, p);
            LINE(p, 2.2, p, 5);
            LINE(p, 15, p, 17.8);
        }
        break;
    case GLYPH_DISK:                    /* an internal drive */
        LINE(2.5, 6, 17.5, 6);
        LINE(17.5, 6, 17.5, 14);
        LINE(17.5, 14, 2.5, 14);
        LINE(2.5, 14, 2.5, 6);
        LINE(5, 10, 10, 10);
        gfx_fill_circle(s, PX(14.4), PY(10), U(1.2), color);
        break;
    case GLYPH_USB:                     /* a USB stick */
        LINE(7.5, 3, 12.5, 3);
        LINE(7.5, 3, 7.5, 7.5);
        LINE(12.5, 3, 12.5, 7.5);
        LINE(5.5, 7.5, 14.5, 7.5);
        LINE(5.5, 7.5, 5.5, 16);
        LINE(14.5, 7.5, 14.5, 16);
        LINE(5.5, 16, 7.5, 17.5);
        LINE(14.5, 16, 12.5, 17.5);
        LINE(7.5, 17.5, 12.5, 17.5);
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(8.6), (int32_t)PY(4.6), (int32_t)(U(1) + 1),
                                       (int32_t)(U(1) + 1)), color);
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(10.6), (int32_t)PY(4.6), (int32_t)(U(1) + 1),
                                       (int32_t)(U(1) + 1)), color);
        break;
    case GLYPH_SYSTEM:
    case GLYPH_LOCK:
        /* The shackle: two sides and a half circle of short lines. */
        LINE(6.5, 9.2, 6.5, 6.8);
        LINE(13.5, 9.2, 13.5, 6.8);
        for (int i = 0; i < 8; i++) {
            float a = 3.1415927f + (float)i * 0.3926991f, b = a + 0.3926991f;
            gfx_draw_line_smooth(s, PX(10) + U(3.5) * gfx_cos(a), PY(6.8) + U(3.5) * gfx_sin(a),
                                 PX(10) + U(3.5) * gfx_cos(b), PY(6.8) + U(3.5) * gfx_sin(b), w,
                                 color);
        }
        gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(4.5), (int32_t)PY(9.2),
                                             (int32_t)U(11) + 1, (int32_t)U(8.3)),
                            (int32_t)U(1.5), color);
        break;
    case GLYPH_SEARCH:
        gfx_draw_circle(s, PX(8.5), PY(8.5), U(5), w, color);
        LINE(12.3, 12.3, 16.5, 16.5);
        break;
    case GLYPH_LIST:
        for (int i = 0; i < 3; i++) {
            float y = 5.5f + (float)i * 4.5f;
            gfx_fill_circle(s, PX(4), PY(y), U(1.1), color);
            LINE(7.5, y, 16.5, y);
        }
        break;
    case GLYPH_GRID:
        for (int i = 0; i < 4; i++) {
            float x = i % 2 == 0 ? 3.5f : 11.0f, y = i < 2 ? 3.5f : 11.0f;
            gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(x), (int32_t)PY(y),
                                                 (int32_t)(U(5.5) + 0.5f),
                                                 (int32_t)(U(5.5) + 0.5f)),
                                (int32_t)U(1.2), 1, color);
        }
        break;
    case GLYPH_MENU:
        LINE(4, 5.5, 16, 5.5);
        LINE(4, 10, 16, 10);
        LINE(4, 14.5, 16, 14.5);
        break;
    case GLYPH_BACK:
        LINE(12, 4.5, 6.5, 10);
        LINE(6.5, 10, 12, 15.5);
        break;
    case GLYPH_FORWARD:
    case GLYPH_CHEVRON:
        LINE(8, 4.5, 13.5, 10);
        LINE(13.5, 10, 8, 15.5);
        break;
    case GLYPH_UP:
        LINE(4.5, 12.5, 10, 7);
        LINE(10, 7, 15.5, 12.5);
        break;
    case GLYPH_SORT_UP:
        LINE(6, 12, 10, 8);
        LINE(10, 8, 14, 12);
        break;
    case GLYPH_SORT_DOWN:
        LINE(6, 8, 10, 12);
        LINE(10, 12, 14, 8);
        break;
    case GLYPH_CLOSE:
        LINE(5, 5, 15, 15);
        LINE(5, 15, 15, 5);
        break;
    case GLYPH_CHECK:
        LINE(4, 10.5, 8, 14.5);
        LINE(8, 14.5, 16, 5.5);
        break;
    case GLYPH_EJECT: {                 /* a triangle over a bar, filled */
        float xs[3] = { PX(10), PX(16), PX(4) }, ys[3] = { PY(3.5), PY(11), PY(11) };
        fill_polygon(s, xs, ys, 3, color);
        for (int i = 0; i < 3; i++)     /* smooth edges over the filled body */
            gfx_draw_line_smooth(s, xs[i], ys[i], xs[(i + 1) % 3], ys[(i + 1) % 3], 1.0f,
                                 color);
        gfx_fill_round_rect(s, gfx_rect_make((int32_t)(PX(4) + 0.5f), (int32_t)(PY(13.5) + 0.5f),
                                             (int32_t)(U(12) + 0.5f), (int32_t)(U(2.6) + 0.5f)),
                            1, color);
        break;
    }
    case GLYPH_SHORTCUT_TILE:          /* the shortcut mark (fileops): */
        shortcut_badge_tile(s, (int32_t)x0, (int32_t)y0, (int32_t)size, color);
        break;                          /* tinted white over the icon,   */
    case GLYPH_SHORTCUT_ARROW:         /* and its arrow in the accent   */
        shortcut_badge_arrow(s, (int32_t)x0, (int32_t)y0, (int32_t)size, color);
        break;
    case GLYPH_COUNT:
        break;                          /* not a glyph */
    }
}

#undef LINE
#undef PY
#undef PX
#undef U

enum glyph volume_glyph(enum volume_kind kind)
{
    switch (kind) {
    case VOLUME_MEMORY: return GLYPH_MEMORY;
    case VOLUME_USB:    return GLYPH_USB;
    case VOLUME_SYSTEM: return GLYPH_LOCK;
    case VOLUME_DISK:
    case VOLUME_NVME:   break;
    }
    return GLYPH_DISK;
}
