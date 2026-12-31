/*
 * paint.c - drawing a frame's elements from the theme's tokens, and the
 * hash of how each one looks (for the diff in core.c).
 *
 * What each element looks like in its state comes from style.c
 * (kui__visual); controls are trees of parts from their templates
 * (templates.c), so this file draws only a few kinds of thing: a face
 * (fill, edge, corners), text, a mark, a program's custom drawing, the
 * thin overlay scroll bar (its arithmetic shared with scrollbar.c) and
 * the focus ring (look_focus_ring's shape).
 * The ring is the toolkit's, not a template's: an app can't hide it
 * (TOOLKIT.md 6b). Sizes are points scaled with kui__px.
 *
 * Painting an area: the area is cleared to the window colour, then every
 * element that shows in it is drawn in the tree's order (a parent before
 * its children, so children are on top), clipped to the area and to what
 * its ancestors let it show. Scroll bars and the focus ring are drawn
 * after an element's children, so nothing covers them.
 */
#include "kui/internal.h"
#include "gfx/font.h"
#include "gfx/pixel.h"


/* ------------------------------------------------------------ tokens -- */

const struct gfx_font *kui__font(const struct kui_ui *ui, const struct kui_node *n)
{
    struct kui_visual v;
    kui__visual_shape(ui, (int32_t)(n - ui->nodes), &v);   /* the font only */
    enum kui_font_token t = v.font != 0 && v.font <= KUI_FONT_COUNT
                          ? (enum kui_font_token)(v.font - 1) : KUI_F_BODY;
    const struct kui_font_spec *spec = &ui->theme.font[t];
    enum gfx_font_style style = spec->style == KUI_FONT_SANS_BOLD ? GFX_FONT_SANS_BOLD
                              : spec->style == KUI_FONT_MONO ? GFX_FONT_MONO : GFX_FONT_SANS;
    return gfx_font_get(style, kui__px(ui, v.font_size != 0 ? v.font_size : spec->size));
}

const struct gfx_font *kui_theme_font(const struct kui_theme *theme, enum kui_font_token f,
                                      uint32_t scale)
{
    if (theme == NULL)
        theme = kui_theme_builtin();
    const struct kui_font_spec *spec = &theme->font[(unsigned)f < KUI_FONT_COUNT ? f : KUI_F_BODY];
    enum gfx_font_style style = spec->style == KUI_FONT_SANS_BOLD ? GFX_FONT_SANS_BOLD
                              : spec->style == KUI_FONT_MONO ? GFX_FONT_MONO : GFX_FONT_SANS;
    return gfx_font_get(style, kui_scaled(spec->size, scale));
}

uint32_t kui_theme_color(const struct kui_theme *theme, enum kui_color_token c)
{
    if (theme == NULL)
        theme = kui_theme_builtin();
    return (unsigned)c < KUI_COLOR_COUNT ? theme->color[c] : 0;
}

int32_t kui_scaled(int32_t points, uint32_t scale)
{
    if (scale == 0)
        scale = 100;
    int64_t px = ((int64_t)points * scale + 50) / 100;
    return px > KUI_PX_LIMIT ? KUI_PX_LIMIT : px < -KUI_PX_LIMIT ? -KUI_PX_LIMIT : (int32_t)px;
}

uint32_t kui__color(const struct kui_ui *ui, struct kui_color c, uint32_t fallback)
{
    if (c.kind == 1)
        return c.value < KUI_COLOR_COUNT ? ui->theme.color[c.value] : fallback;
    if (c.kind == 2)
        return c.value;
    return fallback;
}

static int32_t size(const struct kui_ui *ui, enum kui_size_token t)
{
    return kui__px(ui, ui->theme.size[t]);
}

/* True if the focus ring is drawn round control i now. */
/* A menu label's access key to underline now (TK3c): its byte + 1, or 0.
 * Only on the template part that shows the label, while Alt is held or
 * the menus are used from the keyboard. */
static uint32_t access_mark(const struct kui_ui *ui, const struct kui_node *n)
{
    if (n->owner == KUI_NONE || n->part == NULL || n->part->source != KUI_SRC_LABEL)
        return 0;
    const struct kui_node *c = &ui->nodes[n->owner];
    if ((c->kind != KUI_MENU_TITLE && c->kind != KUI_MENU_ITEM) || c->access == 0 ||
        c->access_at >= n->text_len || !kui__access_shown(ui))
        return 0;
    return c->access_at + 1;
}

/* The node control n's ring goes round, or KUI_NONE: under high contrast
 * (1.5) the ring always shows, also where the template shows focus itself
 * (a text box's line), round a list or a terminal (ring_forced). */
static int32_t ring_of(const struct kui_ui *ui, const struct kui_node *n)
{
    if (n->ring != KUI_NONE || !kui__forced(ui))
        return n->ring;
    return n->ring_forced;
}

