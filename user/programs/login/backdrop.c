/*
 * backdrop.c - what the login screen (main.c) and the lock screen
 * (secure.c) draw behind their text, and the one button they share.
 *
 * WHY ONE FILE. The owner asked (25 December 2026) that the login screen's
 * sign-in sit on the desktop picture blurred "the same as the lock screen
 * login", and that its first stage show that picture sharp. So both
 * screens make their two backgrounds here, from the same picture, with the
 * same blur and the same shades: the lock screen's look is defined once,
 * and the two can't drift apart. Since 31 December 2026 (owner: "both
 * screens blurred") the curtain and the first stage use the blurred one
 * too, with the face (face.c) on it; the sharp one stays for a screen
 * without memory for the blur (drawn shaded instead).
 *
 *   sharp     the picture covering the screen, cropped to its shape. Drawn
 *             with a light shade (0x18) where asked; the blurred one is
 *             made from it.
 *   blurred   the same, made small (1/16), box-blurred three times each
 *             way, made big again, darkened (0x70): the lock screen's
 *             curtain and sign-in, the login screen's first stage and
 *             sign-in.
 *
 * The blur is made ONCE per screen size (login_backdrop_blur; both
 * screens make it before their first frame - about 20 ms at 1920 x 1080
 * on the build host, the login screen logs its own cost once), never per
 * frame: drawing a background is one copy.
 *
 * Also here: THE PALETTE - the login screen's colours, as the lock
 * screen has them, and "High contrast black" (kui's compiled-in theme,
 * TK9: no new colours) for when the person turns high contrast on from
 * the login screen's accessibility menu; THE FONTS at the chosen text
 * size; and the button the login screen's Log in, Restart and Shut down
 * share.
 *
 * No system calls here and no allocation but the surfaces' own, so the
 * host tests (tests/host/login_test.c) draw with exactly this code: the
 * golden images of the first stage and of the blur.
 */
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"     /* gfx_surface_alloc: the host test gives its own */
#include "kui/theme.h"      /* High contrast black's colours, compiled in */
#include "login.h"

/* The picture's stand-in when it can't be read, and under everything. */
#define GRADIENT_TOP    gfx_rgb(0x1B, 0x5A, 0x9C)
#define GRADIENT_BOTTOM gfx_rgb(0x0A, 0x24, 0x48)
#define SHARP_SHADE     0x18    /* the curtain's: the picture almost as it is */
#define BLURRED_SHADE   0x70    /* the sign-in's: white text reads on it      */
#define NO_BLUR_SHADE   0x90    /* the sign-in without memory for the blur    */
#define BLUR_DOWN       16      /* the blur works on a picture this much smaller */
#define BLUR_RADIUS     2
#define BLUR_PASSES     3       /* three box blurs: close to a Gaussian        */
#define BLUR_LINE_MAX   512     /* the small picture's longest line            */


void login_backdrop_free(struct login_backdrop *b)
{
    if (b->have_sharp)
        gfx_surface_free(&b->sharp);
    if (b->have_blurred)
        gfx_surface_free(&b->blurred);
    b->have_sharp = b->have_blurred = false;
}

bool login_backdrop_set(struct login_backdrop *b, const struct gfx_surface *image,
                        int32_t width, int32_t height)
{
    login_backdrop_free(b);
    if (gfx_surface_alloc(&b->sharp, width, height) < 0)
        return false;
    b->have_sharp = true;
    struct gfx_rect all = gfx_surface_rect(&b->sharp);
    gfx_fill_gradient(&b->sharp, all, GRADIENT_TOP, GRADIENT_BOTTOM, GFX_VERTICAL);
    if (image == NULL || image->width <= 0 || image->height <= 0)
        return true;
    /* Cover the screen, cropped to its shape. */
    struct gfx_rect src = gfx_surface_rect(image);
    int64_t lhs = (int64_t)image->width * height;
    int64_t rhs = (int64_t)image->height * width;
    if (lhs > rhs) {
        int32_t w = (int32_t)(rhs / height);
        src = gfx_rect_make((image->width - w) / 2, 0, w, image->height);
    } else if (lhs < rhs) {
        int32_t h = (int32_t)(lhs / width);
        src = gfx_rect_make(0, (image->height - h) / 2, image->width, h);
    }
    if (src.w > 0 && src.h > 0)
        gfx_blit_scaled(&b->sharp, all, image, src, GFX_SCALE_SMOOTH);
    return true;
}

/* One pass of a box blur, radius r, along the rows or the columns. Lines
 * longer than BLUR_LINE_MAX are left as they are (the small picture of a
 * screen 8192 pixels wide still fits). */
