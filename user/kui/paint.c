/*
 * paint.c - drawing a frame's elements from the theme's tokens, and the
 * hash of how each one looks (for the diff in core.c).
 *
 * The shapes are look.c's (docs/DEFAULT_LOOK.md decided them: look_button
 * for buttons, look_focus_ring for the ring, the thin overlay scroll bar),
 * with every colour and size taken from the theme instead of look.h's
 * constants, so the same code draws the dark and the light theme. Sizes
 * are points scaled with kui__px.
 *
 * Painting an area: the area is cleared to the window colour, then every
 * element that shows in it is drawn in the tree's order (a parent before
 * its children, so children are on top), clipped to the area and to what
 * its ancestors let it show. Scroll bars and the focus ring are drawn
 * after an element's children, so nothing covers them.
 */
#include "kui/internal.h"
#include "gfx/font.h"

/* ------------------------------------------------------------ tokens -- */

const struct gfx_font *kui__font(const struct kui_ui *ui, const struct kui_node *n)
{
    enum kui_font_token t = n->p.font != 0 ? (enum kui_font_token)(n->p.font - 1) : KUI_F_BODY;
    const struct kui_font_spec *spec = &ui->theme.font[t];
    enum gfx_font_style style = spec->style == KUI_FONT_SANS_BOLD ? GFX_FONT_SANS_BOLD
                              : spec->style == KUI_FONT_MONO ? GFX_FONT_MONO : GFX_FONT_SANS;
    return gfx_font_get(style, kui__px(ui, spec->size));
}

uint32_t kui__color(const struct kui_ui *ui, struct kui_color c, uint32_t fallback)
{
    if (c.kind == 1)
        return c.value < KUI_COLOR_COUNT ? ui->theme.color[c.value] : fallback;
    if (c.kind == 2)
        return c.value;
    return fallback;
}

static uint32_t token(const struct kui_ui *ui, enum kui_color_token t)
{
    return ui->theme.color[t];
}

static int32_t size(const struct kui_ui *ui, enum kui_size_token t)
{
    return kui__px(ui, ui->theme.size[t]);
}

/* ------------------------------------------------------------- state -- */

#define STATE_HOT     (1u << 0)
#define STATE_DOWN    (1u << 1)
#define STATE_RING    (1u << 2)

static uint32_t state_of(const struct kui_ui *ui, const struct kui_node *n)
{
    uint32_t state = 0;
    if (n->id == ui->hot)
        state |= STATE_HOT;
    if (n->id == ui->pressed && n->id == ui->hot)
        state |= STATE_DOWN;
    if (n->id == ui->focus && ui->focus_visible && ui->window_active)
        state |= STATE_RING;
    return state;
}

/* ------------------------------------------------------------ the hash -- */

struct hasher {
    uint64_t h;
};

static void put(struct hasher *k, const void *data, size_t length)
{
    const uint8_t *b = data;
    for (size_t i = 0; i < length; i++) {
        k->h ^= b[i];
        k->h *= 0x100000001B3ull;
    }
}

static void put32(struct hasher *k, uint32_t v)
{
    put(k, &v, sizeof v);
}

uint64_t kui__look(const struct kui_ui *ui, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
    struct hasher k = { 0xCBF29CE484222325ull };
    put32(&k, n->kind);
    put32(&k, n->p.flags);
    put32(&k, n->p.style);
    put32(&k, n->p.font);
    put32(&k, n->p.text_align);
    put32(&k, n->p.radius);
    put32(&k, kui__color(ui, n->p.background, 0));
    put32(&k, kui__color(ui, n->p.border, 0));
    put32(&k, kui__color(ui, n->p.color, 0));
    put32(&k, (uint32_t)n->r.w);
    put32(&k, (uint32_t)n->r.h);
    put32(&k, state_of(ui, n));
    put(&k, kui__text(ui, n), n->text_len);
    if (n->kind == KUI_SCROLL) {
        const struct kui_record *r = &ui->records.slots[n->record];
        put32(&k, (uint32_t)r->scroll_y);
        put32(&k, (uint32_t)n->content_h);
    }
    if (n->kind == KUI_CUSTOM) {
        uintptr_t fn = (uintptr_t)n->painter.paint, user = (uintptr_t)n->painter.user;
        put(&k, &fn, sizeof fn);
        put(&k, &user, sizeof user);
        put(&k, &n->painter.version, sizeof n->painter.version);
    }
    return k.h;
}