static bool ring_on(const struct kui_ui *ui, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
    return n->id == ui->focus && (ui->focus_visible || kui__forced(ui)) && ui->window_active &&
           kui__focusable(n) &&
           ring_of(ui, n) != KUI_NONE;  /* NONE: the template shows focus itself */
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

/* Whether node i is drawn by one of the program's own templates (a valid
 * .template_id; an id past the ui's templates is drawn with the built-in
 * one, core.c expand). */
static bool app_template(const struct kui_ui *ui, int32_t i)
{
    uint32_t t = ui->nodes[i].p.template_id;
    return t != 0 && t <= ui->template_count;
}

/* A segment draws the hairline at its left when it and the segment
 * before it are both unchosen: its look depends on that neighbour. The
 * hairline is part of the built-in look (DEFAULT_LOOK batch 5), so K572:
 * when either segment is drawn by the program's own template, that
 * template owns the edge between them and kui draws nothing there. */
static bool segment_hairline(const struct kui_ui *ui, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
    if (n->kind != KUI_SEGMENT || n->p.checked || n->parent == KUI_NONE || app_template(ui, i))
        return false;
    int32_t before = KUI_NONE;
    for (int32_t c = ui->nodes[n->parent].first; c != KUI_NONE && c != i; c = ui->nodes[c].next)
        before = c;
    return before != KUI_NONE && ui->nodes[before].kind == KUI_SEGMENT &&
           !ui->nodes[before].p.checked && !app_template(ui, before);
}

uint64_t kui__look(const struct kui_ui *ui, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
#ifdef KUI_HOST
    kui__test_looks++;
#endif
    struct kui_visual v;
    kui__visual(ui, i, &v);
    struct hasher k = { 0xCBF29CE484222325ull };
    put32(&k, n->kind);
    put32(&k, n->p.flags);
    put32(&k, n->p.mark);
    put32(&k, n->p.variant);
    put(&k, ui->text + n->detail, n->detail_len);
    put32(&k, n->p.text_align);
    put32(&k, v.background);
    put32(&k, v.border);
    put32(&k, v.color);
    put32(&k, (uint32_t)v.radius);
    put32(&k, v.font);
    put32(&k, v.font_size);
    put32(&k, v.visible);
    put32(&k, (uint32_t)n->r.w);
    put32(&k, (uint32_t)n->r.h);
    put32(&k, ring_on(ui, i));
    put32(&k, segment_hairline(ui, i));
    put32(&k, access_mark(ui, n));
    if (n->kind == KUI_EDITOR) {
        uint64_t text = kui__edit_look(ui, i);
        put(&k, &text, sizeof text);
    }
    if (ring_on(ui, i)) {                 /* where the ring goes */
        const struct kui_node *r = &ui->nodes[ring_of(ui, n)];
        put(&k, &r->r, sizeof r->r);
    }
    put(&k, kui__text(ui, n), n->text_len);
    if (kui__scrolls(n->kind)) {
        const struct kui_record *r = &ui->records.slots[n->record];
        put32(&k, (uint32_t)r->scroll_y);
        put32(&k, (uint32_t)n->content_h);
    }
    if (n->kind == KUI_IMAGE) {
        uintptr_t image = (uintptr_t)n->p.image;
        put(&k, &image, sizeof image);
        put(&k, &n->p.image_version, sizeof n->p.image_version);
    }
    if (n->kind == KUI_SHARE || n->kind == KUI_SHAREBAR) {
        /* chosen, how full, under the pointer, its bar's keys; hatching is
         * anchored to the surface, so where it is matters too */
        put32(&k, n->p.checked);
        put32(&k, (uint32_t)n->p.value);
        put32(&k, (uint32_t)n->p.max);
        put32(&k, kui__state(ui, i));
        put32(&k, (uint32_t)n->r.x);
        put32(&k, (uint32_t)n->r.y);
        if (n->kind == KUI_SHARE && n->parent != KUI_NONE) {
            const struct kui_node *bar = &ui->nodes[n->parent];
            put32(&k, bar->id == ui->focus && ui->focus_visible && ui->window_active);
        }
        if (n->kind == KUI_SHAREBAR) {
            put32(&k, n->first == KUI_NONE);
            put(&k, ui->text + n->placeholder, n->placeholder_len);
        }
    }
    if (n->kind == KUI_MARK && n->p.mark == KUI_MARK_ARC && n->owner != KUI_NONE) {
        put32(&k, (uint32_t)ui->nodes[n->owner].p.value);
        put32(&k, ui->spin_phase);      /* kui_tick turns it */
    }
    if (n->kind == KUI_CUSTOM) {
        uintptr_t fn = (uintptr_t)n->painter.paint, user = (uintptr_t)n->painter.user;
        put(&k, &fn, sizeof fn);
        put(&k, &user, sizeof user);
        put(&k, &n->painter.version, sizeof n->painter.version);
        if (n->painter.paint_state != NULL) {   /* drawn by its state too */
            uintptr_t fs = (uintptr_t)n->painter.paint_state;
            put(&k, &fs, sizeof fs);
            put32(&k, kui__state(ui, i));
        }
    }
    return k.h;
}

/* ------------------------------------------------------------ drawing -- */

/* How far outside its part the focus ring reaches (pixels). */
static int32_t ring_margin(const struct kui_ui *ui)
{
    return kui__px(ui, 3) + size(ui, KUI_S_FOCUS_RING) + 1;
}

struct gfx_rect kui__shown(const struct kui_ui *ui, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
    if (n->kind == KUI_LAYER) {
        /* a dialog dims the whole window; a flyout's shadow reaches past it */
        struct gfx_rect window = gfx_rect_make(0, 0, ui->width, ui->height);
        if (n->p.variant == KUI_LAYER_DIALOG)
            return window;
        return gfx_rect_intersect(gfx_rect_inset(n->r, kui__px(ui, 16)), window);
    }
    if (n->kind == KUI_TEXT) {
        /* a line of text may draw its letters' soft edges a little past
         * its box (text() below), so its area is that much wider */
        int32_t m = kui__px(ui, 2);
        struct gfx_rect wide = gfx_rect_make(n->r.x - m, n->r.y, n->r.w + 2 * m, n->r.h);
        return gfx_rect_intersect(gfx_rect_intersect(wide, n->clip),
                                  gfx_rect_make(0, 0, ui->width, ui->height));
    }
    if (!kui__focusable(n) || ring_of(ui, n) == KUI_NONE)
        return n->vis;
    /* a control's area includes the ring's margin round its ring part */
    int32_t m = ring_margin(ui);
    const struct kui_node *r = &ui->nodes[ring_of(ui, n)];
    struct gfx_rect ring = gfx_rect_intersect(gfx_rect_inset(r->r, m), gfx_rect_inset(n->clip, m));
    struct gfx_rect area = gfx_rect_empty(n->vis) ? ring : gfx_rect_union(n->vis, ring);
    if (gfx_rect_empty(ring))
        area = n->vis;
    return gfx_rect_intersect(area, gfx_rect_make(0, 0, ui->width, ui->height));
}

static enum gfx_align text_align(uint8_t align)
{
    return align == KUI_CENTER ? GFX_ALIGN_CENTER : align == KUI_END ? GFX_ALIGN_RIGHT
                                                                     : GFX_ALIGN_LEFT;
}

static void text(const struct kui_ui *ui, struct gfx_surface *s, const struct kui_node *n,
                 const struct kui_visual *v)
{
    if (n->text_len == 0 || v->color == 0)
        return;
    const struct gfx_font *f = kui__font(ui, n);
    int32_t left = kui__px(ui, n->p.pad.left), top = kui__px(ui, n->p.pad.top);
    struct gfx_rect inner = gfx_rect_make(n->r.x + left, n->r.y + top,
                                          n->r.w - left - kui__px(ui, n->p.pad.right),
                                          n->r.h - top - kui__px(ui, n->p.pad.bottom));
    if (gfx_rect_empty(inner))
        return;
    if (n->p.flags & KUI_WRAP) {
        /* the label's own length (audit 15, F7): as layout measured it */
        gfx_draw_text_wrapped_n(s, f, inner, kui__text(ui, n), n->text_len,
                                text_align(n->p.text_align), v->color);
        return;
    }
    /* One line. When it fits, it is placed as gfx_draw_text_in places it,
     * but a letter's soft edge may reach a pixel or two past the box (a
     * box exactly as wide as its text is common: fit-sized text), so the
     * clip is widened by a little instead of cut at the box. Text that
     * doesn't fit is cut with "..." by gfx_draw_text_in. */
    const char *t = kui__text(ui, n);
    size_t line = 0;
    while (line < n->text_len && t[line] != '\n')
        line++;
    int32_t width = gfx_text_width_n(f, t, line);
    if (width > inner.w) {
        gfx_draw_text_in_n(s, f, inner, t, line, text_align(n->p.text_align), v->color);
        return;
    }
    int32_t x = inner.x;
    if (n->p.text_align == KUI_CENTER)
        x = inner.x + (inner.w - width) / 2;
    else if (n->p.text_align == KUI_END)
        x = inner.x + inner.w - width;
    int32_t y = inner.y + (inner.h - f->line_height) / 2;
    int32_t m = kui__px(ui, 2);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_make(inner.x - m, inner.y, inner.w + 2 * m,
                                                            inner.h)));
    gfx_draw_text_n(s, f, x, y, t, line, v->color);
    uint32_t mark = access_mark(ui, n);
    if (mark != 0 && mark - 1 < line) {
        /* the access key's underline: under its letter, at the baseline's
         * foot, one point thick */
        size_t at = mark - 1, next = at + 1;
        while (next < line && ((unsigned char)t[next] & 0xC0) == 0x80)
            next++;
        int32_t ux = x + gfx_text_width_n(f, t, at);
        int32_t uw = gfx_text_width_n(f, t + at, next - at);
        int32_t thick = kui__px(ui, 1) > 0 ? kui__px(ui, 1) : 1;
        gfx_fill_rect(s, gfx_rect_make(ux, y + f->ascent + thick, uw, thick), v->color);
    }
    gfx_set_clip(s, saved);
}

