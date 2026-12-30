/*
 * paint.c - how the Virtual Keyboard's keys and status line are drawn
 * (the owner's design A and C pictures, December 2026), with the theme's
 * colours only, so the dark, light and high-contrast themes, the accent,
 * the scale and the text size all apply.
 *
 *   a key        a rounded face (button colour; hovered: button-hover;
 *                pressed: the accent's pressed colour with on-accent text),
 *                its label from the layout (a symbol key's other character
 *                small in the corner, a pad key's other use small under);
 *                a held modifier tinted (row-selected) with an accent edge
 *                and a bar; a lock key's light; hover-to-type's progress
 *   status       a dot (good: keys go to a window; warning: keys off),
 *                "Types into" and the window's title, or "Keys off:" and
 *                the desktop's reason; the layout's name in a pill
 */
#include "vkeyboard.h"
#include "kui/theme.h"
#include "gfx/font.h"
#include "wm/wm.h"

#define C(tok) kui_theme_color(theme, KUI_C_##tok)

static bool high_contrast(const struct kui_theme *theme)
{
    return theme != NULL && (theme->flags & KUI_THEME_HIGH_CONTRAST) != 0;
}

/* The person's text size, as a factor on the key's own sizes: the body
 * font's size over its 13 points (Settings > Accessibility > Text size). */
static int32_t text_size(const struct kui_theme *theme, int32_t px)
{
    int32_t body = theme != NULL ? theme->font[KUI_F_BODY].size : 13;
    if (body < 8 || body > 40)
        body = 13;
    int32_t v = px * body / 13;
    return v < 6 ? 6 : v > 120 ? 120 : v;
}

static void icon(struct gfx_surface *s, uint8_t which, float cx, float cy, float u, uint32_t c)
{
    float w = u < 0.9f ? 1.4f : 1.7f * u;
    float d = 6.0f * u;
    switch (which) {
    case VK_ICON_BACKSPACE:
        gfx_draw_line_smooth(s, cx - d, cy, cx + d, cy, w, c);
        gfx_draw_line_smooth(s, cx - d, cy, cx - d + 4 * u, cy - 4 * u, w, c);
        gfx_draw_line_smooth(s, cx - d, cy, cx - d + 4 * u, cy + 4 * u, w, c);
        break;
    case VK_ICON_ENTER:
        gfx_draw_line_smooth(s, cx + d, cy - 5 * u, cx + d, cy + 2 * u, w, c);
        gfx_draw_line_smooth(s, cx + d, cy + 2 * u, cx - d, cy + 2 * u, w, c);
        gfx_draw_line_smooth(s, cx - d, cy + 2 * u, cx - d + 4 * u, cy - 2 * u, w, c);
        gfx_draw_line_smooth(s, cx - d, cy + 2 * u, cx - d + 4 * u, cy + 6 * u, w, c);
        break;
    case VK_ICON_SHIFT: {
        float a = 7 * u, h = 3.5f * u;
        gfx_draw_line_smooth(s, cx, cy - a, cx - a, cy, w, c);
        gfx_draw_line_smooth(s, cx, cy - a, cx + a, cy, w, c);
        gfx_draw_line_smooth(s, cx - a, cy, cx - h, cy, w, c);
        gfx_draw_line_smooth(s, cx + a, cy, cx + h, cy, w, c);
        gfx_draw_line_smooth(s, cx - h, cy, cx - h, cy + a, w, c);
        gfx_draw_line_smooth(s, cx + h, cy, cx + h, cy + a, w, c);
        gfx_draw_line_smooth(s, cx - h, cy + a, cx + h, cy + a, w, c);
        break;
    }
    case VK_ICON_TAB:
        gfx_draw_line_smooth(s, cx - d, cy, cx + d, cy, w, c);
        gfx_draw_line_smooth(s, cx + d, cy, cx + d - 4 * u, cy - 4 * u, w, c);
        gfx_draw_line_smooth(s, cx + d, cy, cx + d - 4 * u, cy + 4 * u, w, c);
        gfx_draw_line_smooth(s, cx + d + 2 * u, cy - 5 * u, cx + d + 2 * u, cy + 5 * u, w, c);
        break;
    case VK_ICON_LEFT: case VK_ICON_RIGHT: case VK_ICON_UP: case VK_ICON_DOWN: {
        float a = 5 * u;
        float dx = which == VK_ICON_LEFT ? -1 : which == VK_ICON_RIGHT ? 1 : 0;
        float dy = which == VK_ICON_UP ? -1 : which == VK_ICON_DOWN ? 1 : 0;
        float tx = cx + dx * a, ty = cy + dy * a;
        gfx_draw_line_smooth(s, cx - dx * a, cy - dy * a, tx, ty, w, c);
        gfx_draw_line_smooth(s, tx, ty, tx - dx * 4 * u + dy * 4 * u, ty - dy * 4 * u + dx * 4 * u,
                             w, c);
        gfx_draw_line_smooth(s, tx, ty, tx - dx * 4 * u - dy * 4 * u, ty - dy * 4 * u - dx * 4 * u,
                             w, c);
        break;
    }
    case VK_ICON_SUPER: {
        /* the Applications grid: 2 x 2 rounded squares */
        int q = (int)(5 * u + 0.5f), g = (int)(2 * u + 0.5f);
        for (int i = 0; i < 4; i++) {
            int x = (int)cx - q - g / 2 + (i % 2) * (q + g);
            int y = (int)cy - q - g / 2 + (i / 2) * (q + g);
            gfx_draw_round_rect(s, gfx_rect_make(x, y, q, q), 1, 1, c);
        }
        break;
    }
    case VK_ICON_MENU:
        for (int i = -1; i <= 1; i++)
            gfx_draw_line_smooth(s, cx - 6 * u, cy + i * 4 * u, cx + 6 * u, cy + i * 4 * u, w, c);
        break;
    default:
        break;
    }
}

