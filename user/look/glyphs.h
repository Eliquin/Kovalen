/*
 * glyphs.h - the panel's small line icons (power, wired network, Wi-Fi
 * bars) and the login screen's accessibility person, drawn from code.
 *
 * WHY HERE. The desktop's panel drew them inside the desktop program; the
 * login screen's corner row (owner, 25 December 2026) shows the same
 * icons, so they live here once and both draw them: the panel's look and
 * the login screen's can't drift apart. Each glyph is about 20 x 20
 * pixels around (cx, cy) at scale k = 1 (`k` scales all of it: the panel
 * draws 1, the login screen's row 1.25 times its text size), in the
 * colours the caller gives (the panel
 * passes its theme's, the login screen its own or High contrast black's),
 * and keeps no state: pure drawing, so host tests draw them too.
 */
#ifndef LOOK_GLYPHS_H
#define LOOK_GLYPHS_H

#include <stdbool.h>
#include <stdint.h>
#include "gfx/gfx.h"

/* The power symbol: a ring open at the top, and a stroke into it. */
void glyph_power(struct gfx_surface *s, float cx, float cy, float k, uint32_t color);

/* The wired network: three boxes joined. */
enum glyph_wired_state {
    GLYPH_WIRED_ONLINE,                 /* `color`                               */
    GLYPH_WIRED_LINK_UP,                /* `dim`, with "..." (getting an address) */
    GLYPH_WIRED_UNPLUGGED,              /* `dim`, with a red cross (no cable,
                                           or no adapter)                      */
};
void glyph_wired(struct gfx_surface *s, float cx, float cy, float k, enum glyph_wired_state state,
                 uint32_t color, uint32_t dim, uint32_t cross);

/* Four bars rising to the right; `lit` (0..4) of them in `color`, the
 * rest in `dim`. */
void glyph_wifi_bars(struct gfx_surface *s, float cx, float cy, float k, int lit, uint32_t color,
                     uint32_t dim);
/* Wi-Fi in the panel's way: the bars, with "..." while `busy` (joining,
 * or joined but not online) or a red cross when `failed`. */
void glyph_wifi(struct gfx_surface *s, float cx, float cy, float k, int lit, bool busy,
                bool failed, uint32_t color, uint32_t dim, uint32_t cross);

/* The signal bars for a quality of 0..100 (what the panel shows). */
int glyph_wifi_lit(bool connected, uint32_t quality);

/* Accessibility: a person standing with open arms, a ring around - drawn
 * for Kovalen in the panel's line style (1.6-pixel strokes). */
void glyph_person(struct gfx_surface *s, float cx, float cy, float k, uint32_t color);

/* The Applications launcher's toolbar (K1030; Settings shows them next to
 * their switches): a house, a magnifier, a gear and a padlock. */
void glyph_home(struct gfx_surface *s, float cx, float cy, float k, uint32_t color);
void glyph_search(struct gfx_surface *s, float cx, float cy, float k, uint32_t color);
void glyph_gear(struct gfx_surface *s, float cx, float cy, float k, uint32_t color);
void glyph_padlock(struct gfx_surface *s, float cx, float cy, float k, uint32_t color);

#endif