/* A mark, scaled to its rectangle (the check's and chevron's strokes are
 * look_check's and look_chevron's, drawn for a 20-pixel box). */
/* An image with rounded corners (DEFAULT_LOOK batch 6: "an app may set a
 * radius"). The middle bands are drawn as they are; each row of a corner
 * square is drawn alone over a copy of what was under it, then each of
 * its pixels mixed back by how much of it lies inside the curve - soft
 * edges, whatever the image or the page behind it. No memory is taken: a
 * row is at most ROUND_MAX pixels. */
#define ROUND_MAX 256
/* An image as a shape (a tool button's icon, TK4c): each pixel's opacity
 * in `color`, so one white icon serves every state and theme. Sampled at
 * the nearest pixel (icons are drawn at their size); blended as any
 * drawing is, so a shape drawn in white and then painted here gives what
 * drawing it in `color` directly would. */
static void blit_shape(struct gfx_surface *s, struct gfx_rect to, const struct gfx_surface *img,
                       uint32_t color, struct gfx_rect inside)
{
    gfx_set_clip(s, inside);
    struct gfx_rect r = gfx_rect_intersect(gfx_rect_intersect(to, inside), gfx_surface_rect(s));
    uint32_t alpha = color >> 24;
    for (int32_t y = r.y; y < r.y + r.h; y++) {
        int64_t sy = (int64_t)(y - to.y) * img->height / to.h;
        const uint32_t *row = img->pixels + sy * img->stride;
        for (int32_t x = r.x; x < r.x + r.w; x++) {
            int64_t sx = (int64_t)(x - to.x) * img->width / to.w;
            uint32_t a = (row[sx] >> 24) * alpha / 255;
            if (a != 0)
                gfx_put_pixel(s, x, y, gfx_with_alpha(color, a));
        }
    }
}

static void blit_rounded(struct gfx_surface *s, struct gfx_rect to, const struct gfx_surface *img,
                         int32_t radius, struct gfx_rect inside)
{
    int32_t r = radius;
    if (r > ROUND_MAX)
        r = ROUND_MAX;
    if (r > to.w / 2)
        r = to.w / 2;
    if (r > to.h / 2)
        r = to.h / 2;
    unsigned flags = GFX_SCALE_SMOOTH | GFX_SCALE_BLEND;
    if (r <= 0) {
        gfx_set_clip(s, inside);
        gfx_blit_scaled(s, to, img, gfx_surface_rect(img), flags);
        return;
    }
    /* the bands: top and bottom between the corners, and the middle */
    struct gfx_rect bands[3] = {
        gfx_rect_make(to.x + r, to.y, to.w - 2 * r, r),
        gfx_rect_make(to.x, to.y + r, to.w, to.h - 2 * r),
        gfx_rect_make(to.x + r, to.y + to.h - r, to.w - 2 * r, r),
    };
    for (int b = 0; b < 3; b++) {
        struct gfx_rect band = gfx_rect_intersect(bands[b], inside);
        if (!gfx_rect_empty(band)) {
            gfx_set_clip(s, band);
            gfx_blit_scaled(s, to, img, gfx_surface_rect(img), flags);
        }
    }
    uint32_t under[ROUND_MAX];
    float fr = (float)r;
    for (int c = 0; c < 4; c++) {
        int32_t x0 = (c & 1) ? to.x + to.w - r : to.x, y0 = (c & 2) ? to.y + to.h - r : to.y;
        /* read and written here directly: kept inside the surface here
         * too, not only by kui__paint_area's cut */
        struct gfx_rect sq = gfx_rect_intersect(gfx_rect_intersect(gfx_rect_make(x0, y0, r, r),
                                                                   inside), gfx_surface_rect(s));
        if (gfx_rect_empty(sq))
            continue;
        /* the curve's centre, r in from the corner */
        float ccx = (c & 1) ? (float)(to.x + to.w - r) : (float)(to.x + r);
        float ccy = (c & 2) ? (float)(to.y + to.h - r) : (float)(to.y + r);
        for (int32_t y = sq.y; y < sq.y + sq.h; y++) {
            uint32_t *row = &s->pixels[(size_t)y * (size_t)s->stride + (size_t)sq.x];
            for (int32_t x = 0; x < sq.w; x++)
                under[x] = row[x];
            gfx_set_clip(s, gfx_rect_make(sq.x, y, sq.w, 1));
            gfx_blit_scaled(s, to, img, gfx_surface_rect(img), flags);
            float dy = (float)y + 0.5f - ccy;
            for (int32_t x = 0; x < sq.w; x++) {
                float dx = (float)(sq.x + x) + 0.5f - ccx, d2 = dx * dx + dy * dy;
                if (d2 <= (fr - 0.5f) * (fr - 0.5f))
                    continue;                           /* wholly inside */
                float cover = fr + 0.5f - px_sqrtf(d2);
                uint32_t t = cover <= 0.0f ? 0 : cover >= 1.0f ? 255
                                                                : (uint32_t)(cover * 255.0f + 0.5f);
                row[x] = gfx_mix(under[x], row[x], t);
            }
        }
    }
}

/* 1.11's line icons, on a 16-point grid centred on (cx, cy): `k` pixels
 * per point. Drawn with smooth lines only, so they follow any colour
 * (high contrast too) and any scale. */
struct pen { struct gfx_surface *s; float cx, cy, k, w; uint32_t c; };
static void pl(const struct pen *p, float x0, float y0, float x1, float y1)
{
    gfx_draw_line_smooth(p->s, p->cx + x0 * p->k, p->cy + y0 * p->k, p->cx + x1 * p->k,
                         p->cy + y1 * p->k, p->w, p->c);
}
static void pbox(const struct pen *p, float x0, float y0, float x1, float y1)
{
    pl(p, x0, y0, x1, y0);
    pl(p, x1, y0, x1, y1);
    pl(p, x1, y1, x0, y1);
    pl(p, x0, y1, x0, y0);
}
/* An arc of radius r about (x, y), from angle a0 to a1 (radians, 0 to the
 * right, clockwise on screen), in short straight pieces. */