void vk_paint_key(void *user, struct gfx_surface *s, struct gfx_rect cell,
                  const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)scale;
    const struct vk_face *f = user;
    const struct vk_app *a = f->app;
    if (f->index >= a->board.key_count)
        return;
    const struct vk_key *k = &a->board.keys[f->index];
    bool hc = high_contrast(theme);
    /* the face: the cell less a gap shared round it (a ninth of a key) */
    int32_t side = cell.w < cell.h ? cell.w : cell.h;
    int32_t gap = (side * 5 + 23) / 46;
    if (gap < 2)
        gap = 2;
    struct gfx_rect r = gfx_rect_make(cell.x + gap / 2, cell.y + gap / 2, cell.w - gap,
                                      cell.h - gap);
    if (r.w < 4 || r.h < 4)
        return;
    int32_t radius = (side * 6 + 23) / 46;
    if (radius < 2)
        radius = 2;
    bool off = (f->flags & VKF_OFF) != 0;
    bool down = !off && ((f->flags & VKF_DOWN) || (state & KUI_ST_PRESSED));
    bool hot = !off && ((state & KUI_ST_HOT) || (f->flags & VKF_DWELL));
    bool hold = (f->flags & (VKF_HELD | VKF_LOCKED)) != 0;
    bool lit = (f->flags & VKF_LIT) != 0;
    bool dim = off || (f->flags & VKF_DIM);

    uint32_t face = down ? C(ACCENT_PRESSED) : hot ? C(BUTTON_HOVER) : C(BUTTON);
    uint32_t text = down ? C(ON_ACCENT) : C(TEXT);
    if (!down && hold) {
        face = hc ? C(BUTTON_HOVER) : C(ROW_SELECTED);
        text = C(TEXT);
    }
    if (k->kind == VK_FKEY && !down)
        text = C(TEXT_2);
    if (dim && !down)
        text = C(DISABLED);
    gfx_fill_round_rect(s, r, radius, face);
    gfx_draw_round_rect(s, r, radius, 1, hold && !down ? C(ACCENT) : C(SEPARATOR));
    if (hc && hold && !down)
        gfx_draw_round_rect(s, gfx_rect_inset(r, -1), radius > 1 ? radius - 1 : 1, 1, C(ACCENT));

    /* sizes from the key's height (the design: 41-pixel faces with 16,
     * 13 and 11-pixel text), times the person's text size */
    /* a tall key (the number pad's + and Enter) is sized as one row */
    int32_t ref = r.h > r.w * 41 / 32 ? r.w * 41 / 32 : r.h;
    int32_t big = text_size(theme, ref * 16 / 41), word = text_size(theme, ref * 13 / 41),
            small = text_size(theme, ref * 11 / 41);
    float u = ref / 41.0f;
    if (u < 0.6f)
        u = 0.6f;
    int32_t cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    bool fn_shown = (a->engine.fn != VK_OFF) && k->fn_word != NULL;
    if (k->icon != VK_ICON_NONE && !fn_shown) {
        const char *word_label = k->word;
        bool with_word = word_label != NULL && word_label[0] != '\0' && r.w >= r.h * 13 / 10 &&
                         k->kind != VK_MOD;
        if (with_word) {
            const struct gfx_font *font = gfx_font_get(GFX_FONT_SANS, word);
            int32_t tw = gfx_text_width(font, word_label);
            int32_t iw = (int32_t)(16 * u);
            int32_t x = cx - (tw + iw + 8) / 2;
            icon(s, k->icon, x + iw / 2.0f, cy, u, text);
            gfx_draw_text_in(s, font, gfx_rect_make(x + iw + 8, r.y, tw + 2, r.h), word_label,
                             GFX_ALIGN_LEFT, text);
        } else if (k->kind == VK_MOD && word_label != NULL && r.w >= r.h * 2) {
            /* Shift: the arrow and the word */
            const struct gfx_font *font = gfx_font_get(GFX_FONT_SANS, word);
            int32_t tw = gfx_text_width(font, f->label);
            int32_t iw = (int32_t)(16 * u);
            int32_t x = cx - (tw + iw + 8) / 2;
            icon(s, k->icon, x + iw / 2.0f, cy, u, text);
            gfx_draw_text_in(s, font, gfx_rect_make(x + iw + 8, r.y, tw + 2, r.h), f->label,
                             GFX_ALIGN_LEFT, text);
        } else {
            icon(s, k->icon, cx, cy, u, text);
        }
    } else if (f->label[0] != '\0') {
        size_t len = strlen(f->label);
        bool is_word = k->kind == VK_WORD || k->kind == VK_MOD || k->kind == VK_LOCK ||
                       k->kind == VK_FKEY || k->kind == VK_FN || fn_shown || len > 4 ||
                       (k->kind == VK_PAD && len > 1 && f->label[0] > '9');
        const struct gfx_font *font = gfx_font_get(GFX_FONT_SANS, is_word ? word : big);
        struct gfx_rect lr = r;
        bool pad = k->kind == VK_PAD && f->small[0] != '\0';
        if (f->small[0] != '\0' && !fn_shown)
            lr.y += pad ? -r.h / 8 : r.h / 8;
        if (k->kind == VK_LOCK)
            lr.y += r.h / 10;
        gfx_draw_text_in(s, font, lr, f->label, GFX_ALIGN_CENTER, text);
    }
    if (f->small[0] != '\0' && !fn_shown) {
        const struct gfx_font *font = gfx_font_get(GFX_FONT_SANS, small);
        uint32_t cc = down ? C(ON_ACCENT) : dim ? C(DISABLED) : C(TEXT_3);
        if (k->kind == VK_PAD)
            gfx_draw_text_in(s, font, gfx_rect_make(r.x, r.y + r.h - font->line_height - 3, r.w,
                                                    font->line_height),
                             f->small, GFX_ALIGN_CENTER, cc);
        else
            gfx_draw_text(s, font, r.x + (int32_t)(6 * u), r.y + (int32_t)(3 * u), f->small, cc);
    }
    /* a lock key's light */
    if (k->kind == VK_LOCK) {
        int32_t d = (int32_t)(6 * u);
        struct gfx_rect led = gfx_rect_make(r.x + r.w / 2 - 2 * d, r.y + (int32_t)(6 * u), 4 * d,
                                            (int32_t)(3 * u + 0.5f) > 1 ? (int32_t)(3 * u + 0.5f)
                                                                        : 2);
        gfx_fill_round_rect(s, led, 2, lit ? (down ? C(ON_ACCENT) : C(ACCENT)) : C(SLIDER_TRACK));
    }
    /* a held modifier's bar (it also tells it apart in high contrast) */
    if (hold && !down) {
        int32_t bw = r.w / 3, bh = (int32_t)(3 * u + 0.5f);
        if (bh < 2)
            bh = 2;
        if (f->flags & VKF_LOCKED)
            bw = r.w / 2;               /* locked: a longer bar */
        gfx_fill_round_rect(s, gfx_rect_make(r.x + (r.w - bw) / 2, r.y + r.h - bh - (int32_t)(4 * u),
                                             bw, bh), 1, C(ACCENT));
    }
    /* hover to type: how far it has run */
    if (f->flags & VKF_DWELL) {
        int32_t bh = (int32_t)(4 * u + 0.5f), inset = (int32_t)(5 * u);
        if (bh < 2)
            bh = 2;
        struct gfx_rect track = gfx_rect_make(r.x + inset, r.y + r.h - bh - inset,
                                              r.w - 2 * inset, bh);
        gfx_fill_round_rect(s, track, bh / 2, C(PROGRESS_TRACK));
        track.w = (int32_t)((int64_t)track.w * f->dwell_permille / 1000);
        if (track.w > 0)
            gfx_fill_round_rect(s, track, bh / 2, C(ACCENT));
    }
}

