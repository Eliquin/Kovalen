/*
 * view.c - the canvas element: where the picture is shown, zoomed and
 * scrolled.
 *
 * LAYOUT: the canvas is one kui custom element (ui.c) between the ribbon
 * and the status bar. Inside it, the workspace - a ground with the
 * canvas at its top-left - and scroll bars where the canvas doesn't fit.
 * Every position here is the element's pixels from its top-left (its
 * painter draws into a surface whose (0, 0) is that corner). Full screen
 * shows only the picture.
 *
 * COLOURS come from the theme (view_colors): the dark theme keeps today's
 * ground (#1B1B1D) and scroll bars; the light one a light grey ground.
 *
 * ZOOM is a whole number of EIGHTHS (8 = 100%), from 1 (12.5%) to 64
 * (800%). Integer zoom keeps the coordinate maps exact: see paint.h.
 * Zoomed in, every picture pixel is a crisp square of window pixels
 * ("nearest neighbour"); zoomed out, each window pixel shows the picture
 * pixel under its corner.
 *
 * DRAWING ONLY WHAT IS NEEDED. Changes are noted as damaged rectangles
 * (view_damage), which become the element's changed parts for kui, and
 * painting is done per rectangle with the surface's clip set to it: a stroke on a 4000 x 3000 picture repaints a few
 * hundred window pixels, not the window. view_render_canvas draws only
 * the visible part of the picture, from a column table worked out once
 * per call and rows copied whole when zoomed in - no allocation, no
 * per-pixel division.
 */
#include "paint.h"

/* ---------------------------------------------------------- damage -- */

void view_damage(struct gfx_rect r)
{
    struct view *v = &app.view;
    r = gfx_rect_intersect(r, gfx_rect_make(0, 0, v->width, v->height));
    if (gfx_rect_empty(r))
        return;
    for (int i = 0; i < v->damage_count; i++) {
        /* Overlapping or touching: merge (fewer, bigger rectangles are
         * cheaper to present than many small ones). */
        struct gfx_rect grown = gfx_rect_inset(v->damage[i], 8);
        if (gfx_rect_overlaps(grown, r)) {
            v->damage[i] = gfx_rect_union(v->damage[i], r);
            return;
        }
    }
    if (v->damage_count < (int)(sizeof v->damage / sizeof v->damage[0]))
        v->damage[v->damage_count++] = r;
    else
        v->damage[v->damage_count - 1] = gfx_rect_union(v->damage[v->damage_count - 1], r);
}

void view_damage_all(void)
{
    struct view *v = &app.view;
    v->damage_count = 0;
    view_damage(gfx_rect_make(0, 0, v->width, v->height));
}

void view_damage_canvas(struct gfx_rect r, int32_t grow)
{
    if (gfx_rect_empty(r))
        return;
    struct gfx_rect s = gfx_rect_inset(view_rect_from_canvas(r), grow);
    view_damage(gfx_rect_intersect(s, app.view.workspace));
}

/* ------------------------------------------------------ coordinates -- */

/* Division rounding down / up, also for negative numbers. */
static int64_t floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

static int64_t ceil_div(int64_t a, int64_t b)
{
    return -floor_div(-a, b);
}

int32_t zoom_to_canvas(int32_t s, int32_t origin, int32_t zoom)
{
    return (int32_t)floor_div(((int64_t)s - origin) * ZOOM_ONE, zoom);
}

int32_t zoom_from_canvas(int64_t c, int32_t origin, int32_t zoom)
{
    return (int32_t)(origin + ceil_div(c * zoom, ZOOM_ONE));
}

int32_t view_origin_x(void)
{
    struct view *v = &app.view;
    return (int32_t)(v->workspace.x + CANVAS_PAD - v->scroll_x);
}

int32_t view_origin_y(void)
{
    struct view *v = &app.view;
    return (int32_t)(v->workspace.y + CANVAS_PAD - v->scroll_y);
}