static void parc(const struct pen *p, float x, float y, float r, float a0, float a1)
{
    enum { PIECES = 16 };
    float px = x + r * gfx_cos(a0), py = y + r * gfx_sin(a0);
    for (int i = 1; i <= PIECES; i++) {
        float a = a0 + (a1 - a0) * (float)i / PIECES;
        float nx = x + r * gfx_cos(a), ny = y + r * gfx_sin(a);
        pl(p, px, py, nx, ny);
        px = nx;
        py = ny;
    }
}
static void pring(const struct pen *p, float x, float y, float r)
{
    gfx_draw_circle(p->s, p->cx + x * p->k, p->cy + y * p->k, r * p->k, p->w, p->c);
}

static bool line_icon(struct gfx_surface *s, float cx, float cy, uint32_t which, uint32_t scale,
                      uint32_t color)
{
    const float pi = 3.14159265f;
    float k = (float)scale / 100.0f;
    struct pen p = { s, cx, cy, k, 1.4f * k, color };
    switch (which) {
    case KUI_MARK_CUT:
        pring(&p, -3.5f, 4.5f, 2.5f);
        pring(&p, 3.5f, 4.5f, 2.5f);
        pl(&p, -2.2f, 2.4f, 4.0f, -6.5f);
        pl(&p, 2.2f, 2.4f, -4.0f, -6.5f);
        return true;
    case KUI_MARK_COPY:
        pbox(&p, -2.5f, -6.5f, 6.0f, 3.5f);
        pl(&p, -4.5f, -3.5f, -6.0f, -3.5f);
        pl(&p, -6.0f, -3.5f, -6.0f, 6.5f);
        pl(&p, -6.0f, 6.5f, 3.0f, 6.5f);
        pl(&p, 3.0f, 6.5f, 3.0f, 5.5f);
        return true;
    case KUI_MARK_PASTE:
        pbox(&p, -5.5f, -5.0f, 5.5f, 7.0f);
        pbox(&p, -2.5f, -7.0f, 2.5f, -3.5f);
        return true;
    case KUI_MARK_RENAME:
        pbox(&p, -7.0f, -3.5f, 7.0f, 3.5f);
        pl(&p, 2.5f, -6.5f, 2.5f, 6.5f);
        pl(&p, 0.5f, -6.5f, 4.5f, -6.5f);
        pl(&p, 0.5f, 6.5f, 4.5f, 6.5f);
        return true;
    case KUI_MARK_TRASH:
        pl(&p, -6.5f, -4.5f, 6.5f, -4.5f);
        pl(&p, -2.0f, -4.5f, -2.0f, -6.5f);
        pl(&p, -2.0f, -6.5f, 2.0f, -6.5f);
        pl(&p, 2.0f, -6.5f, 2.0f, -4.5f);
        pl(&p, -5.0f, -4.5f, -4.0f, 6.5f);
        pl(&p, -4.0f, 6.5f, 4.0f, 6.5f);
        pl(&p, 4.0f, 6.5f, 5.0f, -4.5f);
        pl(&p, -1.2f, -1.5f, -1.2f, 3.5f);
        pl(&p, 1.2f, -1.5f, 1.2f, 3.5f);
        return true;
    case KUI_MARK_OPEN:
        pbox(&p, -6.5f, -6.5f, 6.5f, 6.5f);
        pl(&p, -2.0f, 2.0f, 3.0f, -3.0f);
        pl(&p, -1.0f, -3.0f, 3.0f, -3.0f);
        pl(&p, 3.0f, -3.0f, 3.0f, 1.0f);
        return true;
    case KUI_MARK_LIST:
        for (int i = -1; i <= 1; i++) {
            float y = (float)i * 4.5f;
            pbox(&p, -6.5f, y - 1.2f, -4.0f, y + 1.2f);
            pl(&p, -1.5f, y, 6.5f, y);
        }
        return true;
    case KUI_MARK_ARCHIVE:
        pbox(&p, -6.5f, -5.5f, 6.5f, 6.5f);
        pl(&p, 0.0f, -5.5f, 0.0f, -3.5f);
        pl(&p, 0.0f, -2.0f, 0.0f, -0.5f);
        pbox(&p, -1.2f, 1.0f, 1.2f, 4.0f);
        return true;
    case KUI_MARK_PATH:
        pbox(&p, -7.0f, -4.5f, 7.0f, 4.5f);
        pl(&p, -4.0f, 2.5f, -1.5f, -2.5f);
        pl(&p, 0.0f, 2.5f, 2.5f, -2.5f);
        return true;
    case KUI_MARK_PROPERTIES:
        pbox(&p, -5.5f, -7.0f, 5.5f, 7.0f);
        for (int i = 0; i < 3; i++)
            pl(&p, -2.5f, -3.0f + (float)i * 3.0f, 2.5f, -3.0f + (float)i * 3.0f);
        return true;
    case KUI_MARK_SHORTCUT:
        pbox(&p, -6.5f, -6.5f, 6.5f, 6.5f);
        pl(&p, -2.5f, 4.0f, -2.5f, 0.5f);
        parc(&p, 0.5f, 0.5f, 3.0f, pi, 1.5f * pi);
        pl(&p, 0.5f, -2.5f, 3.5f, -2.5f);
        pl(&p, 1.5f, -4.5f, 3.5f, -2.5f);
        pl(&p, 3.5f, -2.5f, 1.5f, -0.5f);
        return true;
    case KUI_MARK_DESKTOP:
        pbox(&p, -7.0f, -6.0f, 7.0f, 3.5f);
        pl(&p, 0.0f, 3.5f, 0.0f, 6.5f);
        pl(&p, -3.5f, 6.5f, 3.5f, 6.5f);
        return true;
    case KUI_MARK_STAR: {
        float x0 = 0.0f, y0 = -7.0f;
        for (int i = 1; i <= 10; i++) {
            float a = -pi / 2.0f + (float)i * pi / 5.0f, r = i % 2 == 0 ? 7.0f : 3.0f;
            float x1 = r * gfx_cos(a), y1 = r * gfx_sin(a);
            pl(&p, x0, y0, x1, y1);
            x0 = x1;
            y0 = y1;
        }
        return true;
    }
    case KUI_MARK_GRID:
        pbox(&p, -6.5f, -6.5f, -1.0f, -1.0f);
        pbox(&p, 1.0f, -6.5f, 6.5f, -1.0f);
        pbox(&p, -6.5f, 1.0f, -1.0f, 6.5f);
        pbox(&p, 1.0f, 1.0f, 6.5f, 6.5f);
        return true;
    case KUI_MARK_SORT:
        pl(&p, -3.5f, 7.0f, -3.5f, -7.0f);
        pl(&p, -6.5f, -4.0f, -3.5f, -7.0f);
        pl(&p, -3.5f, -7.0f, -0.5f, -4.0f);
        pl(&p, 3.5f, -7.0f, 3.5f, 7.0f);
        pl(&p, 0.5f, 4.0f, 3.5f, 7.0f);
        pl(&p, 3.5f, 7.0f, 6.5f, 4.0f);
        return true;
    case KUI_MARK_REFRESH:
        parc(&p, 0.0f, 0.5f, 6.0f, -0.35f * pi, 1.4f * pi);
        pl(&p, 3.4f, -4.4f, 4.0f, -7.0f);
        pl(&p, 3.4f, -4.4f, 6.0f, -3.6f);
        return true;
    case KUI_MARK_UNDO:
        parc(&p, 0.5f, 1.5f, 5.0f, -0.5f * pi, 0.6f * pi);
        pl(&p, 0.5f, -3.5f, -4.5f, -3.5f);
        pl(&p, -4.5f, -3.5f, -2.0f, -6.0f);
        pl(&p, -4.5f, -3.5f, -2.0f, -1.0f);
        return true;
    case KUI_MARK_NEW:
        pring(&p, 0.0f, 0.0f, 7.0f);
        pl(&p, 0.0f, -3.5f, 0.0f, 3.5f);
        pl(&p, -3.5f, 0.0f, 3.5f, 0.0f);
        return true;
    case KUI_MARK_APPS:
        pring(&p, -3.5f, -3.5f, 2.8f);
        pring(&p, 3.5f, -3.5f, 2.8f);
        pring(&p, -3.5f, 3.5f, 2.8f);
        pring(&p, 3.5f, 3.5f, 2.8f);
        return true;
    case KUI_MARK_GEAR:
        for (int i = 0; i < 8; i++) {
            float a = (float)i * pi / 4.0f;
            gfx_draw_line_smooth(s, cx + 5.0f * k * gfx_cos(a), cy + 5.0f * k * gfx_sin(a),
                                 cx + 7.3f * k * gfx_cos(a), cy + 7.3f * k * gfx_sin(a),
                                 2.2f * k, color);
        }
        pring(&p, 0.0f, 0.0f, 5.0f);
        pring(&p, 0.0f, 0.0f, 2.0f);
        return true;
    case KUI_MARK_TERMINAL:
        pbox(&p, -7.0f, -5.5f, 7.0f, 5.5f);
        pl(&p, -4.0f, -2.0f, -1.5f, 0.0f);
        pl(&p, -1.5f, 0.0f, -4.0f, 2.0f);
        pl(&p, 0.5f, 3.0f, 4.0f, 3.0f);
        return true;
    case KUI_MARK_FOLDER:
        pl(&p, -7.0f, 5.5f, -7.0f, -5.5f);
        pl(&p, -7.0f, -5.5f, -2.0f, -5.5f);
        pl(&p, -2.0f, -5.5f, 0.0f, -3.5f);
        pl(&p, 0.0f, -3.5f, 7.0f, -3.5f);
        pl(&p, 7.0f, -3.5f, 7.0f, 5.5f);
        pl(&p, 7.0f, 5.5f, -7.0f, 5.5f);
        return true;
    case KUI_MARK_FILE:
        pl(&p, -5.0f, -7.0f, 2.0f, -7.0f);
        pl(&p, 2.0f, -7.0f, 5.0f, -4.0f);
        pl(&p, 5.0f, -4.0f, 5.0f, 7.0f);
        pl(&p, 5.0f, 7.0f, -5.0f, 7.0f);
        pl(&p, -5.0f, 7.0f, -5.0f, -7.0f);
        pl(&p, 2.0f, -7.0f, 2.0f, -4.0f);
        pl(&p, 2.0f, -4.0f, 5.0f, -4.0f);
        return true;
    case KUI_MARK_TRANSFERS:
        /* The panel's Transfers item draws this very mark (desktop/panel.c,
         * K932: one drawing), so it keeps the panel's 1.5-pixel line: the
         * panel's pictures are the reference (shellscene.c's hashes). */
        p.w = 1.5f * k;
        pl(&p, -6.0f, -3.0f, 5.0f, -3.0f);
        pl(&p, 2.0f, -6.0f, 5.0f, -3.0f);
        pl(&p, -6.0f, 3.5f, 5.0f, 3.5f);
        pl(&p, -3.0f, 6.5f, -6.0f, 3.5f);
        return true;
    default:
        return false;
    }
}