static void box_pass(struct gfx_surface *s, int32_t r, bool rows)
{
    int32_t lines = rows ? s->height : s->width;
    int32_t len = rows ? s->width : s->height;
    int32_t step = rows ? 1 : s->stride;
    uint32_t line[BLUR_LINE_MAX];
    if (len > BLUR_LINE_MAX || len <= 0)
        return;
    for (int32_t l = 0; l < lines; l++) {
        uint32_t *p = rows ? s->pixels + l * s->stride : s->pixels + l;
        for (int32_t i = 0; i < len; i++)
            line[i] = p[i * step];
        uint32_t sum[3] = { 0, 0, 0 };
        int32_t n = 2 * r + 1;
        for (int32_t k = -r; k <= r; k++) {
            uint32_t c = line[k < 0 ? 0 : k >= len ? len - 1 : k];
            sum[0] += (c >> 16) & 0xFF; sum[1] += (c >> 8) & 0xFF; sum[2] += c & 0xFF;
        }
        for (int32_t i = 0; i < len; i++) {
            p[i * step] = 0xFF000000u | (sum[0] / n) << 16 | (sum[1] / n) << 8 | sum[2] / n;
            uint32_t out = line[i - r < 0 ? 0 : i - r];
            uint32_t in = line[i + r + 1 >= len ? len - 1 : i + r + 1];
            sum[0] += ((in >> 16) & 0xFF) - ((out >> 16) & 0xFF);
            sum[1] += ((in >> 8) & 0xFF) - ((out >> 8) & 0xFF);
            sum[2] += (in & 0xFF) - (out & 0xFF);
        }
    }
}

bool login_backdrop_blur(struct login_backdrop *b)
{
    if (b->have_blurred)
        return true;                    /* made once per size */
    if (!b->have_sharp)
        return false;
    int32_t tw = (b->sharp.width + BLUR_DOWN - 1) / BLUR_DOWN;
    int32_t th = (b->sharp.height + BLUR_DOWN - 1) / BLUR_DOWN;
    struct gfx_surface tiny;
    if (gfx_surface_alloc(&tiny, tw, th) < 0)
        return false;
    if (gfx_surface_alloc(&b->blurred, b->sharp.width, b->sharp.height) < 0) {
        gfx_surface_free(&tiny);
        return false;
    }
    gfx_blit_scaled(&tiny, gfx_surface_rect(&tiny), &b->sharp, gfx_surface_rect(&b->sharp),
                    GFX_SCALE_SMOOTH);
    for (int i = 0; i < BLUR_PASSES; i++) {
        box_pass(&tiny, BLUR_RADIUS, true);
        box_pass(&tiny, BLUR_RADIUS, false);
    }
    gfx_blit_scaled(&b->blurred, gfx_surface_rect(&b->blurred), &tiny, gfx_surface_rect(&tiny),
                    GFX_SCALE_SMOOTH);
    gfx_fill_rect(&b->blurred, gfx_surface_rect(&b->blurred), gfx_rgba(0, 0, 0, BLURRED_SHADE));
    gfx_surface_free(&tiny);
    b->have_blurred = true;
    return true;
}

void login_draw_backdrop(struct gfx_surface *s, const struct login_backdrop *b, bool blurred)
{
    if (blurred && b->have_blurred) {
        gfx_blit(s, 0, 0, &b->blurred, gfx_surface_rect(&b->blurred));
    } else if (b->have_sharp) {
        gfx_blit(s, 0, 0, &b->sharp, gfx_surface_rect(&b->sharp));
        gfx_fill_rect(s, gfx_surface_rect(s),
                      gfx_rgba(0, 0, 0, blurred ? NO_BLUR_SHADE : SHARP_SHADE));
    } else {
        gfx_fill_gradient(s, gfx_surface_rect(s), GRADIENT_TOP, GRADIENT_BOTTOM, GFX_VERTICAL);
    }
}

/* ----------------------------------------------------------- palette -- */