int32_t view_to_canvas_x(int32_t sx)
{
    return zoom_to_canvas(sx, view_origin_x(), app.view.zoom);
}

int32_t view_to_canvas_y(int32_t sy)
{
    return zoom_to_canvas(sy, view_origin_y(), app.view.zoom);
}

float view_to_canvas_fx(int32_t sx)
{
    return (float)((double)(sx - view_origin_x()) + 0.5) * ZOOM_ONE / (float)app.view.zoom;
}

float view_to_canvas_fy(int32_t sy)
{
    return (float)((double)(sy - view_origin_y()) + 0.5) * ZOOM_ONE / (float)app.view.zoom;
}

int32_t view_from_canvas_x(int64_t x)
{
    return zoom_from_canvas(x, view_origin_x(), app.view.zoom);
}

int32_t view_from_canvas_y(int64_t y)
{
    return zoom_from_canvas(y, view_origin_y(), app.view.zoom);
}

struct gfx_rect view_rect_from_canvas(struct gfx_rect r)
{
    int32_t x0 = view_from_canvas_x(r.x), y0 = view_from_canvas_y(r.y);
    int32_t x1 = view_from_canvas_x((int64_t)r.x + r.w);
    int32_t y1 = view_from_canvas_y((int64_t)r.y + r.h);
    return gfx_rect_make(x0, y0, x1 - x0, y1 - y0);
}

struct gfx_rect view_canvas_rect(void)
{
    return view_rect_from_canvas(gfx_surface_rect(&app.img));
}

/* The three handles that change the canvas size: 0 right edge, 1
 * bottom edge, 2 the corner. */
struct gfx_rect view_canvas_handle(int which)
{
    struct gfx_rect c = view_canvas_rect();
    int32_t x = which == 1 ? c.x + c.w / 2 - HANDLE_SIZE / 2 : c.x + c.w;
    int32_t y = which == 0 ? c.y + c.h / 2 - HANDLE_SIZE / 2 : c.y + c.h;
    return gfx_rect_make(x, y, HANDLE_SIZE, HANDLE_SIZE);
}

/* ------------------------------------------------------------ layout -- */

/* The window pixels the canvas plus its padding and handles take. */
static int64_t content_w(void)
{
    return 2 * CANVAS_PAD + ceil_div((int64_t)app.img.width * app.view.zoom, ZOOM_ONE) +
           HANDLE_SIZE;
}

static int64_t content_h(void)
{
    return 2 * CANVAS_PAD + ceil_div((int64_t)app.img.height * app.view.zoom, ZOOM_ONE) +
           HANDLE_SIZE;
}

static void clamp_scroll(void)
{
    struct view *v = &app.view;
    int64_t max_x = content_w() - v->workspace.w, max_y = content_h() - v->workspace.h;
    if (v->scroll_x > max_x)
        v->scroll_x = max_x;
    if (v->scroll_y > max_y)
        v->scroll_y = max_y;
    if (v->scroll_x < 0)
        v->scroll_x = 0;
    if (v->scroll_y < 0)
        v->scroll_y = 0;
}

void view_layout(void)
{
    struct view *v = &app.view;
    struct gfx_rect none = gfx_rect_make(0, 0, 0, 0);
    v->hbar.rect = v->vbar.rect = none;
    struct gfx_rect ws = gfx_rect_make(0, 0, v->width > 0 ? v->width : 0,
                                       v->height > 0 ? v->height : 0);
    if (!app.full_screen) {
        /* Scroll bars where the content doesn't fit; one of them takes
         * room from the other direction, so decide twice. */
        bool need_h = false, need_v = false;
        for (int pass = 0; pass < 2; pass++) {
            need_h = content_w() > ws.w - (need_v ? SCROLLBAR : 0);
            need_v = content_h() > ws.h - (need_h ? SCROLLBAR : 0);
        }
        if (need_v && ws.w > SCROLLBAR) {
            v->vbar.rect = gfx_rect_make(ws.x + ws.w - SCROLLBAR, ws.y, SCROLLBAR,
                                         ws.h - (need_h ? SCROLLBAR : 0));
            ws.w -= SCROLLBAR;
        }
        if (need_h && ws.h > SCROLLBAR) {
            v->hbar.rect = gfx_rect_make(ws.x, ws.y + ws.h - SCROLLBAR, ws.w, SCROLLBAR);
            ws.h -= SCROLLBAR;
        }
    }
    v->workspace = ws;
    clamp_scroll();
    v->hbar.vertical = false;
    v->hbar.total = content_w();
    v->hbar.visible = ws.w;
    v->hbar.position = v->scroll_x;
    v->vbar.vertical = true;
    v->vbar.total = content_h();
    v->vbar.visible = ws.h;
    v->vbar.position = v->scroll_y;
}