/* Draw mark `which` centred in `box` at `scale` percent; `turn` turns the
 * spinner's arc (thousandths of a turn). kui_mark_draw and the KUI_MARK
 * element both come here. */
static void mark_at(struct gfx_surface *s, struct gfx_rect box, uint32_t which, int32_t turn,
                    uint32_t scale, uint32_t color)
{
    if (color == 0 || gfx_rect_empty(box))
        return;
    if (which >= KUI_MARK_CUT &&
        line_icon(s, (float)box.x + (float)box.w / 2.0f, (float)box.y + (float)box.h / 2.0f,
                  which, scale, color))
        return;
    float cx = (float)box.x + (float)box.w / 2.0f, cy = (float)box.y + (float)box.h / 2.0f;
    float side = (float)(box.w < box.h ? box.w : box.h);
    float k = side / 20.0f, line = 1.6f * (float)scale / 100.0f;
    if (side * 100.0f >= 32.0f * (float)scale)
        line = 1.6f * k;                /* a big sign (an empty page's) draws thicker */
    switch (which) {
    case KUI_MARK_CHECK:
        k = (float)scale / 100.0f;      /* the check keeps its size in its box */
        line = 1.6f * k;
        gfx_draw_line_smooth(s, cx - 4.5f * k, cy + 0.2f * k, cx - 1.5f * k, cy + 3.4f * k,
                             line, color);
        gfx_draw_line_smooth(s, cx - 1.5f * k, cy + 3.4f * k, cx + 4.5f * k, cy - 3.6f * k,
                             line, color);
        break;
    case KUI_MARK_DOT:
        gfx_fill_circle(s, cx, cy, side / 2.0f, color);
        break;
    case KUI_MARK_CHEVRON_LEFT:
        gfx_draw_line_smooth(s, cx + 2.0f * k, cy - 4.0f * k, cx - 2.0f * k, cy, line, color);
        gfx_draw_line_smooth(s, cx - 2.0f * k, cy, cx + 2.0f * k, cy + 4.0f * k, line, color);
        break;
    case KUI_MARK_HALO: {
        /* a 2-point ring touching the box's edge */
        float width = 2.0f * (float)scale / 100.0f;
        gfx_draw_circle(s, cx, cy, side / 2.0f - width / 2.0f, width, color);
        break;
    }
    case KUI_MARK_CALENDAR: {
        /* a page: its outline, the band at the top, two rings above it */
        float w = 6.5f * k, top = cy - 4.5f * k, bottom = cy + 6.0f * k;
        gfx_draw_line_smooth(s, cx - w, top, cx + w, top, line, color);
        gfx_draw_line_smooth(s, cx + w, top, cx + w, bottom, line, color);
        gfx_draw_line_smooth(s, cx + w, bottom, cx - w, bottom, line, color);
        gfx_draw_line_smooth(s, cx - w, bottom, cx - w, top, line, color);
        gfx_draw_line_smooth(s, cx - w, top + 3.5f * k, cx + w, top + 3.5f * k, line, color);
        gfx_draw_line_smooth(s, cx - 3.0f * k, top - 2.5f * k, cx - 3.0f * k, top + 1.0f * k,
                             line, color);
        gfx_draw_line_smooth(s, cx + 3.0f * k, top - 2.5f * k, cx + 3.0f * k, top + 1.0f * k,
                             line, color);
        break;
    }
    case KUI_MARK_GRIP: {
        /* three dots along the longer side, as wide as the shorter */
        bool across = box.w > box.h;
        float length = (float)(across ? box.w : box.h), r = side * 0.4f;
        float step = length / 2.0f - side / 2.0f;
        for (int d = -1; d <= 1; d++)
            gfx_fill_circle(s, across ? cx + (float)d * step : cx,
                            across ? cy : cy + (float)d * step, r, color);
        break;
    }
    case KUI_MARK_CHEVRON_DOWN:
        gfx_draw_line_smooth(s, cx - 4.0f * k, cy - 2.0f * k, cx, cy + 2.0f * k, line, color);
        gfx_draw_line_smooth(s, cx, cy + 2.0f * k, cx + 4.0f * k, cy - 2.0f * k, line, color);
        break;
    case KUI_MARK_CHEVRON_RIGHT:
        gfx_draw_line_smooth(s, cx - 2.0f * k, cy - 4.0f * k, cx + 2.0f * k, cy, line, color);
        gfx_draw_line_smooth(s, cx + 2.0f * k, cy, cx - 2.0f * k, cy + 4.0f * k, line, color);
        break;
    case KUI_MARK_CHEVRON_UP:
        gfx_draw_line_smooth(s, cx - 4.0f * k, cy + 2.0f * k, cx, cy - 2.0f * k, line, color);
        gfx_draw_line_smooth(s, cx, cy - 2.0f * k, cx + 4.0f * k, cy + 2.0f * k, line, color);
        break;
    case KUI_MARK_RING:
    case KUI_MARK_ARC: {
        /* the busy spinner's: 3 pixels in 24, a ring or a third of it */
        float width = side * 3.0f / 24.0f, radius = side / 2.0f - width / 2.0f;
        if (radius <= 0.0f)
            break;
        if (which == KUI_MARK_RING) {
            gfx_draw_circle(s, cx, cy, radius, width, color);
            break;
        }
        turn %= 1000;
        if (turn < 0)
            turn += 1000;
        const float tau = 6.2831853f;
        float from = (float)turn / 1000.0f * tau - tau / 4.0f;      /* 0: from the top */
        enum { PIECES = 20 };                                        /* a third: 6 deg each */
        float x0 = cx + radius * gfx_cos(from), y0 = cy + radius * gfx_sin(from);
        for (int p = 1; p <= PIECES; p++) {
            float a = from + tau / 3.0f * (float)p / PIECES;
            float x1 = cx + radius * gfx_cos(a), y1 = cy + radius * gfx_sin(a);
            gfx_draw_line_smooth(s, x0, y0, x1, y1, width, color);
            x0 = x1;
            y0 = y1;
        }
        break;
    }
    case KUI_MARK_SEARCH: {
        /* a lens and its handle */
        float r = 4.5f * k;
        gfx_draw_circle(s, cx - 1.5f * k, cy - 1.5f * k, r, line, color);
        gfx_draw_line_smooth(s, cx + 1.8f * k, cy + 1.8f * k, cx + 5.5f * k, cy + 5.5f * k,
                             line, color);
        break;
    }
    case KUI_MARK_EYE: {
        /* two arcs meeting at the corners, and the pupil */
        const float tau = 6.2831853f;
        float w = 7.0f * k, h = 4.0f * k;
        float px = cx - w, py = cy;
        for (int p = 1; p <= 16; p++) {
            float a = tau / 2.0f * (float)p / 16.0f;
            float x = cx - w * gfx_cos(a), y = cy - h * gfx_sin(a);
            gfx_draw_line_smooth(s, px, py, x, y, line, color);
            px = x;
            py = y;
        }
        px = cx - w;
        py = cy;
        for (int p = 1; p <= 16; p++) {
            float a = tau / 2.0f * (float)p / 16.0f;
            float x = cx - w * gfx_cos(a), y = cy + h * gfx_sin(a);
            gfx_draw_line_smooth(s, px, py, x, y, line, color);
            px = x;
            py = y;
        }
        gfx_fill_circle(s, cx, cy, 2.2f * k, color);
        break;
    }
    case KUI_MARK_CROSS:
        gfx_draw_line_smooth(s, cx - 4.0f * k, cy - 4.0f * k, cx + 4.0f * k, cy + 4.0f * k, line,
                             color);
        gfx_draw_line_smooth(s, cx - 4.0f * k, cy + 4.0f * k, cx + 4.0f * k, cy - 4.0f * k, line,
                             color);
        break;
    case KUI_MARK_PLUS:                 /* Terminal's "+": 12 points, 1.6 thick */
        gfx_draw_line_smooth(s, cx - 6.0f * k, cy, cx + 6.0f * k, cy, 1.6f * k, color);
        gfx_draw_line_smooth(s, cx, cy - 6.0f * k, cx, cy + 6.0f * k, 1.6f * k, color);
        break;
    case KUI_MARK_CLOCK:                /* a ring, hands at ten past twelve-ish */
        gfx_draw_circle(s, cx, cy, 6.0f * k, line, color);
        gfx_draw_line_smooth(s, cx, cy, cx, cy - 3.8f * k, line, color);
        gfx_draw_line_smooth(s, cx, cy, cx + 2.8f * k, cy + 1.6f * k, line, color);
        break;
    default:
        break;
    }
}