void vk_paint_status(void *user, struct gfx_surface *s, struct gfx_rect r,
                     const struct kui_theme *theme, uint32_t scale)
{
    const struct vk_app *a = user;
    const struct gfx_font *font = kui_theme_font(theme, KUI_F_BODY, scale);
    const struct gfx_font *bold = kui_theme_font(theme, KUI_F_STRONG, scale);
    bool on = a->told && a->reason == WM_KEYS_ON;
    int32_t dot = kui_scaled(8, scale);
    int32_t x = r.x + kui_scaled(2, scale);
    float cy = r.y + r.h / 2.0f;
    gfx_fill_circle(s, x + dot / 2.0f, cy, dot / 2.0f, on ? C(GOOD) : C(WARNING));
    x += dot + kui_scaled(8, scale);
    /* the layout's pill at the right */
    int32_t pill_w = gfx_text_width(font, a->layout) + kui_scaled(12, scale);
    int32_t pill_h = font->line_height + kui_scaled(4, scale);
    struct gfx_rect pill = gfx_rect_make(r.x + r.w - pill_w - kui_scaled(4, scale),
                                         r.y + (r.h - pill_h) / 2, pill_w, pill_h);
    int32_t right = pill.x - kui_scaled(8, scale);
    if (pill.x > x + kui_scaled(60, scale)) {
        gfx_draw_round_rect(s, pill, kui_scaled(4, scale), 1, C(TEXT_3));
        gfx_draw_text_in(s, font, pill, a->layout, GFX_ALIGN_CENTER, C(TEXT_2));
    } else {
        right = r.x + r.w;
    }
    const char *lead = !a->told ? "Waiting for the desktop" : on ? "Types into " : "Keys off: ";
    const char *what = !a->told ? "" : on ? a->target : a->reason_text;
    int32_t lead_w = gfx_text_width(font, lead);
    if (x + lead_w > right)
        return;
    gfx_draw_text_in(s, font, gfx_rect_make(x, r.y, lead_w + 2, r.h), lead, GFX_ALIGN_LEFT,
                     C(TEXT_2));
    x += lead_w + (on ? kui_scaled(4, scale) : 0);
    if (x < right && what[0] != '\0')
        gfx_draw_text_fit(s, bold, x, r.y + (r.h - bold->line_height) / 2, what, right - x,
                          C(TEXT));
}

/* K786: six dots, two columns of three, in the middle of the grip. */
void vk_paint_grip(void *user, struct gfx_surface *s, struct gfx_rect r,
                   const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    float dot = kui_scaled(3, scale) / 2.0f, step = (float)kui_scaled(6, scale);
    float cx = r.x + r.w / 2.0f, cy = r.y + r.h / 2.0f;
    uint32_t c = high_contrast(theme) ? C(TEXT) : C(TEXT_3);
    for (int col = 0; col < 2; col++)
        for (int row = -1; row <= 1; row++)
            gfx_fill_circle(s, cx + (col == 0 ? -step / 2 : step / 2), cy + row * step, dot, c);
}

/* K786: a short rounded bar across the middle of the docked edge. */
void vk_paint_edge(void *user, struct gfx_surface *s, struct gfx_rect r,
                   const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    int32_t w = kui_scaled(40, scale), h = kui_scaled(4, scale);
    struct gfx_rect bar = gfx_rect_make(r.x + (r.w - w) / 2, r.y + (r.h - h) / 2, w, h);
    gfx_fill_round_rect(s, bar, h / 2, high_contrast(theme) ? C(TEXT) : C(TEXT_3));
}