/* ---------------------------------------------------------- scrolling -- */

void view_scroll_to(int64_t x, int64_t y)
{
    struct view *v = &app.view;
    int64_t old_x = v->scroll_x, old_y = v->scroll_y;
    v->scroll_x = x;
    v->scroll_y = y;
    clamp_scroll();
    if (v->scroll_x != old_x || v->scroll_y != old_y) {
        v->hbar.position = v->scroll_x;
        v->vbar.position = v->scroll_y;
        view_damage(v->workspace);
        view_damage(v->hbar.rect);
        view_damage(v->vbar.rect);
    }
}

void view_zoom_at(int32_t zoom, int32_t sx, int32_t sy)
{
    struct view *v = &app.view;
    if (zoom < ZOOM_MIN)
        zoom = ZOOM_MIN;
    if (zoom > ZOOM_MAX)
        zoom = ZOOM_MAX;
    if (zoom == v->zoom)
        return;
    /* The picture point under (sx, sy), with fractions... */
    double fx = (double)(sx - view_origin_x()) * ZOOM_ONE / v->zoom;
    double fy = (double)(sy - view_origin_y()) * ZOOM_ONE / v->zoom;
    v->zoom = zoom;
    view_layout();
    /* ...must stay under (sx, sy): origin = sx - fx * zoom / 8. */
    double origin_x = sx - fx * zoom / ZOOM_ONE, origin_y = sy - fy * zoom / ZOOM_ONE;
    v->scroll_x = (int64_t)(v->workspace.x + CANVAS_PAD - origin_x);
    v->scroll_y = (int64_t)(v->workspace.y + CANVAS_PAD - origin_y);
    view_layout();
    view_damage_all();
}

/* The zoom levels the buttons and keys step through. */
static const int32_t zoom_steps[] = { 1, 2, 4, 6, 8, 12, 16, 24, 32, 40, 48, 56, 64 };
#define ZOOM_STEPS (int)(sizeof zoom_steps / sizeof zoom_steps[0])

void view_zoom_step(int direction, int32_t sx, int32_t sy)
{
    int32_t z = app.view.zoom, next = z;
    if (direction > 0) {
        for (int i = 0; i < ZOOM_STEPS; i++)
            if (zoom_steps[i] > z) {
                next = zoom_steps[i];
                break;
            }
    } else {
        for (int i = ZOOM_STEPS - 1; i >= 0; i--)
            if (zoom_steps[i] < z) {
                next = zoom_steps[i];
                break;
            }
    }
    view_zoom_at(next, sx, sy);
}

void view_zoom_fit(void)
{
    struct view *v = &app.view;
    /* The room without scroll bars (fitting removes them). */
    int64_t room_w = v->width - 2 * CANVAS_PAD - HANDLE_SIZE;
    int64_t room_h = v->height - 2 * CANVAS_PAD - HANDLE_SIZE;
    int32_t z = ZOOM_MAX;
    while (z > ZOOM_MIN && (ceil_div((int64_t)app.img.width * z, ZOOM_ONE) > room_w ||
                            ceil_div((int64_t)app.img.height * z, ZOOM_ONE) > room_h))
        z--;
    v->zoom = z;
    v->scroll_x = v->scroll_y = 0;
    view_layout();
    view_damage_all();
}