static void mark(const struct kui_ui *ui, struct gfx_surface *s, const struct kui_node *n,
                 const struct kui_visual *v)
{
    int32_t turn = n->owner != KUI_NONE ? ui->nodes[n->owner].p.value : n->p.value;
    turn %= 1000;
    if (n->owner != KUI_NONE)
        turn += (int32_t)ui->spin_phase;        /* turned by time (kui_tick) */
    mark_at(s, n->r, n->p.mark, turn, ui->scale, v->color);
}

void kui_mark_draw(struct gfx_surface *s, struct gfx_rect box, enum kui_mark which,
                   uint32_t color, uint32_t scale)
{
    if (s == NULL || (uint32_t)which >= KUI_MARK_COUNT)
        return;
    if (scale < 100 || scale > 400)
        scale = scale < 100 ? 100 : 400;        /* kui's own range (kui_set_scale) */
    mark_at(s, box, which, 0, scale, color);
}

/* The overlay scroll bar (DEFAULT_LOOK batch 2, B): 1.4's kui_scrollbar
 * for kui's own containers too (24 December 2026), so at rest it is the
 * thin pill it always was, and with the pointer near it, on its thumb or
 * dragging it, the wider pill on its faint track (core.c takes the
 * pointer: kui__container_bar). */
static void scroll_bar(const struct kui_ui *ui, struct gfx_surface *s, const struct kui_node *n)
{
    struct kui_scrollbar sb;
    if (kui__container_bar(ui, n, &sb))
        kui_scrollbar_paint(s, &sb, 0, 0, &ui->theme, ui->scale);
}