/* ------------------------------------------------------------ drawing -- */

/* How far outside its element the focus ring reaches (pixels). */
static int32_t ring_margin(const struct kui_ui *ui)
{
    return kui__px(ui, 3) + size(ui, KUI_S_FOCUS_RING) + 1;
}

struct gfx_rect kui__shown(const struct kui_ui *ui, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
    if (!kui__focusable(n))
        return n->vis;
    int32_t m = ring_margin(ui);
    struct gfx_rect r = gfx_rect_intersect(gfx_rect_inset(n->r, m), gfx_rect_inset(n->clip, m));
    return gfx_rect_intersect(r, gfx_rect_make(0, 0, ui->width, ui->height));
}

static void focus_ring(const struct kui_ui *ui, struct gfx_surface *s, struct gfx_rect r,
                       int32_t radius)
{
    int32_t out = kui__px(ui, 3);
    gfx_draw_round_rect(s, gfx_rect_inset(r, out), radius + out, size(ui, KUI_S_FOCUS_RING),
                        token(ui, KUI_C_FOCUS_RING));
}

static enum gfx_align text_align(uint8_t align)
{
    return align == KUI_CENTER ? GFX_ALIGN_CENTER : align == KUI_END ? GFX_ALIGN_RIGHT
                                                                     : GFX_ALIGN_LEFT;
}

static void button(const struct kui_ui *ui, struct gfx_surface *s, const struct kui_node *n,
                   uint32_t state)
{
    bool enabled = !(n->p.flags & KUI_DISABLED);
    bool down = enabled && (state & STATE_DOWN), hot = enabled && (state & STATE_HOT);
    uint32_t fill, text = enabled ? token(ui, KUI_C_TEXT) : token(ui, KUI_C_DISABLED);
    switch (n->p.style) {
    case KUI_BUTTON_PRIMARY:
        fill = !enabled ? gfx_with_alpha(token(ui, KUI_C_ACCENT), 0x60)
             : down ? token(ui, KUI_C_ACCENT_PRESSED)
             : hot ? token(ui, KUI_C_ACCENT_HOVER) : token(ui, KUI_C_ACCENT);
        text = enabled ? token(ui, KUI_C_ON_ACCENT)
                       : gfx_with_alpha(token(ui, KUI_C_ON_ACCENT), 0x90);
        break;
    case KUI_BUTTON_DANGER:
        fill = !enabled ? gfx_with_alpha(token(ui, KUI_C_BUTTON_DANGER), 0x50)
             : down ? token(ui, KUI_C_BUTTON_DANGER_PRESSED)
             : hot ? token(ui, KUI_C_BUTTON_DANGER_HOVER) : token(ui, KUI_C_BUTTON_DANGER);
        text = enabled ? token(ui, KUI_C_ON_ACCENT)
                       : gfx_with_alpha(token(ui, KUI_C_ON_ACCENT), 0x90);
        break;
    case KUI_BUTTON_FLAT:
        fill = down ? token(ui, KUI_C_PRESSED) : hot ? token(ui, KUI_C_HOVER) : 0;
        break;
    default:
        fill = down ? token(ui, KUI_C_BUTTON_PRESSED)
             : hot ? token(ui, KUI_C_BUTTON_HOVER) : token(ui, KUI_C_BUTTON);
        break;
    }
    if (n->p.color.kind != 0 && enabled)
        text = kui__color(ui, n->p.color, text);
    int32_t radius = size(ui, KUI_S_RADIUS);
    if (fill != 0)
        gfx_fill_round_rect(s, n->r, radius, fill);
    if (n->p.style == KUI_BUTTON_NORMAL)
        gfx_draw_round_rect(s, n->r, radius, 1, token(ui, KUI_C_SEPARATOR));
    if (n->text_len > 0)
        gfx_draw_text_in(s, kui__font(ui, n), n->r, kui__text(ui, n), GFX_ALIGN_CENTER, text);
}