/* The slider's scale: 0-500 is 12.5% to 100%, 500-1000 is 100% to 800%,
 * so 100% sits in the middle as in Windows' Paint. */
uint32_t zoom_to_permille(int32_t zoom)
{
    if (zoom <= ZOOM_MIN)
        return 0;
    if (zoom >= ZOOM_MAX)
        return 1000;
    if (zoom <= ZOOM_ONE)
        return (uint32_t)((zoom - ZOOM_MIN) * 500 / (ZOOM_ONE - ZOOM_MIN));
    return (uint32_t)(500 + (zoom - ZOOM_ONE) * 500 / (ZOOM_MAX - ZOOM_ONE));
}

int32_t zoom_from_permille(uint32_t permille)
{
    if (permille > 1000)
        permille = 1000;
    if (permille <= 500)
        return ZOOM_MIN + (int32_t)((permille * (ZOOM_ONE - ZOOM_MIN) + 250) / 500);
    return ZOOM_ONE + (int32_t)(((permille - 500) * (ZOOM_MAX - ZOOM_ONE) + 250) / 500);
}

void zoom_text(int32_t zoom, char *out, size_t size)
{
    if ((zoom * 100) % ZOOM_ONE == 0)
        snprintf(out, size, "%d%%", (int)(zoom * 100 / ZOOM_ONE));
    else
        snprintf(out, size, "%d.%d%%", (int)(zoom * 100 / ZOOM_ONE),
                 (int)(zoom * 1000 / ZOOM_ONE % 10));
}

/* ----------------------------------------------------------- colours -- */

void view_colors(struct view_colors *c, const struct kui_theme *theme, bool dark)
{
    /* The canvas sits on a ground darker than the window in the dark
     * theme (today's #1B1B1D) and a little darker than the window in the
     * light one, so the white page stands out in both. */
    c->ground = dark ? gfx_rgb(0x1B, 0x1B, 0x1D) : gfx_rgb(0xE3, 0xE5, 0xE8);
    c->edge = dark ? gfx_rgba(0x00, 0x00, 0x00, 0x90) : gfx_rgba(0x00, 0x00, 0x00, 0x40);
    c->ink = kui_theme_color(theme, KUI_C_TEXT);
    c->thumb = kui_theme_color(theme, KUI_C_SCROLL_THUMB);
    c->thumb_near = kui_theme_color(theme, KUI_C_SCROLL_THUMB_NEAR);
    c->thumb_drag = kui_theme_color(theme, KUI_C_SCROLL_THUMB_DRAG);
    c->track = kui_theme_color(theme, KUI_C_SCROLL_TRACK);
    c->grid = gfx_rgba(0x80, 0x80, 0x80, 0x70);
}

/* ----------------------------------------------------------- drawing -- */

void view_render_canvas(struct gfx_surface *dst, struct gfx_rect clip, int32_t origin_x,
                        int32_t origin_y, int32_t zoom, const struct gfx_surface *img)
{
    /* Column -> picture x, for the widest window there can be. */
    static int32_t xmap[16384];
    struct gfx_rect shown = gfx_rect_make(
        origin_x, origin_y, (int32_t)ceil_div((int64_t)img->width * zoom, ZOOM_ONE),
        (int32_t)ceil_div((int64_t)img->height * zoom, ZOOM_ONE));
    struct gfx_rect r = gfx_rect_intersect(gfx_rect_intersect(shown, clip), dst->clip);
    r = gfx_rect_intersect(r, gfx_surface_rect(dst));
    if (gfx_rect_empty(r) || r.w > (int32_t)(sizeof xmap / sizeof xmap[0]))
        return;
    for (int32_t i = 0; i < r.w; i++) {
        int32_t x = zoom_to_canvas(r.x + i, origin_x, zoom);
        xmap[i] = x < img->width ? x : img->width - 1;
    }
    int32_t previous = -1;
    uint32_t *previous_row = NULL;
    for (int32_t y = r.y; y < r.y + r.h; y++) {
        int32_t cy = zoom_to_canvas(y, origin_y, zoom);
        if (cy >= img->height)
            cy = img->height - 1;
        uint32_t *out = dst->pixels + (size_t)y * dst->stride + r.x;
        if (cy == previous) {
            /* Zoomed in, the next window row shows the same picture row:
             * copy the one just made. */
            memcpy(out, previous_row, (size_t)r.w * 4);
            continue;
        }
        const uint32_t *src = img->pixels + (size_t)cy * img->stride;
        if (zoom == ZOOM_ONE) {
            memcpy(out, src + xmap[0], (size_t)r.w * 4);
        } else {
            for (int32_t i = 0; i < r.w; i++)
                out[i] = src[xmap[i]];
        }
        previous = cy;
        previous_row = out;
    }
}