/* ---------------------------------------------------------- share bars -- */

/* Free space (Disks' draw_hatched): the ground, and lines at 45 degrees
 * 7 points apart, anchored to the surface rather than to r, so the
 * hatching of neighbouring free shares lines up. Drawn inside `clip`. */
static void hatched(const struct kui_ui *ui, struct gfx_surface *s, struct gfx_rect r,
                    struct gfx_rect clip, uint32_t ground, uint32_t line)
{
    struct gfx_rect inside = gfx_rect_intersect(clip, r);
    if (gfx_rect_empty(inside))
        return;
    gfx_set_clip(s, inside);
    gfx_fill_rect(s, r, ground);
    int32_t step = kui__px(ui, 7);
    int64_t from = (int64_t)r.x - r.h;
    from -= ((from % step) + step) % step;
    for (int64_t x = from; x < (int64_t)r.x + r.w; x += step)
        gfx_draw_line_smooth(s, (float)x, (float)(r.y + r.h), (float)(x + r.h), (float)r.y,
                             (float)kui__px(ui, 1), line);
    gfx_set_clip(s, clip);
}

/* A share's face, under its content (kui.h KUI_SHARE). */
static void share_face(const struct kui_ui *ui, struct gfx_surface *s, int32_t i,
                       const struct kui_visual *v, struct gfx_rect clip)
{
    const struct kui_node *n = &ui->nodes[i];
    bool hot = (kui__state(ui, i) & KUI_ST_HOT) != 0;
    const uint32_t *c = ui->theme.color;
    if (n->p.variant == KUI_SHARE_FREE) {
        hatched(ui, s, n->r, clip, c[KUI_C_SHARE_FREE],
                c[hot ? KUI_C_SHARE_LINE_HOT : KUI_C_SHARE_LINE]);
        return;
    }
    uint32_t color = v->color != 0 ? v->color : c[KUI_C_ACCENT];
    gfx_fill_rect(s, n->r, gfx_mix(c[KUI_C_SHARE_GROUND], color, hot ? 0x70 : 0x58));
    /* the bands stay inside the share, however small the layout made it */
    int32_t top = kui__px(ui, 5) < n->r.h ? kui__px(ui, 5) : n->r.h;
    gfx_fill_rect(s, gfx_rect_make(n->r.x, n->r.y, n->r.w, top), color);
    if (n->p.max > 0 && n->p.value > 0) {   /* how full: a band from the left */
        int64_t used = (int64_t)n->r.w * (n->p.value < n->p.max ? n->p.value : n->p.max) /
                       n->p.max;
        int32_t band = kui__px(ui, 6) < n->r.h ? kui__px(ui, 6) : n->r.h;
        gfx_fill_rect(s, gfx_rect_make(n->r.x, n->r.y + n->r.h - band, (int32_t)used, band),
                      color);
    }
}

/* A chosen share's outline, over its content: 2 points in the text
 * colour 2 points inside its edge, and 1 in the accent 4 points inside
 * while its bar has the keys (Disks' map). */
static void share_outline(const struct kui_ui *ui, struct gfx_surface *s, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
    if (!n->p.checked)
        return;
    /* each line only where it fits inside the share (a share squeezed
     * smaller than its outline shows none rather than painting outside) */
    struct gfx_rect outer = gfx_rect_inset(n->r, -kui__px(ui, 2));
    int32_t line = kui__px(ui, 2);
    if (outer.w < 2 * line || outer.h < 2 * line)
        return;
    gfx_draw_rect(s, outer, line, ui->theme.color[KUI_C_TEXT]);
    struct gfx_rect inner = gfx_rect_inset(n->r, -kui__px(ui, 4));
    const struct kui_node *bar = &ui->nodes[n->parent];
    if (bar->kind == KUI_SHAREBAR && bar->id == ui->focus && ui->focus_visible &&
        ui->window_active && kui__focusable(bar))
        if (inner.w >= 2 * kui__px(ui, 1) && inner.h >= 2 * kui__px(ui, 1))
            gfx_draw_rect(s, inner, kui__px(ui, 1), ui->theme.color[KUI_C_ACCENT]);
}