void login_palette_get(struct login_palette *p, bool high_contrast)
{
    if (!high_contrast) {
        /* The lock screen's colours (secure.c) on the picture; menus in the
         * desktop's dark flyout (the dark theme's tokens). */
        const struct kui_theme *dark = kui_theme_builtin();
        *p = (struct login_palette){
            .high_contrast = false,
            .window = gfx_rgb(0x12, 0x3C, 0x6E),
            .text = gfx_rgb(0xFF, 0xFF, 0xFF),
            .text_dim = gfx_rgb(0xC5, 0xC5, 0xC5),
            .alarm = gfx_rgb(0xFF, 0x8A, 0x80),
            .accent = gfx_rgb(0x2D, 0x7D, 0xD2),
            .accent_hot = gfx_rgb(0x3A, 0x8C, 0xE0),
            .on_accent = gfx_rgb(0xFF, 0xFF, 0xFF),
            .off = gfx_rgba(255, 255, 255, 0x20),
            .face = gfx_rgba(255, 255, 255, 40),
            .face_hot = gfx_rgba(255, 255, 255, 70),
            .edge = gfx_rgba(255, 255, 255, 110),
            .ring = gfx_rgba(255, 255, 255, 0x90),
            .field = gfx_rgba(255, 255, 255, 0x22),
            .field_edge = gfx_rgba(255, 255, 255, 0x50),
            .avatar_edge = gfx_rgba(255, 255, 255, 0x60),
            .pill_hot = gfx_rgba(255, 255, 255, 0x28),
            .flyout = dark->color[KUI_C_FLYOUT],
            .flyout_edge = dark->color[KUI_C_CARD_BORDER],
            .item_hot = dark->color[KUI_C_HOVER],
            .item_hot_text = dark->color[KUI_C_TEXT],
            .glyph_dim = gfx_rgba(255, 255, 255, 0x80),
            .track = gfx_rgba(255, 255, 255, 0x28),
            .track_fill = gfx_rgba(255, 255, 255, 0xB8),
            .cross = gfx_rgb(0xFF, 0x5A, 0x4A),
        };
        return;
    }
    /* High contrast black: a black ground and no picture, white text and
     * edges, a cyan accent with black on it, a yellow focus ring, green
     * for what can't be used yet, solid faces (nothing see-through). */
    const struct kui_theme *hc = kui_theme_builtin_high_contrast();
    *p = (struct login_palette){
        .high_contrast = true,
        .window = hc->color[KUI_C_WINDOW],
        .text = hc->color[KUI_C_TEXT],
        .text_dim = hc->color[KUI_C_TEXT_2],
        .alarm = hc->color[KUI_C_DANGER],
        .accent = hc->color[KUI_C_ACCENT],
        .accent_hot = hc->color[KUI_C_ACCENT_HOVER],
        .on_accent = hc->color[KUI_C_ON_ACCENT],
        .off = hc->color[KUI_C_DISABLED],
        .face = hc->color[KUI_C_WINDOW],
        .face_hot = hc->color[KUI_C_HOVER],
        .edge = hc->color[KUI_C_CARD_BORDER],
        .ring = hc->color[KUI_C_FOCUS_RING],
        .field = hc->color[KUI_C_WINDOW],
        .field_edge = hc->color[KUI_C_CARD_BORDER],
        .avatar_edge = hc->color[KUI_C_CARD_BORDER],
        .pill_hot = hc->color[KUI_C_HOVER],
        .flyout = hc->color[KUI_C_FLYOUT],
        .flyout_edge = hc->color[KUI_C_CARD_BORDER],
        .item_hot = hc->color[KUI_C_MENU_HOVER],
        .item_hot_text = hc->color[KUI_C_ON_ACCENT],
        .glyph_dim = hc->color[KUI_C_TEXT],
        .track = hc->color[KUI_C_SLIDER_TRACK],
        .track_fill = hc->color[KUI_C_ACCENT],
        .cross = hc->color[KUI_C_DANGER],
    };
}

/* ------------------------------------------------------------- fonts -- */

uint32_t login_text_size(uint32_t percent)
{
    return percent == 125 || percent == 150 ? percent : 100;
}

int32_t login_px(uint32_t percent, int32_t px)
{
    return (int32_t)(((int64_t)px * login_text_size(percent) + 50) / 100);
}

void login_fonts_get(struct login_fonts *f, uint32_t percent)
{
    /* As kui scales its fonts for the text size (kui_theme_set_text_size):
     * the size times the percentage, the nearest size the font file has. */
    f->percent = login_text_size(percent);
    f->small = gfx_font_get(GFX_FONT_SANS, login_px(f->percent, 13));
    f->body = gfx_font_get(GFX_FONT_SANS, login_px(f->percent, 16));
    f->large = gfx_font_get(GFX_FONT_SANS, login_px(f->percent, 20));
    f->huge = gfx_font_get(GFX_FONT_SANS, login_px(f->percent, 28));
    f->bold = gfx_font_get(GFX_FONT_SANS_BOLD, login_px(f->percent, 16));
}

/* ------------------------------------------------------------ button -- */

void login_draw_button(struct gfx_surface *s, const struct login_palette *p,
                       const struct gfx_font *font, struct gfx_rect r, const char *text, bool hot,
                       bool ring)
{
    gfx_fill_round_rect(s, r, 6, hot ? p->face_hot : p->face);
    gfx_draw_round_rect(s, r, 6, p->high_contrast ? 2 : 1, p->edge);
    if (ring)
        login_draw_ring(s, p, r);
    gfx_draw_text_in(s, font, r, text, GFX_ALIGN_CENTER, p->text);
}

void login_draw_ring(struct gfx_surface *s, const struct login_palette *p, struct gfx_rect r)
{
    /* The focus ring: the lock screen's chosen-item outline (secure.c's
     * menu) - High contrast black's yellow there - a little outside. */
    struct gfx_rect o = gfx_rect_make(r.x - LOGIN_RING_GAP, r.y - LOGIN_RING_GAP,
                                      r.w + 2 * LOGIN_RING_GAP, r.h + 2 * LOGIN_RING_GAP);
    gfx_draw_round_rect(s, o, 6 + LOGIN_RING_GAP, 2, p->ring);
}

void login_draw_ground(struct gfx_surface *s, const struct login_backdrop *b,
                       const struct login_palette *p, bool blurred)
{
    if (p->high_contrast)
        gfx_clear(s, p->window);        /* no picture behind the text */
    else
        login_draw_backdrop(s, b, blurred);
}