static void text(const struct kui_ui *ui, struct gfx_surface *s, const struct kui_node *n)
{
    if (n->text_len == 0)
        return;
    uint32_t color = (n->p.flags & KUI_DISABLED) ? token(ui, KUI_C_DISABLED)
                                                 : kui__color(ui, n->p.color, token(ui, KUI_C_TEXT));
    const struct gfx_font *f = kui__font(ui, n);
    int32_t left = kui__px(ui, n->p.pad.left), top = kui__px(ui, n->p.pad.top);
    struct gfx_rect inner = gfx_rect_make(n->r.x + left, n->r.y + top,
                                          n->r.w - left - kui__px(ui, n->p.pad.right),
                                          n->r.h - top - kui__px(ui, n->p.pad.bottom));
    if (gfx_rect_empty(inner))
        return;
    if (n->p.flags & KUI_WRAP)
        gfx_draw_text_wrapped(s, f, inner, kui__text(ui, n), text_align(n->p.text_align), color);
    else
        gfx_draw_text_in(s, f, inner, kui__text(ui, n), text_align(n->p.text_align), color);
}

/* The thin overlay scroll bar (DEFAULT_LOOK batch 2, B). */
static void scroll_bar(const struct kui_ui *ui, struct gfx_surface *s, const struct kui_node *n)
{
    const struct kui_record *r = &ui->records.slots[n->record];
    if (r->scroll_max <= 0 || n->content_h <= 0)
        return;
    int32_t w = size(ui, KUI_S_SCROLL_THIN), inset = kui__px(ui, 2);
    int32_t track = n->r.h - 2 * inset;
    if (track <= 0)
        return;
    int64_t th = (int64_t)track * n->r.h / n->content_h;
    if (th < kui__px(ui, 24))
        th = kui__px(ui, 24);
    if (th > track)
        th = track;
    int64_t y = n->r.y + inset + ((int64_t)track - th) * r->scroll_y / r->scroll_max;
    struct gfx_rect thumb = gfx_rect_make(n->r.x + n->r.w - inset - w, (int32_t)y, w,
                                          (int32_t)th);
    gfx_fill_round_rect(s, thumb, w / 2, token(ui, KUI_C_SCROLL_THUMB));
}

static void paint_node(struct kui_ui *ui, struct gfx_surface *s, int32_t i,
                       struct gfx_rect area)
{
    const struct kui_node *n = &ui->nodes[i];
    struct gfx_rect clip = gfx_rect_intersect(area, n->clip);
    /* a leaf away from the area has nothing to draw there - but its area
     * includes the focus ring's margin (kui__shown), or a ring next to a
     * repainted neighbour would be painted over and not drawn again */
    if (n->first == KUI_NONE && !gfx_rect_overlaps(area, kui__shown(ui, i)))
        return;
    uint32_t state = state_of(ui, n);
    gfx_set_clip(s, clip);
    int32_t radius = kui__px(ui, n->p.radius);
    if (n->kind != KUI_BUTTON) {        /* a button draws its own face */
        uint32_t face = kui__color(ui, n->p.background, 0);
        if (i == 0)
            face = token(ui, KUI_C_WINDOW);
        if (face != 0)
            gfx_fill_round_rect(s, n->r, radius, face);
        uint32_t edge = kui__color(ui, n->p.border, 0);
        if (edge != 0)
            gfx_draw_round_rect(s, n->r, radius, 1, edge);
    }
    switch (n->kind) {
    case KUI_BUTTON:
        button(ui, s, n, state);
        break;
    case KUI_TEXT:
        text(ui, s, n);
        break;
    case KUI_CUSTOM:
        if (n->painter.paint != NULL) {
            struct gfx_rect inside = gfx_rect_intersect(clip, n->r);
            if (!gfx_rect_empty(inside)) {
                gfx_set_clip(s, inside);
                n->painter.paint(n->painter.user, s, n->r, &ui->theme, ui->scale);
            }
        }
        break;
    default:
        break;
    }
    for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
        paint_node(ui, s, c, area);
    gfx_set_clip(s, clip);
    if (n->kind == KUI_SCROLL)
        scroll_bar(ui, s, n);
    if (state & STATE_RING) {
        /* the ring sits just outside the element (kui__shown says where) */
        gfx_set_clip(s, gfx_rect_intersect(area, kui__shown(ui, i)));
        focus_ring(ui, s, n->r, n->kind == KUI_BUTTON ? size(ui, KUI_S_RADIUS) : radius);
    }
}

void kui__paint_area(struct kui_ui *ui, struct gfx_surface *s, struct gfx_rect area)
{
    area = gfx_rect_intersect(area, gfx_rect_make(0, 0, ui->width, ui->height));
    area = gfx_rect_intersect(area, gfx_rect_make(0, 0, s->width, s->height));
    if (gfx_rect_empty(area) || ui->node_count == 0)
        return;
    paint_node(ui, s, 0, area);
    gfx_reset_clip(s);
}
