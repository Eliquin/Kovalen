/*
 * shortcut_badge.c - the mark that says "this is a shortcut": a small
 * white rounded tile with a curved arrow in the accent colour, at the
 * bottom left of the target's icon (the owner chose this look, "A", 25
 * December 2026). Files and the desktop both draw it from here, so it
 * looks the same in both. Kept apart from shortcut.c so programs that
 * read shortcuts without drawing (the shell's commands) don't pull in
 * the graphics library.
 *
 * Drawn as two parts so a toolkit can tint each one: the tile (filled
 * rounded square) and the arrow (a quarter arc rising from the lower
 * left, then pointing up and to the right, with a two-stroke head).
 * Both are scaled to `size` pixels; on a 48-pixel icon the badge is 18.
 */
#include "fileops/fileops.h"
#include "gfx/gfx.h"

void shortcut_badge_tile(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                         uint32_t color)
{
    if (size < 4)
        return;
    int32_t radius = size / 4 > 1 ? size / 4 : 1;
    gfx_fill_round_rect(s, (struct gfx_rect){ x, y, size, size }, radius, color);
}

void shortcut_badge_arrow(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                          uint32_t color)
{
    if (size < 4)
        return;
    /* On a 20-unit grid inside the tile. */
    float u = (float)size / 20.0f, w = u * 2.4f;
    if (w < 1.0f)
        w = 1.0f;
#define P(v) ((float)(v) * u)
    /* The curve: from (5, 16) up and round to (14, 7), as eight straight
     * pieces of a quarter circle centred on (14, 16), radius 9. */
    static const float cosines[9] = { 1.0f, 0.9808f, 0.9239f, 0.8315f, 0.7071f,
                                      0.5556f, 0.3827f, 0.1951f, 0.0f };
    float px = (float)x + P(14 - 9), py = (float)y + P(16);
    for (int i = 1; i <= 8; i++) {
        float c = cosines[i], sn = cosines[8 - i];
        float nx = (float)x + P(14) - P(9) * c, ny = (float)y + P(16) - P(9) * sn;
        gfx_draw_line_smooth(s, px, py, nx, ny, w, color);
        px = nx;
        py = ny;
    }
    /* The head at (15.5, 7): one stroke back up-left, one back down. */
    float hx = (float)x + P(15.5), hy = (float)y + P(7);
    gfx_draw_line_smooth(s, (float)x + P(12.5), hy, hx, hy, w, color);
    gfx_draw_line_smooth(s, hx, hy, (float)x + P(11.5), (float)y + P(3), w, color);
    gfx_draw_line_smooth(s, hx, hy, (float)x + P(11.5), (float)y + P(11), w, color);
#undef P
}

void shortcut_badge_draw(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                         uint32_t accent)
{
    shortcut_badge_tile(s, x, y, size, gfx_rgb(0xFF, 0xFF, 0xFF));
    shortcut_badge_arrow(s, x, y, size, accent);
}
