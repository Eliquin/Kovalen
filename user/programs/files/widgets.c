/*
 * widgets.c - the look of the explorer: fonts, icons, line-art glyphs,
 * buttons, usage bars, flyouts and the one-line text field.
 *
 * Everything follows the desktop's Pantheon style (desktop/ui.c's
 * draw_flyout and draw_flat_hover, and the Settings app's widgets.c):
 * flat dark surfaces, hair-thin borders, rounded corners, a faint white
 * "pill" under the pointer and one accent colour, the LearnOS blue, for
 * what is selected. No gradients, no glass. The code is a copy adapted
 * to Files rather than shared: the desktop draws with its own global
 * state (fonts, damage list), and a program has its own.
 *
 * ICONS of files come from /res (folder.bmp, file.bmp, image.bmp,
 * app.bmp, disk.bmp, 48 x 48), loaded once at start-up: as they are for
 * the icon view, and shrunk to 16 x 16 by averaging (icon_shrink) for
 * the list. If one is missing or broken the explorer still works: a
 * simple drawn shape stands in.
 *
 * GLYPHS - the sidebar's places and drives, the toolbar's buttons - are
 * thin monochrome line drawings made from smooth lines and circles,
 * designed on a 20-unit grid and scaled to the size asked for, so they
 * are sharp at any size and take the colour of the text around them.
 */
#include "files.h"

struct ui_fonts fonts;

/* ------------------------------------------------------------- icons -- */

static struct gfx_surface icons[ICON_COUNT], big_icons[ICON_COUNT];
static uint32_t icon_pixels[ICON_COUNT][ICON_SIZE * ICON_SIZE];
static uint32_t big_icon_pixels[ICON_COUNT][ICON_BIG * ICON_BIG];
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

static void load_icon(enum icon_id id)
{
    struct gfx_surface *small = &icons[id], *big = &big_icons[id];
    gfx_surface_init(small, icon_pixels[id], ICON_SIZE, ICON_SIZE, ICON_SIZE);
    gfx_surface_init(big, big_icon_pixels[id], ICON_BIG, ICON_BIG, ICON_BIG);
    gfx_clear(small, 0);
    gfx_clear(big, 0);
    struct gfx_surface image;
    if (gfx_image_load(icon_files[id], &image, NULL) == 0) {
        bool usable = image.width >= ICON_SIZE && image.height >= ICON_SIZE &&
                      image.width <= 512 && image.height <= 512;
        if (usable) {
            icon_shrink(small, &image);
            if (image.width == ICON_BIG && image.height == ICON_BIG)
                gfx_blit(big, 0, 0, &image, gfx_surface_rect(&image));
            else if (image.width > ICON_BIG && image.height > ICON_BIG)
                icon_shrink(big, &image);
            else
                gfx_blit_scaled(big, gfx_surface_rect(big), &image, gfx_surface_rect(&image),
                                GFX_SCALE_SMOOTH);
        }
        gfx_surface_free(&image);
        if (usable)
            return;
    }
    draw_fallback_icon(small, id, 1);
    draw_fallback_icon(big, id, 3);
}

void ui_init(void)
{
    fonts.normal = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    fonts.small = gfx_font_get(GFX_FONT_SANS, 11);
    fonts.medium = gfx_font_get(GFX_FONT_SANS_BOLD, 16);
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

const struct gfx_surface *icon_big(enum icon_id id)
{
    return &big_icons[id < ICON_COUNT ? id : ICON_FILE];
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

/* ------------------------------------------------------------ shapes -- */

void draw_flat_button(struct gfx_surface *s, struct gfx_rect r, int32_t radius, bool hover,
                      bool pressed)
{
    if (pressed)
        gfx_fill_round_rect(s, r, radius, COLOR_PRESSED);
    else if (hover)
        gfx_fill_round_rect(s, r, radius, COLOR_HOVER);
}

void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label, bool hover,
                 bool pressed, bool is_default, bool enabled)
{
    uint32_t fill, text = enabled ? COLOR_TEXT : COLOR_DISABLED;
    if (is_default && enabled)
        fill = pressed ? gfx_rgb(0x25, 0x6C, 0xB8) : hover ? COLOR_ACCENT_HOVER : COLOR_ACCENT;
    else if (!enabled)
        fill = gfx_rgba(0xFF, 0xFF, 0xFF, 0x0C);
    else
        fill = pressed ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x30)
             : hover   ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x26) : gfx_rgba(0xFF, 0xFF, 0xFF, 0x14);
    gfx_fill_round_rect(s, r, 7, fill);
    if (!(is_default && enabled))
        gfx_draw_round_rect(s, r, 7, 1, gfx_rgba(0x80, 0x80, 0x80, 0x50));
    gfx_draw_text_in(s, fonts.normal, r, label, GFX_ALIGN_CENTER, text);
}

