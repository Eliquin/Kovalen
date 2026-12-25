/*
 * glyphs.c - the panel's small line icons, shared with the login screen.
 * See glyphs.h. The power, wired and Wi-Fi glyphs moved here unchanged
 * from the desktop (panel.c, netstatus.c), so the panel draws the same
 * pixels as before (at k = 1 every size, place and stroke is the old
 * one: whole-pixel offsets added after the same truncation); the person
 * is new (25 December 2026), drawn in the same strokes. `k` scales the
 * whole glyph (the login screen's row draws them 25 % larger, owner).
 */
#include "look/glyphs.h"

/* A whole number of pixels for a glyph length `n` at scale k (n at 1). */
static int32_t sz(float n, float k)
{
    return (int32_t)(n * k + 0.5f);
}

void glyph_power(struct gfx_surface *s, float cx, float cy, float k, uint32_t color)
{
    const float r = 5.5f * k, from = -0.95f, to = 4.1f; /* radians; the gap is at the top */
    float px = cx + r * gfx_cos(from), py = cy + r * gfx_sin(from);
    for (int i = 1; i <= 16; i++) {
        float a = from + (to - from) * (float)i / 16.0f;
        float x = cx + r * gfx_cos(a), y = cy + r * gfx_sin(a);
        gfx_draw_line_smooth(s, px, py, x, y, 1.6f * k, color);
        px = x;
        py = y;
    }
    gfx_draw_line_smooth(s, cx, cy - 7.0f * k, cx, cy - 1.0f * k, 1.6f * k, color);
}

void glyph_wired(struct gfx_surface *s, float cx, float cy, float k, enum glyph_wired_state state,
                 uint32_t color, uint32_t dim, uint32_t cross)
{
    uint32_t c = state == GLYPH_WIRED_ONLINE ? color : dim;
    int32_t bw = sz(7, k), bh = sz(6, k);
    gfx_draw_round_rect(s, gfx_rect_make((int32_t)(cx - 3.0f * k), (int32_t)(cy - 8.0f * k), bw, bh),
                        1, 1, c);
    gfx_draw_round_rect(s, gfx_rect_make((int32_t)(cx - 9.0f * k), (int32_t)(cy + 3.0f * k), bw, bh),
                        1, 1, c);
    gfx_draw_round_rect(s, gfx_rect_make((int32_t)(cx + 3.0f * k), (int32_t)(cy + 3.0f * k), bw, bh),
                        1, 1, c);
    float w = 1.4f * k;
    gfx_draw_line_smooth(s, cx + 0.5f * k, cy - 2.0f * k, cx + 0.5f * k, cy + 0.5f * k, w, c);
    gfx_draw_line_smooth(s, cx - 5.5f * k, cy + 0.5f * k, cx + 6.5f * k, cy + 0.5f * k, w, c);
    gfx_draw_line_smooth(s, cx - 5.5f * k, cy + 0.5f * k, cx - 5.5f * k, cy + 3.0f * k, w, c);
    gfx_draw_line_smooth(s, cx + 6.5f * k, cy + 0.5f * k, cx + 6.5f * k, cy + 3.0f * k, w, c);
    if (state == GLYPH_WIRED_UNPLUGGED) {
        gfx_draw_line_smooth(s, cx + 5.0f * k, cy - 9.0f * k, cx + 10.0f * k, cy - 4.0f * k,
                             1.6f * k, cross);
        gfx_draw_line_smooth(s, cx + 10.0f * k, cy - 9.0f * k, cx + 5.0f * k, cy - 4.0f * k,
                             1.6f * k, cross);
    } else if (state == GLYPH_WIRED_LINK_UP) {
        for (int i = 0; i < 3; i++)            /* "..." getting an address */
            gfx_fill_circle(s, cx + (5.0f + (float)i * 3.0f) * k, cy - 6.0f * k, 1.0f * k, color);
    }
}

void glyph_wifi_bars(struct gfx_surface *s, float cx, float cy, float k, int lit, uint32_t color,
                     uint32_t dim)
{
    for (int i = 0; i < 4; i++) {
        int32_t h = sz((float)(3 + i * 3), k);
        struct gfx_rect r = gfx_rect_make((int32_t)(cx + (float)(-8 + i * 4) * k),
                                          (int32_t)(cy + 6.0f * k) - h, sz(3, k), h);
        gfx_fill_rect(s, r, i < lit ? color : dim);
    }
}

void glyph_wifi(struct gfx_surface *s, float cx, float cy, float k, int lit, bool busy,
                bool failed, uint32_t color, uint32_t dim, uint32_t cross)
{
    glyph_wifi_bars(s, cx, cy, k, lit, color, dim);
    if (busy) {
        for (int i = 0; i < 3; i++)            /* "..." on the way */
            gfx_fill_circle(s, cx + (-6.0f + (float)i * 3.0f) * k, cy - 6.0f * k, 1.0f * k, color);
    } else if (failed) {
        gfx_draw_line_smooth(s, cx - 9.0f * k, cy - 9.0f * k, cx - 4.0f * k, cy - 4.0f * k,
                             1.6f * k, cross);
        gfx_draw_line_smooth(s, cx - 4.0f * k, cy - 9.0f * k, cx - 9.0f * k, cy - 4.0f * k,
                             1.6f * k, cross);
    }
}

int glyph_wifi_lit(bool connected, uint32_t quality)
{
    return !connected ? 0 : quality >= 75 ? 4 : quality >= 50 ? 3 : quality >= 25 ? 2 : 1;
}

void glyph_person(struct gfx_surface *s, float cx, float cy, float k, uint32_t color)
{
    /* The ring, the head, open arms, a body and two legs apart. */
    float w = 1.6f * k;
    gfx_draw_circle(s, cx, cy, 9.0f * k, 1.4f * k, color);
    gfx_fill_circle(s, cx, cy - 4.6f * k, 1.7f * k, color);
    gfx_draw_line_smooth(s, cx - 5.0f * k, cy - 1.6f * k, cx + 5.0f * k, cy - 1.6f * k, w, color);
    gfx_draw_line_smooth(s, cx, cy - 1.6f * k, cx, cy + 2.2f * k, w, color);
    gfx_draw_line_smooth(s, cx, cy + 2.2f * k, cx - 2.8f * k, cy + 6.2f * k, w, color);
    gfx_draw_line_smooth(s, cx, cy + 2.2f * k, cx + 2.8f * k, cy + 6.2f * k, w, color);
}