/* A handle: a small white square with a dark edge (on any picture). */
void view_handle_paint(struct gfx_surface *s, struct gfx_rect r)
{
    gfx_fill_rect(s, r, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_rect(s, r, 1, gfx_rgb(0x30, 0x30, 0x30));
}

/* The pixel grid: a line on every picture pixel edge (zoomed in). */
static void grid_paint(struct gfx_surface *s, struct gfx_rect clip)
{
    struct gfx_rect c = gfx_rect_intersect(clip, view_canvas_rect());
    if (gfx_rect_empty(c))
        return;
    int32_t x0 = view_to_canvas_x(c.x), x1 = view_to_canvas_x(c.x + c.w - 1);
    int32_t y0 = view_to_canvas_y(c.y), y1 = view_to_canvas_y(c.y + c.h - 1);
    for (int32_t x = x0; x <= x1 + 1; x++)
        gfx_draw_vline(s, view_from_canvas_x(x), c.y, c.h, app.view.colors.grid);
    for (int32_t y = y0; y <= y1 + 1; y++)
        gfx_draw_hline(s, c.x, view_from_canvas_y(y), c.w, app.view.colors.grid);
}

/* A dotted rectangle outline (the new canvas size while dragging). */
static void dotted_rect(struct gfx_surface *s, struct gfx_rect r)
{
    uint32_t ink = app.view.colors.ink;
    for (int32_t x = r.x; x < r.x + r.w; x += 2) {
        gfx_put_pixel(s, x, r.y, ink);
        gfx_put_pixel(s, x, r.y + r.h - 1, ink);
    }
    for (int32_t y = r.y; y < r.y + r.h; y += 2) {
        gfx_put_pixel(s, r.x, y, ink);
        gfx_put_pixel(s, r.x + r.w - 1, y, ink);
    }
}

/* A scroll bar in the theme's colours: the shared look's shape (a thin
 * pill along the far edge, thicker with the pointer on it, the track
 * only then), kui's colours. */
static void scrollbar_paint(struct gfx_surface *s, const struct look_scrollbar *sb)
{
    const struct view_colors *c = &app.view.colors;
    struct gfx_rect r = sb->rect;
    gfx_fill_rect(s, r, c->ground);
    bool active = sb->hot != LOOK_SCROLL_NONE || sb->pressed;
    if (active) {
        struct gfx_rect t = gfx_rect_make(r.x + 2, r.y + 2, r.w - 4, r.h - 4);
        gfx_fill_round_rect(s, t, (sb->vertical ? t.w : t.h) / 2, c->track);
    }
    struct gfx_rect thumb = look_scrollbar_thumb(sb);
    if (gfx_rect_empty(thumb))
        return;
    int32_t thick = active ? 8 : 6;
    struct gfx_rect pill = sb->vertical
        ? gfx_rect_make(r.x + r.w - 2 - thick, thumb.y, thick, thumb.h)
        : gfx_rect_make(thumb.x, r.y + r.h - 2 - thick, thumb.w, thick);
    uint32_t color = sb->hot == LOOK_SCROLL_THUMB && sb->pressed ? c->thumb_drag
                   : active                                      ? c->thumb_near
                                                                 : c->thumb;
    gfx_fill_round_rect(s, pill, thick / 2, color);
}

void view_paint_workspace(struct gfx_surface *s, struct gfx_rect clip)
{
    struct view *v = &app.view;
    struct gfx_rect saved = s->clip;
    struct gfx_rect c = gfx_rect_intersect(clip, v->workspace);
    if (!gfx_rect_empty(c)) {
        gfx_set_clip(s, c);
        struct gfx_rect canvas = view_canvas_rect();
        /* The ground around the canvas (not under it: it is covered). */
        struct gfx_rect around[4] = {
            gfx_rect_make(c.x, c.y, c.w, canvas.y - c.y),
            gfx_rect_make(c.x, canvas.y + canvas.h, c.w, c.y + c.h - (canvas.y + canvas.h)),
            gfx_rect_make(c.x, canvas.y, canvas.x - c.x, canvas.h),
            gfx_rect_make(canvas.x + canvas.w, canvas.y, c.x + c.w - (canvas.x + canvas.w),
                          canvas.h),
        };
        for (int i = 0; i < 4; i++)
            gfx_fill_rect(s, gfx_rect_intersect(around[i], c), v->colors.ground);
        gfx_draw_rect(s, gfx_rect_inset(canvas, 1), 1, v->colors.edge);
        view_render_canvas(s, c, view_origin_x(), view_origin_y(), v->zoom, &app.img);
        if (app.grid && v->zoom >= ZOOM_GRID)
            grid_paint(s, c);
        tools_paint_overlay(s, c);
        if (app.drag == DRAG_CANVAS)
            dotted_rect(s, view_rect_from_canvas(gfx_rect_make(0, 0, app.canvas_w,
                                                               app.canvas_h)));
        for (int i = 0; i < 3; i++)
            view_handle_paint(s, view_canvas_handle(i));
        gfx_set_clip(s, saved);
    }
    /* The scroll bars, and the square where they meet. */
    if (!gfx_rect_empty(v->hbar.rect) || !gfx_rect_empty(v->vbar.rect)) {
        struct gfx_rect bars = gfx_rect_union(v->hbar.rect, v->vbar.rect);
        struct gfx_rect b = gfx_rect_intersect(clip, gfx_rect_union(bars, v->workspace));
        gfx_set_clip(s, gfx_rect_intersect(b, saved));
        if (!gfx_rect_empty(v->hbar.rect))
            scrollbar_paint(s, &v->hbar);
        if (!gfx_rect_empty(v->vbar.rect))
            scrollbar_paint(s, &v->vbar);
        if (!gfx_rect_empty(v->hbar.rect) && !gfx_rect_empty(v->vbar.rect))
            gfx_fill_rect(s, gfx_rect_make(v->vbar.rect.x, v->hbar.rect.y, SCROLLBAR, SCROLLBAR),
                          v->colors.ground);
        gfx_set_clip(s, saved);
    }
}

void view_paint_fullscreen(struct gfx_surface *s, struct gfx_rect clip)
{
    struct view *v = &app.view;
    /* The picture at 100%, or smaller if that is what fits, centred. */
    int32_t z = ZOOM_ONE;
    while (z > ZOOM_MIN && (ceil_div((int64_t)app.img.width * z, ZOOM_ONE) > v->width ||
                            ceil_div((int64_t)app.img.height * z, ZOOM_ONE) > v->height))
        z--;
    int32_t w = (int32_t)ceil_div((int64_t)app.img.width * z, ZOOM_ONE);
    int32_t h = (int32_t)ceil_div((int64_t)app.img.height * z, ZOOM_ONE);
    int32_t ox = (v->width - w) / 2, oy = (v->height - h) / 2;
    gfx_fill_rect(s, clip, gfx_rgb(0, 0, 0));
    view_render_canvas(s, clip, ox, oy, z, &app.img);
}