void draw_danger_button(struct gfx_surface *s, struct gfx_rect r, const char *label,
                        bool hover, bool pressed)
{
    uint32_t fill = pressed ? gfx_rgb(0xA8, 0x30, 0x30)
                  : hover   ? gfx_rgb(0xD8, 0x48, 0x48) : gfx_rgb(0xC8, 0x3C, 0x3C);
    gfx_fill_round_rect(s, r, 7, fill);
    gfx_draw_text_in(s, fonts.normal, r, label, GFX_ALIGN_CENTER, COLOR_TEXT);
}

void draw_usage_bar(struct gfx_surface *s, struct gfx_rect r, uint32_t permille)
{
    if (permille > 1000)
        permille = 1000;
    int32_t radius = r.h / 2;
    gfx_fill_round_rect(s, r, radius, gfx_rgba(0xFF, 0xFF, 0xFF, 0x1C));
    uint32_t color = permille >= 950 ? COLOR_ERROR : permille >= 850 ? COLOR_WARNING
                                                                      : COLOR_ACCENT;
    int32_t w = (int32_t)((int64_t)r.w * permille / 1000);
    if (w > 0 && w < r.h)
        w = r.h;                        /* a sliver still shows as a dot */
    if (w > 0)
        gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y, w, r.h), radius, color);
}

void draw_volume_bar(struct gfx_surface *s, struct gfx_rect r, const struct fs_info *fs)
{
    uint32_t permille = usage_permille(fs->total_bytes, fs->free_bytes);
    if (!fs->read_only) {
        draw_usage_bar(s, r, permille);
        return;
    }
    /* Read-only: nothing can be written there, so "full" is no warning -
     * the same bar in a quiet grey. */
    int32_t radius = r.h / 2;
    gfx_fill_round_rect(s, r, radius, gfx_rgba(0xFF, 0xFF, 0xFF, 0x1C));
    int32_t w = (int32_t)((int64_t)r.w * permille / 1000);
    if (w > 0 && w < r.h)
        w = r.h;
    if (w > 0)
        gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y, w, r.h), radius, gfx_rgb(0x8A, 0x8A, 0x8E));
}

void draw_flyout(struct gfx_surface *s, struct gfx_rect r, int32_t radius)
{
    struct gfx_rect shadow = r;
    shadow.y += 2;
    gfx_draw_shadow(s, shadow, radius, 10, gfx_rgba(0, 0, 0, 0x70));
    gfx_fill_round_rect(s, r, radius, gfx_rgb(0x26, 0x26, 0x28));
    gfx_draw_round_rect(s, r, radius, 1, gfx_rgba(0x60, 0x60, 0x60, 0xA0));
}

void draw_check_box(struct gfx_surface *s, struct gfx_rect box, bool checked, bool enabled,
                    bool hot)
{
    if (checked) {
        gfx_fill_round_rect(s, box, 3, enabled ? (hot ? COLOR_ACCENT_HOVER : COLOR_ACCENT)
                                               : gfx_rgba(0x2D, 0x7D, 0xD2, 0x60));
        draw_glyph(s, GLYPH_CHECK, (float)box.x + (float)box.w / 2.0f,
                   (float)box.y + (float)box.h / 2.0f, (float)box.w * 0.9f,
                   enabled ? COLOR_TEXT : COLOR_GREY_TEXT);
    } else {
        gfx_fill_round_rect(s, box, 3, COLOR_FIELD);
        gfx_draw_round_rect(s, box, 3, 1, hot ? gfx_rgba(0xC0, 0xC0, 0xC0, 0xC0)
                                       : enabled ? gfx_rgba(0x90, 0x90, 0x90, 0xA0)
                                                 : gfx_rgba(0x80, 0x80, 0x80, 0x50));
    }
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

struct gfx_rect field_inner(struct gfx_rect r)
{
    return gfx_rect_make(r.x + 9, r.y + 1, r.w - 18, r.h - 2);
}

void field_click(struct text_field *f, struct gfx_rect inner, int32_t x, bool extend)
{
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

void field_draw_text(struct gfx_surface *s, struct gfx_rect inner, struct text_field *f,
                     bool focused)
{
    const struct gfx_font *font = fonts.normal;
    if (inner.w <= 2)
        return;
    int32_t y = inner.y + (inner.h - font->line_height) / 2;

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
        gfx_fill_rect(s, gfx_rect_make(x0 + a, y, b - a, font->line_height), COLOR_SELECTION);
    }
    if (f->length > 0)
        gfx_draw_text_n(s, font, x0, y, f->text, f->length, COLOR_TEXT);
    if (focused)
        gfx_draw_vline(s, x0 + cursor_x, y + 1, font->line_height - 2, COLOR_TEXT);
    s->clip = saved;
}

void field_draw(struct gfx_surface *s, struct gfx_rect r, struct text_field *f, bool focused)
{
    gfx_fill_round_rect(s, r, 6, COLOR_FIELD);
    gfx_draw_round_rect(s, r, 6, focused ? 2 : 1, focused ? COLOR_ACCENT : COLOR_FIELD_BORDER);
    field_draw_text(s, field_inner(r), f, focused);
}