static void paint_node(struct kui_ui *ui, struct gfx_surface *s, int32_t i,
                       struct gfx_rect area)
{
    const struct kui_node *n = &ui->nodes[i];
#ifdef KUI_HOST
    kui__test_visits++;
#endif
    /* a leaf away from the area has nothing to draw there - but its area
     * includes the focus ring's margin (kui__shown), or a ring next to a
     * repainted neighbour would be painted over and not drawn again */
    if (n->first == KUI_NONE && !gfx_rect_overlaps(area, kui__shown(ui, i)))
        return;
    /* audit 15 (F6): nor has a container whose whole subtree paints away
     * from it - one visit per damage rect to every container was
     * O(rects x nodes) */
    if (i != 0 && ui->ink == KUI__INK_READY && !gfx_rect_overlaps(area, n->ink))
        return;
    struct kui_visual v;
    kui__visual(ui, i, &v);
    if (!v.visible)
        return;                         /* and all inside it */
    struct gfx_rect clip = gfx_rect_intersect(area, n->clip);
    gfx_set_clip(s, clip);
    if (n->kind == KUI_LAYER) {
        /* a pop-up's face (DEFAULT_LOOK batch 3): look_flyout - a soft shadow,
         * the flyout colour, a faint edge - or look_dialog over look_dim */
        struct gfx_rect window = gfx_rect_make(0, 0, ui->width, ui->height);
        if (n->p.variant == KUI_LAYER_DIALOG) {
            gfx_set_clip(s, gfx_rect_intersect(area, window));
            gfx_fill_rect(s, window, ui->theme.color[KUI_C_DIM]);
            int32_t radius = kui__px(ui, 12);
            gfx_draw_shadow(s, n->r, radius, kui__px(ui, 18), ui->theme.color[KUI_C_DIALOG_SHADOW]);
            gfx_fill_round_rect(s, n->r, radius, ui->theme.color[KUI_C_DIALOG]);
            gfx_draw_round_rect(s, n->r, radius, 1, ui->theme.color[KUI_C_DIALOG_BORDER]);
        } else {
            gfx_set_clip(s, gfx_rect_intersect(area, kui__shown(ui, i)));
            int32_t radius = kui__px(ui, n->p.variant == KUI_LAYER_TOOLTIP ? 6
                                       : n->p.variant == KUI_LAYER_TOAST ? 10 : 8);
            struct gfx_rect shadow = n->r;
            shadow.y += kui__px(ui, 3);
            gfx_draw_shadow(s, shadow, radius, kui__px(ui, 12), ui->theme.color[KUI_C_FLYOUT_SHADOW]);
            gfx_fill_round_rect(s, n->r, radius, ui->theme.color[KUI_C_FLYOUT]);
            gfx_draw_round_rect(s, n->r, radius, 1, ui->theme.color[KUI_C_CARD_BORDER]);
        }
        gfx_set_clip(s, clip);
    } else if (!kui__is_control(n->kind)) {
        /* a face: a control draws none of its own (its template's parts do) */
        uint32_t face = i == 0 ? ui->theme.color[KUI_C_WINDOW] : v.background;
        if (face != 0)
            gfx_fill_round_rect(s, n->r, v.radius, face);
        if (v.border != 0)
            gfx_draw_round_rect(s, n->r, v.radius, 1, v.border);
    }
    switch (n->kind) {
    case KUI_TEXT:
        text(ui, s, n, &v);
        break;
    case KUI_EDITOR:
        kui__edit_paint(ui, s, i, &v);
        break;
    case KUI_MARK: {
        /* a mark stays inside its box (the check keeps its size, so in a
         * box smaller than it, it is cut rather than drawn outside) */
        struct gfx_rect inside = gfx_rect_intersect(clip, n->r);
        if (!gfx_rect_empty(inside)) {
            gfx_set_clip(s, inside);
            mark(ui, s, n, &v);
        }
        break;
    }
    case KUI_IMAGE:
        if (n->p.image != NULL && n->p.image->width > 0 && n->p.image->height > 0 &&
            !gfx_rect_empty(n->r)) {
            /* scaled to fit, keeping its shape, centred */
            const struct gfx_surface *img = n->p.image;
            int64_t w = n->r.w, h = (int64_t)img->height * n->r.w / img->width;
            if (h > n->r.h) {
                h = n->r.h;
                w = (int64_t)img->width * n->r.h / img->height;
            }
            struct gfx_rect to = gfx_rect_make(n->r.x + (int32_t)((n->r.w - w) / 2),
                                               n->r.y + (int32_t)((n->r.h - h) / 2),
                                               (int32_t)w, (int32_t)h);
            struct gfx_rect inside = gfx_rect_intersect(clip, n->r);
            if (!gfx_rect_empty(to) && !gfx_rect_empty(inside)) {
                if (v.color != 0)       /* a shape in a colour: a tool button's icon */
                    blit_shape(s, to, img, v.color, inside);
                else
                    blit_rounded(s, to, img, v.radius, inside);
            }
        }
        break;
    case KUI_SHARE:
        share_face(ui, s, i, &v, clip);
        break;
    case KUI_SHAREBAR:
        if (n->first == KUI_NONE) {     /* no shares: all of it is free */
            hatched(ui, s, n->r, clip, ui->theme.color[KUI_C_SHARE_FREE],
                    ui->theme.color[KUI_C_SHARE_LINE]);
            if (n->placeholder_len > 0) {
                gfx_set_clip(s, gfx_rect_intersect(clip, n->r));
                gfx_draw_text_in_n(s, kui__font(ui, n), n->r, ui->text + n->placeholder,
                                   n->placeholder_len, GFX_ALIGN_CENTER,
                                   ui->theme.color[KUI_C_TEXT_2]);
                gfx_set_clip(s, clip);
            }
        }
        break;
    case KUI_CUSTOM:
        if (n->painter.paint != NULL || n->painter.paint_state != NULL) {
            struct gfx_rect inside = gfx_rect_intersect(clip, n->r);
            if (!gfx_rect_empty(inside)) {
                gfx_set_clip(s, inside);
                if (n->painter.paint_state != NULL)
                    n->painter.paint_state(n->painter.user, s, n->r, &ui->theme, ui->scale,
                                           kui__state(ui, (int32_t)(n - ui->nodes)));
                else
                    n->painter.paint(n->painter.user, s, n->r, &ui->theme, ui->scale);
            }
        }
        break;
    default:
        break;
    }
    for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
        if (ui->nodes[c].kind != KUI_LAYER)
            paint_node(ui, s, c, area);
    if (i == 0)                         /* pop-ups over everything, in order */
        for (uint32_t k = 0; k < ui->layer_count; k++)
            paint_node(ui, s, ui->layers[k], area);
    gfx_set_clip(s, clip);
    if (kui__scrolls(n->kind)) {
        /* inside the scroller, even one narrower than the bar (the fuzzer
         * found a 0-wide list's thumb left behind when it went away) */
        gfx_set_clip(s, gfx_rect_intersect(clip, n->r));
        scroll_bar(ui, s, n);
        gfx_set_clip(s, clip);
    }
    if (n->kind == KUI_CELL) {
        /* the data grid's lines between cells (right and bottom: the next
         * cell draws its own), and the current cell outlined in the accent
         * (DEFAULT_LOOK batch 7, B) - all inside the cell: one with no
         * height draws nothing (the fuzzer found its line left above it) */
        gfx_set_clip(s, gfx_rect_intersect(gfx_rect_intersect(area, n->clip), n->r));
        gfx_draw_vline(s, n->r.x + n->r.w - 1, n->r.y, n->r.h, ui->theme.color[KUI_C_GRID_LINE]);
        gfx_draw_hline(s, n->r.x, n->r.y + n->r.h - 1, n->r.w, ui->theme.color[KUI_C_GRID_LINE]);
        if (n->p.checked)
            gfx_draw_rect(s, n->r, kui__px(ui, 2), ui->theme.color[KUI_C_ACCENT]);
    }
    if (n->kind == KUI_SHARE) {
        gfx_set_clip(s, gfx_rect_intersect(area, n->clip));
        share_outline(ui, s, i);
    }
    if (segment_hairline(ui, i)) {
        /* a hairline between two unchosen parts (DEFAULT_LOOK batch 5) */
        int32_t inset = kui__px(ui, 7);
        gfx_set_clip(s, gfx_rect_intersect(gfx_rect_intersect(area, n->clip), n->r));
        gfx_draw_vline(s, n->r.x, n->r.y + inset, n->r.h - 2 * inset,
                       ui->theme.color[KUI_C_SEPARATOR]);
    }
    if (ring_on(ui, i)) {
        /* round the ring part, just outside it (kui__shown says where) */
        int32_t ring = ring_of(ui, n);
        struct kui_visual rv;
        kui__visual(ui, ring, &rv);
        int32_t radius = ring == i ? size(ui, KUI_S_RADIUS) : rv.radius;
        int32_t out = kui__px(ui, 3);
        gfx_set_clip(s, gfx_rect_intersect(area, kui__shown(ui, i)));
        gfx_draw_round_rect(s, gfx_rect_inset(ui->nodes[ring].r, out), radius + out,
                            size(ui, KUI_S_FOCUS_RING), ui->theme.color[KUI_C_FOCUS_RING]);
    }
}

void kui__paint_area(struct kui_ui *ui, struct gfx_surface *s, struct gfx_rect area)
{
    area = gfx_rect_intersect(area, gfx_rect_make(0, 0, ui->width, ui->height));
    area = gfx_rect_intersect(area, gfx_rect_make(0, 0, s->width, s->height));
    if (gfx_rect_empty(area) || ui->node_count == 0)
        return;
    kui__ground_pass(ui);               /* painting changes no state */
    paint_node(ui, s, 0, area);
    kui__ground_pass_end(ui);
    gfx_reset_clip(s);
}
