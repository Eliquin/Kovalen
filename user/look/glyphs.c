/*
 * glyphs.c - the panel's small line icons, shared with the login screen.
 * See glyphs.h. The power, wired and Wi-Fi glyphs moved here unchanged
 * from the desktop (panel.c, netstatus.c), so the panel draws the same
 * pixels as before; the person is new (25 December 2026), drawn in the
 * same strokes.
 */
#include "look/glyphs.h"

void glyph_power(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    const float r = 5.5f, from = -0.95f, to = 4.1f;     /* radians; the gap is at the top */
    float px = cx + r * gfx_cos(from), py = cy + r * gfx_sin(from);
    for (int i = 1; i <= 16; i++) {
        float a = from + (to - from) * (float)i / 16.0f;
        float x = cx + r * gfx_cos(a), y = cy + r * gfx_sin(a);
        gfx_draw_line_smooth(s, px, py, x, y, 1.6f, color);
        px = x;
        py = y;
    }
    gfx_draw_line_smooth(s, cx, cy - 7.0f, cx, cy - 1.0f, 1.6f, color);
}

void glyph_wired(struct gfx_surface *s, float cx, float cy, enum glyph_wired_state state,
                 uint32_t color, uint32_t dim, uint32_t cross)
{
    uint32_t c = state == GLYPH_WIRED_ONLINE ? color : dim;
    gfx_draw_round_rect(s, gfx_rect_make((int32_t)cx - 3, (int32_t)cy - 8, 7, 6), 1, 1, c);
    gfx_draw_round_rect(s, gfx_rect_make((int32_t)cx - 9, (int32_t)cy + 3, 7, 6), 1, 1, c);
    gfx_draw_round_rect(s, gfx_rect_make((int32_t)cx + 3, (int32_t)cy + 3, 7, 6), 1, 1, c);
    gfx_draw_line_smooth(s, cx + 0.5f, cy - 2.0f, cx + 0.5f, cy + 0.5f, 1.4f, c);
    gfx_draw_line_smooth(s, cx - 5.5f, cy + 0.5f, cx + 6.5f, cy + 0.5f, 1.4f, c);
    gfx_draw_line_smooth(s, cx - 5.5f, cy + 0.5f, cx - 5.5f, cy + 3.0f, 1.4f, c);
    gfx_draw_line_smooth(s, cx + 6.5f, cy + 0.5f, cx + 6.5f, cy + 3.0f, 1.4f, c);
    if (state == GLYPH_WIRED_UNPLUGGED) {
        gfx_draw_line_smooth(s, cx + 5.0f, cy - 9.0f, cx + 10.0f, cy - 4.0f, 1.6f, cross);
        gfx_draw_line_smooth(s, cx + 10.0f, cy - 9.0f, cx + 5.0f, cy - 4.0f, 1.6f, cross);
    } else if (state == GLYPH_WIRED_LINK_UP) {
        for (int i = 0; i < 3; i++)            /* "..." getting an address */
            gfx_fill_circle(s, cx + 5.0f + (float)i * 3.0f, cy - 6.0f, 1.0f, color);
    }
}

void glyph_wifi_bars(struct gfx_surface *s, float cx, float cy, int lit, uint32_t color,
                     uint32_t dim)
{
    for (int i = 0; i < 4; i++) {
        int32_t h = 3 + i * 3;
        struct gfx_rect r = gfx_rect_make((int32_t)cx - 8 + i * 4, (int32_t)cy + 6 - h, 3, h);
        gfx_fill_rect(s, r, i < lit ? color : dim);
    }
}

void glyph_wifi(struct gfx_surface *s, float cx, float cy, int lit, bool busy, bool failed,
                uint32_t color, uint32_t dim, uint32_t cross)
{
    glyph_wifi_bars(s, cx, cy, lit, color, dim);
    if (busy) {
        for (int i = 0; i < 3; i++)            /* "..." on the way */
            gfx_fill_circle(s, cx - 6.0f + (float)i * 3.0f, cy - 6.0f, 1.0f, color);
    } else if (failed) {
        gfx_draw_line_smooth(s, cx - 9.0f, cy - 9.0f, cx - 4.0f, cy - 4.0f, 1.6f, cross);
        gfx_draw_line_smooth(s, cx - 4.0f, cy - 9.0f, cx - 9.0f, cy - 4.0f, 1.6f, cross);
    }
}

int glyph_wifi_lit(bool connected, uint32_t quality)
{
    return !connected ? 0 : quality >= 75 ? 4 : quality >= 50 ? 3 : quality >= 25 ? 2 : 1;
}

void glyph_person(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    /* The ring, the head, open arms, a body and two legs apart. */
    gfx_draw_circle(s, cx, cy, 9.0f, 1.4f, color);
    gfx_fill_circle(s, cx, cy - 4.6f, 1.7f, color);
    gfx_draw_line_smooth(s, cx - 5.0f, cy - 1.6f, cx + 5.0f, cy - 1.6f, 1.6f, color);
    gfx_draw_line_smooth(s, cx, cy - 1.6f, cx, cy + 2.2f, 1.6f, color);
    gfx_draw_line_smooth(s, cx, cy + 2.2f, cx - 2.8f, cy + 6.2f, 1.6f, color);
    gfx_draw_line_smooth(s, cx, cy + 2.2f, cx + 2.8f, cy + 6.2f, 1.6f, color);
}
