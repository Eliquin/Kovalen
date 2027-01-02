/*
 * tools.c - what the mouse and keyboard do on the picture, tool by tool.
 *
 *   Pencil, brushes, eraser   a STROKE: drawn as the mouse moves, every
 *                             new point joined to the last by a line (so
 *                             a fast flick leaves no gaps), one undo step
 *                             from button down to button up.
 *   Fill, colour picker       one click.
 *   Magnifier                 a click zooms in there, a right-click or
 *                             Shift+click zooms out.
 *   Shapes                    drag out a box (or a line); the shape then
 *                             stays ADJUSTABLE - handles resize it, a drag
 *                             inside moves it, the style and colours can
 *                             still change - until a click elsewhere,
 *                             Enter or another tool commits it. Curves
 *                             take two more clicks to bend; polygons a
 *                             click per corner, closed by a double-click
 *                             or a click on the first corner.
 *   Select (rectangle/free)   drag out an area; drag inside it to move
 *                             (Ctrl: a copy), drag a handle to stretch.
 *   Text                      drag out a box, type; a click outside
 *                             commits.
 *
 * LIVE PREVIEWS. Shapes, a moving selection and the text box are drawn
 * on the real picture, inside an open "live" history step: before each
 * redraw, history_restore_drawn puts back exactly the tiles the previous
 * preview changed. Committing closes the step (one undo for the whole
 * thing); cancelling (Esc, or Undo while it is open) restores the tiles.
 *
 * Drawing uses colour 1 (the eraser always paints colour 2); the right
 * button (tools_pointer's button 1) uses colour 2: strokes and shapes in
 * it, fill with it, pick into it, zoom out. Positions are the canvas
 * element's pixels (view.c).
 */
#include "paint.h"

const int32_t size_choices[SIZE_COUNT] = { 1, 2, 3, 4, 5, 8, 12, 20 };
const int32_t text_sizes[TEXT_SIZE_COUNT] = { 11, 13, 16, 20, 28, 32, 40, 56, 84 };

#define DOUBLE_CLICK_MS 450
#define SPRAY_EVERY_MS  30
#define LASSO_MAX       4096

/* The picture area the last live preview drew (for repainting it). */
static struct gfx_rect live_bounds;

static const char *const shape_names[SHAPE_COUNT] = {
    "Line", "Curve", "Rectangle", "Rounded rectangle", "Ellipse", "Polygon", "Triangle",
    "Right triangle", "Diamond", "Hexagon", "Arrow", "Star",
};

/* ------------------------------------------------------------ helpers -- */

static struct target make_target(uint32_t color)
{
    struct target t;
    target_init(&t, &app.img, &app.hist);
    t.color = color;
    return t;
}

/* Report a failed touch (memory) once per operation. */
static void check_target(const struct target *t)
{
    if (t->error == -ENOMEM)
        status_message(true, "Not enough memory: %s",
                       app.hist.live ? "part of this could not be drawn."
                                     : "this change can't be undone.");
    else if (t->error < 0)
        status_message(true, "Part of this could not be drawn: %s", paint_error_text(t->error));
}

static bool shift_down(const struct input_event *e)
{
    return (e->modifiers & MOD_SHIFT) != 0;
}

static bool ctrl_down(const struct input_event *e)
{
    return (e->modifiers & MOD_CTRL) != 0;
}

/* The box from (x0, y0) to (x1, y1), both pixels included. */
static struct gfx_rect box_between(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    int32_t l = x0 < x1 ? x0 : x1, r = x0 < x1 ? x1 : x0;
    int32_t t = y0 < y1 ? y0 : y1, b = y0 < y1 ? y1 : y0;
    return gfx_rect_make(l, t, r - l + 1, b - t + 1);
}

/* The 8 handles of window rectangle r. */
static struct gfx_rect handle_rect(struct gfx_rect r, enum handle h)
{
    int32_t hs = HANDLE_SIZE;
    int32_t xs[3] = { r.x - hs, r.x + r.w / 2 - hs / 2, r.x + r.w };
    int32_t ys[3] = { r.y - hs, r.y + r.h / 2 - hs / 2, r.y + r.h };
    static const int col[8] = { 0, 1, 2, 2, 2, 1, 0, 0 };
    static const int row[8] = { 0, 0, 0, 1, 2, 2, 2, 1 };
    return gfx_rect_make(xs[col[h]], ys[row[h]], hs, hs);
}

static enum handle handle_at(struct gfx_rect r, int32_t x, int32_t y)
{
    for (int h = H_NW; h <= H_W; h++)
        if (gfx_rect_contains(gfx_rect_inset(handle_rect(r, (enum handle)h), 3), x, y))
            return (enum handle)h;
    return H_NONE;
}

/* Box `start` with handle h dragged by (dx, dy) picture pixels. */
static struct gfx_rect box_dragged(struct gfx_rect start, enum handle h, int32_t dx, int32_t dy)
{
    int32_t x0 = start.x, y0 = start.y, x1 = start.x + start.w, y1 = start.y + start.h;
    if (h == H_NW || h == H_W || h == H_SW)
        x0 += dx;
    if (h == H_NE || h == H_E || h == H_SE)
        x1 += dx;
    if (h == H_NW || h == H_N || h == H_NE)
        y0 += dy;
    if (h == H_SW || h == H_S || h == H_SE)
        y1 += dy;
    if (x1 < x0) { int32_t t = x0; x0 = x1; x1 = t; }
    if (y1 < y0) { int32_t t = y0; y0 = y1; y1 = t; }
    if (x1 == x0) x1 = x0 + 1;
    if (y1 == y0) y1 = y0 + 1;
    return gfx_rect_make(x0, y0, x1 - x0, y1 - y0);
}

/* The effective tip size of the drawing tools (see the Size menu). */
static int32_t tool_size(void)
{
    int32_t s = app.size;
    switch (app.tool) {
    case TOOL_ERASER: return s * 3 + 5;
    case TOOL_BRUSH:
        switch (app.brush) {
        case BRUSH_ROUND:         return s * 2 + 2;
        case BRUSH_AIRBRUSH:      return s * 6 + 12;
        case BRUSH_MARKER:        return s * 3 + 7;
        default:                  return s * 3 + 5;     /* calligraphy */
        }
    default:          return s;
    }
}

/* ------------------------------------------------------ live drawing -- */

static void draw_shape(struct target *t);
static void draw_text(struct target *t);

/*
 * Redraw the live preview: put back what the last one drew, draw the
 * current state, repaint both areas.
 */
static void redraw_live(void)
{
    if (!app.hist.open || !app.hist.live)
        return;
    view_damage_canvas(live_bounds, HANDLE_SIZE + 2);
    struct target t = make_target(app.color[0]);
    if (app.sel.floating) {
        app.sel.transparent = app.transparent_selection;
        app.sel.key = app.color[1];
        selection_redraw(&app.sel, &t);
        live_bounds = gfx_rect_union(app.sel.rect, app.sel.hole);
    } else if (app.shape.active) {
        history_restore_drawn(&app.hist, &app.img);
        draw_shape(&t);
    } else if (app.text.active) {
        history_restore_drawn(&app.hist, &app.img);
        draw_text(&t);
        live_bounds = app.text.box;
    } else {
        history_restore_drawn(&app.hist, &app.img);
    }
    view_damage_canvas(live_bounds, HANDLE_SIZE + 2);
    check_target(&t);
}

void tools_refresh_live(void)
{
    redraw_live();
}

/* Open a live step. False (with a message) if memory ran out. */
static bool begin_live(const char *name)
{
    if (history_begin(&app.hist, &app.img, name, true) < 0) {
        status_message(true, "Not enough memory to do that.");
        return false;
    }
    live_bounds = gfx_rect_make(0, 0, 0, 0);
    return true;
}

/* ------------------------------------------------------------ shapes -- */

/* The colours of the shape: outline and fill (swapped: right button). */
static void shape_colors(uint32_t *outline, uint32_t *fill)
{
    int a = app.shape.swapped ? 1 : 0;
    *outline = app.color[a];
    *fill = app.color[1 - a];
}

/* The bounding box of the shape's points (polygon, line, curve). */
static struct gfx_rect points_box(void)
{
    const struct shape *sh = &app.shape;
    float x0 = sh->p[0].x, y0 = sh->p[0].y, x1 = x0, y1 = y0;
    for (int i = 1; i < sh->count; i++) {
        if (sh->p[i].x < x0) x0 = sh->p[i].x;
        if (sh->p[i].x > x1) x1 = sh->p[i].x;
        if (sh->p[i].y < y0) y0 = sh->p[i].y;
        if (sh->p[i].y > y1) y1 = sh->p[i].y;
    }
    return box_between((int32_t)x0, (int32_t)y0, (int32_t)x1, (int32_t)y1);
}

static void draw_shape(struct target *t)
{
    const struct shape *sh = &app.shape;
    uint32_t outline, fill;
    shape_colors(&outline, &fill);
    int32_t w = app.size;
    struct gfx_rect b = sh->box;
    t->color = outline;
    switch (sh->kind) {
    case SHAPE_LINE:
        raster_line(t, TIP_ROUND, w, (int32_t)sh->p[0].x, (int32_t)sh->p[0].y,
                    (int32_t)sh->p[1].x, (int32_t)sh->p[1].y);
        live_bounds = gfx_rect_inset(points_box(), w);
        return;
    case SHAPE_CURVE:
        raster_curve(t, sh->p, w);
        live_bounds = gfx_rect_inset(points_box(), w + 2);
        return;
    case SHAPE_POLYGON: {
        bool closed = sh->adjustable;
        if (closed && app.fill == STYLE_SOLID) {
            t->color = fill;
            raster_polygon_fill(t, sh->p, sh->count);
        }
        t->color = outline;
        if (!closed || app.outline == STYLE_SOLID)
            raster_polygon_outline(t, sh->p, sh->count, w, closed);
        live_bounds = gfx_rect_inset(points_box(), w + 1);
        return;
    }
    default:
        break;
    }
    /* Box shapes: fill first, then the outline over its edge. */
    live_bounds = gfx_rect_inset(b, w + 1);
    bool do_fill = app.fill == STYLE_SOLID, do_line = app.outline == STYLE_SOLID;
    int32_t radius = (b.w < b.h ? b.w : b.h) / 5;
    if (radius < 2)
        radius = 2;
    if (radius > 24)
        radius = 24;
    switch (sh->kind) {
    case SHAPE_RECT:
        if (do_fill) {
            t->color = fill;
            raster_fill_rect(t, do_line ? gfx_rect_inset(b, -w) : b);
        }
        t->color = outline;
        if (do_line)
            raster_rect_outline(t, b, w);
        break;
    case SHAPE_ROUND_RECT:
        if (do_fill) {
            t->color = fill;
            raster_round_rect_fill(t, b, radius);
        }
        t->color = outline;
        if (do_line)
            raster_round_rect_outline(t, b, radius, w);
        break;
    case SHAPE_ELLIPSE:
        if (do_fill) {
            t->color = fill;
            raster_ellipse_fill(t, b);
        }
        t->color = outline;
        if (do_line)
            raster_ellipse_outline(t, b, w);
        break;
    default: {
        struct fpoint p[12];
        /* Pixel centres of the box's edge pixels. */
        int n = shape_outline(sh->kind, (float)b.x + 0.5f, (float)b.y + 0.5f,
                              (float)(b.x + b.w) - 0.5f, (float)(b.y + b.h) - 0.5f, p);
        if (do_fill) {
            t->color = fill;
            raster_polygon_fill(t, p, n);
        }
        t->color = outline;
        if (do_line)
            raster_polygon_outline(t, p, n, w, true);
        break;
    }
    }
}

static void shape_commit(void)
{
    if (!app.shape.active)
        return;
    history_commit(&app.hist);
    app.shape.active = false;
    view_damage_canvas(live_bounds, HANDLE_SIZE + 4);
}

/* Polygon: close it and make it adjustable. */
static void polygon_finish(void)
{
    struct shape *sh = &app.shape;
    /* The last point is the one following the pointer: drop it if it is
     * on top of the one before (a double-click adds no corner). */
    if (sh->count > 2 && (int32_t)sh->p[sh->count - 1].x == (int32_t)sh->p[sh->count - 2].x &&
        (int32_t)sh->p[sh->count - 1].y == (int32_t)sh->p[sh->count - 2].y)
        sh->count--;
    if (sh->count < 3) {
        shape_commit();                     /* a line: keep as drawn */
        return;
    }
    sh->adjustable = true;
    sh->phase = 2;
    sh->box = points_box();
    redraw_live();
}

/* Constrain a line end with Shift: horizontal, vertical or 45 degrees. */
static void snap_45(int32_t x0, int32_t y0, int32_t *x1, int32_t *y1)
{
    int32_t dx = *x1 - x0, dy = *y1 - y0;
    int32_t ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    if (ax > 2 * ay)
        *y1 = y0;
    else if (ay > 2 * ax)
        *x1 = x0;
    else {
        int32_t m = ax > ay ? ax : ay;
        *x1 = x0 + (dx < 0 ? -m : m);
        *y1 = y0 + (dy < 0 ? -m : m);
    }
}

/* -------------------------------------------------------------- text -- */

/* The font and the scale for the text size (big sizes are scaled up). */
static const struct gfx_font *text_font(int32_t *scale)
{
    int32_t size = app.text_size;
    int32_t s = size > 28 ? (size + 27) / 28 : 1;
    if (size == 32)
        s = 2;
    enum gfx_font_style style = app.face == FACE_BOLD ? GFX_FONT_SANS_BOLD
                              : app.face == FACE_MONO ? GFX_FONT_MONO : GFX_FONT_SANS;
    *scale = s;
    return gfx_font_get(style, size / s);
}

struct text_line {
    size_t start, end;
};
#define TEXT_LINES 256

/* Wrap the text to the box: its lines. */
static int text_layout(struct text_line *lines, const struct gfx_font *font, int32_t width)
{
    const char *text = app.text.text;
    size_t length = app.text.length, pos = 0;
    int count = 0;
    if (width < 8)
        width = 8;
    for (;;) {
        size_t next = 0;
        size_t n = gfx_text_line(font, text + pos, length - pos, width, &next);
        lines[count].start = pos;
        lines[count].end = pos + n;
        count++;
        if (pos + next >= length || count == TEXT_LINES) {
            if (length > 0 && text[length - 1] == '\n' && count < TEXT_LINES) {
                lines[count].start = lines[count].end = length;
                count++;
            }
            break;
        }
        pos += next;
    }
    return count;
}

#define TEXT_PAD 2

/* Where the caret is, in picture pixels: x, top y, height. */
static void text_caret(int32_t *x, int32_t *y, int32_t *h)
{
    int32_t scale;
    const struct gfx_font *font = text_font(&scale);
    struct text_line lines[TEXT_LINES];
    int n = text_layout(lines, font, (app.text.box.w - 2 * TEXT_PAD) / scale);
    int line = 0;
    for (int i = 0; i < n; i++)
        if (lines[i].start <= app.text.caret)
            line = i;
    size_t end = app.text.caret < lines[line].end ? app.text.caret : lines[line].end;
    int32_t w = gfx_text_width_n(font, app.text.text + lines[line].start, end - lines[line].start);
    *x = app.text.box.x + TEXT_PAD + w * scale;
    *y = app.text.box.y + TEXT_PAD + line * font->line_height * scale;
    *h = font->line_height * scale;
}

/* The text offset nearest to picture point (px, py). */
static size_t text_offset_at(int32_t px, int32_t py)
{
    int32_t scale;
    const struct gfx_font *font = text_font(&scale);
    struct text_line lines[TEXT_LINES];
    int n = text_layout(lines, font, (app.text.box.w - 2 * TEXT_PAD) / scale);
    int line = (py - app.text.box.y - TEXT_PAD) / (font->line_height * scale);
    if (line < 0)
        line = 0;
    if (line >= n)
        line = n - 1;
    int32_t target = (px - app.text.box.x - TEXT_PAD) / scale;
    size_t best = lines[line].start;
    const char *p = app.text.text + lines[line].start, *end = app.text.text + lines[line].end;
    int32_t best_d = target < 0 ? -target : target;
    while (p < end) {
        gfx_utf8_next(&p, end);
        int32_t w = gfx_text_width_n(font, app.text.text + lines[line].start,
                                     (size_t)(p - (app.text.text + lines[line].start)));
        int32_t d = w - target < 0 ? target - w : w - target;
        if (d < best_d) {
            best_d = d;
            best = (size_t)(p - app.text.text);
        }
    }
    return best;
}

/* Grow the box downwards so all lines fit (like typing past the end). */
static void text_fit_box(void)
{
    int32_t scale;
    const struct gfx_font *font = text_font(&scale);
    struct text_line lines[TEXT_LINES];
    int n = text_layout(lines, font, (app.text.box.w - 2 * TEXT_PAD) / scale);
    int32_t need = n * font->line_height * scale + 2 * TEXT_PAD;
    if (app.text.box.h < need)
        app.text.box.h = need;
}

static void draw_text(struct target *t)
{
    struct textbox *tb = &app.text;
    int a = tb->swapped ? 1 : 0;
    if (app.text_opaque) {
        t->color = app.color[1 - a];
        raster_fill_rect(t, tb->box);
    }
    if (tb->length == 0)
        return;
    struct gfx_rect area = gfx_rect_intersect(tb->box, gfx_surface_rect(&app.img));
    if (gfx_rect_empty(area) || !raster_prepare(t, area))
        return;
    int32_t scale;
    const struct gfx_font *font = text_font(&scale);
    struct text_line lines[TEXT_LINES];
    int n = text_layout(lines, font, (tb->box.w - 2 * TEXT_PAD) / scale);
    uint32_t color = app.color[a];
    /* Draw with the gfx library into the picture's own pixels. */
    struct gfx_surface canvas;
    gfx_surface_init(&canvas, app.img.pixels, app.img.width, app.img.height, app.img.stride);
    gfx_set_clip(&canvas, area);
    if (scale == 1) {
        for (int i = 0; i < n; i++)
            gfx_draw_text_n(&canvas, font, tb->box.x + TEXT_PAD,
                            tb->box.y + TEXT_PAD + i * font->line_height,
                            tb->text + lines[i].start, lines[i].end - lines[i].start, color);
        return;
    }
    /* Bigger than the biggest font: draw at 1/scale on a transparent
     * scratch picture, then stretch it smoothly onto the picture. The
     * scratch covers only the part of the box on the picture (`area`,
     * plus one scratch pixel around it, so the smooth stretch samples
     * the same neighbours as for the whole box): a box dragged far past
     * the picture at a small zoom needs no scratch bigger than the
     * picture, and the only failure left is memory (L3). */
    int32_t bw = (tb->box.w + scale - 1) / scale, bh = (tb->box.h + scale - 1) / scale;
    int32_t x0 = (area.x - tb->box.x) / scale - 1, y0 = (area.y - tb->box.y) / scale - 1;
    int32_t x1 = (area.x + area.w - tb->box.x + scale - 1) / scale + 1;
    int32_t y1 = (area.y + area.h - tb->box.y + scale - 1) / scale + 1;
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > bw ? bw : x1;
    y1 = y1 > bh ? bh : y1;
    struct gfx_surface small;
    int err = paint_surface_alloc(&small, x1 - x0, y1 - y0);
    if (err < 0) {
        t->error = err;
        return;
    }
    for (int i = 0; i < n; i++)
        gfx_draw_text_n(&small, font, TEXT_PAD / scale - x0,
                        TEXT_PAD / scale + i * font->line_height - y0,
                        tb->text + lines[i].start, lines[i].end - lines[i].start, color);
    gfx_blit_scaled(&canvas, gfx_rect_make(tb->box.x + x0 * scale, tb->box.y + y0 * scale,
                                           (x1 - x0) * scale, (y1 - y0) * scale),
                    &small, gfx_surface_rect(&small), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    gfx_surface_free(&small);
    /* Blending over the opaque picture keeps it opaque. */
}

static void text_commit(void)
{
    if (!app.text.active)
        return;
    if (app.text.length == 0 && !app.text_opaque)
        history_cancel(&app.hist, &app.img);
    else
        history_commit(&app.hist);
    app.text.active = false;
    view_damage_canvas(app.text.box, HANDLE_SIZE + 4);
}

static void text_start(struct gfx_rect box, bool swapped)
{
    if (!begin_live("Text"))
        return;
    memset(&app.text, 0, sizeof app.text);
    app.text.active = true;
    app.text.box = box;
    app.text.swapped = swapped;
    text_fit_box();
    redraw_live();
}

/* Insert bytes at the caret. */
static void text_insert(const char *bytes, size_t n)
{
    struct textbox *tb = &app.text;
    if (tb->length + n >= TEXT_MAX) {
        status_message(true, "The text box is full.");
        return;
    }
    memmove(tb->text + tb->caret + n, tb->text + tb->caret, tb->length - tb->caret);
    memcpy(tb->text + tb->caret, bytes, n);
    tb->length += n;
    tb->caret += n;
    tb->text[tb->length] = '\0';
}

static size_t text_prev(size_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && ((uint8_t)app.text.text[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static size_t text_next(size_t at)
{
    if (at >= app.text.length)
        return app.text.length;
    at++;
    while (at < app.text.length && ((uint8_t)app.text.text[at] & 0xC0) == 0x80)
        at++;
    return at;
}

static bool text_key(const struct input_event *e)
{
    struct textbox *tb = &app.text;
    size_t old_caret = tb->caret, old_length = tb->length;
    switch (e->key) {
    case KEY_LEFT:      tb->caret = text_prev(tb->caret); break;
    case KEY_RIGHT:     tb->caret = text_next(tb->caret); break;
    case KEY_HOME:      tb->caret = 0; break;
    case KEY_END:       tb->caret = tb->length; break;
    case KEY_BACKSPACE:
    case KEY_DELETE: {
        size_t from = e->key == KEY_BACKSPACE ? text_prev(tb->caret) : tb->caret;
        size_t to = e->key == KEY_BACKSPACE ? tb->caret : text_next(tb->caret);
        memmove(tb->text + from, tb->text + to, tb->length - to);
        tb->length -= to - from;
        tb->caret = from;
        tb->text[tb->length] = '\0';
        break;
    }
    case KEY_ENTER:
    case KEY_KP_ENTER:
        text_insert("\n", 1);
        break;
    default:
        if (ctrl_down(e) && (e->codepoint == 'v' || e->key == KEY_V)) {
            size_t n = 0;
            char *clip = clipboard_get_text(&n, NULL);
            if (clip != NULL) {
                text_insert(clip, n);
                free(clip);
            }
        } else if (e->codepoint >= 0x20 && e->codepoint != 0x7F && !ctrl_down(e) &&
                   !(e->modifiers & MOD_LEFT_ALT)) {
            char bytes[8];
            size_t n = 0;
            if (e->accent != 0)
                n += gfx_utf8_encode(e->accent, bytes);
            n += gfx_utf8_encode(e->codepoint, bytes + n);
            text_insert(bytes, n);
        } else {
            return false;
        }
        break;
    }
    if (tb->length != old_length) {
        text_fit_box();
        redraw_live();
    } else if (tb->caret != old_caret) {
        view_damage_canvas(tb->box, HANDLE_SIZE + 4);
    }
    return true;
}

/* --------------------------------------------------------- selection -- */

static void selection_damage(void)
{
    if (app.sel.active)
        view_damage_canvas(app.sel.rect, HANDLE_SIZE + 4);
}

/* Drop the selection: a floating one is put down (committed). */
static void selection_commit(void)
{
    if (!app.sel.active)
        return;
    selection_damage();
    if (app.sel.floating)
        history_commit(&app.hist);
    selection_free(&app.sel);
}

/* Lift the marquee's pixels for moving (inside a new live step). */
static bool selection_start_float(bool copy, const char *name)
{
    if (app.sel.floating)
        return true;
    if (!begin_live(name))
        return false;
    int err = selection_lift(&app.sel, &app.img, !copy, app.color[1]);
    if (err < 0) {
        history_cancel(&app.hist, &app.img);
        status_message(true, "Not enough memory to move the selection.");
        return false;
    }
    return true;
}

/* Ctrl+drag of a floating selection: put a copy down where it is now
 * (that becomes an undo step of its own) and keep moving the pixels. */
static bool selection_stamp_copy(void)
{
    history_commit(&app.hist);
    if (!begin_live("Copy selection")) {
        selection_free(&app.sel);
        return false;
    }
    free(app.sel.hole_mask);
    app.sel.hole_mask = NULL;
    app.sel.hole = gfx_rect_make(0, 0, 0, 0);
    return true;
}

bool tools_has_selection(void)
{
    return app.sel.active;
}

struct gfx_rect tools_selection_rect(void)
{
    return app.sel.active ? app.sel.rect : gfx_rect_make(0, 0, 0, 0);
}

int tools_selection_picture(struct gfx_surface *out)
{
    return selection_extract(&app.sel, &app.img, app.color[1], out);
}

void tools_select_all(void)
{
    tools_commit();
    if (app.tool != TOOL_SELECT_RECT && app.tool != TOOL_SELECT_FREE)
        tool_select(TOOL_SELECT_RECT);
    selection_set_rect(&app.sel, &app.img, gfx_surface_rect(&app.img));
    selection_damage();
}

void tools_invert_selection(void)
{
    if (app.sel.floating)
        selection_commit();
    if (app.tool != TOOL_SELECT_RECT && app.tool != TOOL_SELECT_FREE)
        tool_select(TOOL_SELECT_RECT);
    view_damage(app.view.workspace);
    if (selection_invert(&app.sel, &app.img) < 0)
        status_message(true, "Not enough memory to invert the selection.");
}

void tools_delete_selection(void)
{
    if (!app.sel.active)
        return;
    selection_damage();
    if (app.sel.floating) {
        /* The lifted pixels go; the hole they left stays. */
        gfx_surface_free(&app.sel.pixels);
        app.sel.floating = false;
        history_restore_drawn(&app.hist, &app.img);
        struct target t = make_target(app.sel.hole_color);
        if (!gfx_rect_empty(app.sel.hole)) {
            free(app.sel.mask);
            app.sel.mask = app.sel.hole_mask;
            app.sel.hole_mask = NULL;
            app.sel.rect = app.sel.hole;
            selection_fill(&app.sel, &t);
        }
        history_commit(&app.hist);
        check_target(&t);
    } else {
        if (history_begin(&app.hist, &app.img, "Delete", false) < 0) {
            status_message(true, "Not enough memory to do that.");
            return;
        }
        struct target t = make_target(app.color[1]);
        selection_fill(&app.sel, &t);
        history_commit(&app.hist);
        check_target(&t);
    }
    selection_free(&app.sel);
}

void tools_paste(struct gfx_surface *pixels)
{
    tools_commit();
    tool_select(TOOL_SELECT_RECT);
    if (!begin_live("Paste")) {
        gfx_surface_free(pixels);
        return;
    }
    selection_free(&app.sel);
    /* At the top-left of what is visible. */
    int32_t x = view_to_canvas_x(app.view.workspace.x), y = view_to_canvas_y(app.view.workspace.y);
    app.sel.active = true;
    app.sel.floating = true;
    app.sel.pixels = *pixels;
    memset(pixels, 0, sizeof *pixels);
    app.sel.rect = gfx_rect_make(x > 0 ? x : 0, y > 0 ? y : 0, app.sel.pixels.width,
                                 app.sel.pixels.height);
    app.sel.hole = gfx_rect_make(0, 0, 0, 0);
    redraw_live();
}

/* The mask as a picture (white = selected), to transform it the same way
 * as the pixels. */
static int mask_to_picture(const struct selection *s, struct gfx_surface *out)
{
    int err = image_new(out, s->pixels.width, s->pixels.height, 0);
    if (err < 0)
        return err;
    for (int32_t y = 0; y < out->height; y++)
        for (int32_t x = 0; x < out->width; x++)
            if (s->mask[(size_t)y * out->width + x])
                out->pixels[(size_t)y * out->stride + x] = 0xFFFFFFFFu;
    return 0;
}

int tools_transform_selection(int (*fn)(const struct gfx_surface *, void *, struct gfx_surface *),
                              void *context, void *mask_context, bool keep_undo)
{
    if (!app.sel.active)
        return -EINVAL;
    bool lifted_here = !app.sel.floating;
    if (!app.sel.floating && !selection_start_float(false, "Selection"))
        return -ENOMEM;
    struct gfx_surface next, mask_pic, mask_next;
    int err = fn(&app.sel.pixels, context, &next);
    if (err == 0 && keep_undo) {
        /* What the step can still grow by: the hole and the pixels'
         * new place (drawn by redraw_live below), where not saved yet. */
        struct gfx_rect to = gfx_rect_make(app.sel.rect.x, app.sel.rect.y, next.width,
                                           next.height);
        size_t more = history_rect_bytes(&app.hist, &app.img, app.sel.hole) +
                      history_rect_bytes(&app.hist, &app.img, to);
        if (!history_keeps_undo(&app.hist, app.hist.current.bytes + more)) {
            gfx_surface_free(&next);
            err = PAINT_UNDO_FULL;
        }
    }
    if (err < 0) {
        if (lifted_here) {
            /* Nothing of it was drawn yet: back to the marquee it was. */
            history_cancel(&app.hist, &app.img);
            selection_unlift(&app.sel);
        }
        return err;
    }
    uint8_t *mask = NULL;
    if (app.sel.mask != NULL) {
        err = mask_to_picture(&app.sel, &mask_pic);
        if (err == 0) {
            err = fn(&mask_pic, mask_context != NULL ? mask_context : context, &mask_next);
            gfx_surface_free(&mask_pic);
        }
        if (err == 0) {
            mask = paint_malloc((size_t)mask_next.width * mask_next.height);
            if (mask == NULL)
                err = -ENOMEM;
            else
                for (int32_t y = 0; y < mask_next.height; y++)
                    for (int32_t x = 0; x < mask_next.width; x++)
                        mask[(size_t)y * mask_next.width + x] =
                            (mask_next.pixels[(size_t)y * mask_next.stride + x] & 0xFF) > 127;
            gfx_surface_free(&mask_next);
        }
        if (err < 0) {
            gfx_surface_free(&next);
            return err;
        }
    }
    selection_damage();
    selection_replace_pixels(&app.sel, &next, mask);
    redraw_live();
    return 0;
}

/* ------------------------------------------------- commit and cancel -- */

void tools_commit(void)
{
    shape_commit();
    text_commit();
    if (app.sel.floating)
        selection_commit();
    if (app.hist.open)
        history_commit(&app.hist);
    app.drag = DRAG_NONE;
}

bool tools_cancel(void)
{
    bool did = false;
    if (app.hist.open && app.hist.live) {
        history_cancel(&app.hist, &app.img);
        view_damage_canvas(live_bounds, HANDLE_SIZE + 4);
        did = true;
    }
    if (app.shape.active || app.text.active || app.sel.active) {
        selection_damage();
        view_damage_canvas(app.text.box, HANDLE_SIZE + 4);
        did = true;
    }
    app.shape.active = false;
    app.text.active = false;
    selection_free(&app.sel);
    if (app.drag != DRAG_NONE && app.drag != DRAG_THUMB && app.drag != DRAG_PAN) {
        if (app.hist.open)
            history_commit(&app.hist);      /* a stroke so far stays */
        app.drag = DRAG_NONE;
        did = true;
    }
    app.lasso_count = 0;
    return did;
}

void tools_reset(void)
{
    tools_cancel();
    live_bounds = gfx_rect_make(0, 0, 0, 0);
}

void tool_select(enum tool t)
{
    if (t == app.tool)
        return;
    tools_commit();
    if (app.sel.active)
        selection_commit();
    if (t == TOOL_PICKER || t == TOOL_MAGNIFIER) {
        if (app.tool != TOOL_PICKER && app.tool != TOOL_MAGNIFIER)
            app.previous_tool = app.tool;
    }
    app.tool = t;
}

/* ------------------------------------------------------------- pointer -- */

/* The picture pixel under the pointer, and with fractions. */
static void canvas_point(const struct input_event *e, int32_t *x, int32_t *y)
{
    *x = view_to_canvas_x(e->x);
    *y = view_to_canvas_y(e->y);
}

/* The window rectangle of the active shape's handles. */
static struct gfx_rect shape_window_box(void)
{
    return view_rect_from_canvas(app.shape.box);
}

static void lasso_add(float x, float y)
{
    if (app.lasso_count > 0) {
        struct fpoint *last = &app.lasso[app.lasso_count - 1];
        float dx = x - last->x, dy = y - last->y;
        if (dx * dx + dy * dy < 1.0f)
            return;
    }
    if (app.lasso_count == app.lasso_capacity) {
        if (app.lasso_capacity >= LASSO_MAX)
            return;                         /* long enough: the rest is ignored */
        int capacity = app.lasso_capacity ? app.lasso_capacity * 2 : 256;
        struct fpoint *p = paint_malloc((size_t)capacity * sizeof *p);
        if (p == NULL)
            return;
        if (app.lasso_count > 0)
            memcpy(p, app.lasso, (size_t)app.lasso_count * sizeof *p);
        free(app.lasso);
        app.lasso = p;
        app.lasso_capacity = capacity;
    }
    app.lasso[app.lasso_count++] = (struct fpoint){ x, y };
}

/* One step of a stroke: from the last point to (x, y). */
static void stroke_to(int32_t x, int32_t y)
{
    struct target t = make_target(app.color[app.drag_button]);
    int32_t size = tool_size();
    enum tip tip = TIP_ROUND;
    if (app.tool == TOOL_PENCIL || app.tool == TOOL_ERASER)
        tip = TIP_SQUARE;
    if (app.tool == TOOL_ERASER)
        t.color = app.color[1];
    if (app.tool == TOOL_BRUSH) {
        switch (app.brush) {
        case BRUSH_CALLIGRAPHY_1: tip = TIP_SLASH; break;
        case BRUSH_CALLIGRAPHY_2: tip = TIP_BACKSLASH; break;
        case BRUSH_MARKER:
            t.ink = INK_MARKER;
            t.alpha = 110;
            break;
        case BRUSH_AIRBRUSH:
            raster_spray(&t, size, x, y, size / 2 + 4, &app.spray_seed);
            view_damage_canvas(gfx_rect_make(x - size, y - size, 2 * size + 1, 2 * size + 1), 2);
            app.last_cx = x;
            app.last_cy = y;
            check_target(&t);
            return;
        default:
            break;
        }
    }
    raster_line(&t, tip, size, app.last_cx, app.last_cy, x, y);
    struct gfx_rect r = box_between(app.last_cx, app.last_cy, x, y);
    view_damage_canvas(gfx_rect_inset(r, size + 1), 2);
    app.last_cx = x;
    app.last_cy = y;
    check_target(&t);
}

static const char *stroke_name(void)
{
    static const char *const brushes[BRUSH_COUNT] = { "Brush", "Calligraphy", "Calligraphy",
                                                      "Airbrush", "Marker" };
    switch (app.tool) {
    case TOOL_PENCIL: return "Pencil";
    case TOOL_ERASER: return "Eraser";
    default:          return brushes[app.brush];
    }
}

static void press_shape(const struct input_event *e, int32_t cx, int32_t cy, int button)
{
    struct shape *sh = &app.shape;
    struct fpoint pt = { (float)cx + 0.5f, (float)cy + 0.5f };
    if (sh->active && sh->kind == SHAPE_CURVE && sh->phase >= 1) {
        if (sh->phase == 1)
            sh->p[1] = sh->p[2] = pt;
        else
            sh->p[2] = pt;
        app.drag = DRAG_SHAPE_POINT;
        redraw_live();
        return;
    }
    if (sh->active && sh->kind == SHAPE_POLYGON && sh->phase == 1) {
        uint64_t now = app_clock();
        int32_t fx = view_from_canvas_x((int64_t)sh->p[0].x), fy = view_from_canvas_y((int64_t)sh->p[0].y);
        bool near_first = (e->x - fx) * (e->x - fx) + (e->y - fy) * (e->y - fy) <= 64;
        bool double_click = now - app.last_click_ms < DOUBLE_CLICK_MS &&
                            e->x - app.last_click_x < 5 && app.last_click_x - e->x < 5 &&
                            e->y - app.last_click_y < 5 && app.last_click_y - e->y < 5;
        if (near_first || double_click) {
            if (near_first && sh->count > 1)
                sh->count--;            /* the closing point is the first */
            polygon_finish();
            return;
        }
        sh->p[sh->count - 1] = pt;          /* the follower becomes this corner */
        app.drag = DRAG_SHAPE_POINT;
        redraw_live();
        return;
    }
    if (sh->active && sh->adjustable) {
        struct gfx_rect wb = shape_window_box();
        enum handle h = H_NONE;
        if (sh->kind == SHAPE_LINE) {
            for (int i = 0; i < 2; i++) {
                int32_t hx = view_from_canvas_x((int64_t)sh->p[i].x);
                int32_t hy = view_from_canvas_y((int64_t)sh->p[i].y);
                if (e->x >= hx - 6 && e->x <= hx + 6 + app.view.zoom / 8 && e->y >= hy - 6 &&
                    e->y <= hy + 6 + app.view.zoom / 8)
                    h = (enum handle)i;     /* 0 or 1: which end */
            }
        } else {
            h = handle_at(wb, e->x, e->y);
        }
        app.drag_rect = sh->box;
        app.drag_x = cx;
        app.drag_y = cy;
        if (h != H_NONE) {
            app.drag = DRAG_SHAPE_RESIZE;
            app.drag_handle = h;
            return;
        }
        if (gfx_rect_contains(gfx_rect_inset(wb, 3), e->x, e->y)) {
            app.drag = DRAG_SHAPE_MOVE;
            /* Remember where the points were. */
            app.drag_fx = sh->p[0].x;
            app.drag_fy = sh->p[0].y;
            return;
        }
        shape_commit();
    } else if (sh->active) {
        shape_commit();
    }
    /* A new shape. */
    if (!begin_live(shape_names[app.shape_kind]))
        return;
    memset(sh, 0, sizeof *sh);
    sh->active = true;
    sh->kind = app.shape_kind;
    sh->swapped = button == 1;
    sh->p[0] = sh->p[1] = pt;
    sh->count = 2;
    sh->box = gfx_rect_make(cx, cy, 1, 1);
    app.drag_x = cx;
    app.drag_y = cy;
    app.drag = DRAG_SHAPE_NEW;
    redraw_live();
}

static void press_select(const struct input_event *e, int32_t cx, int32_t cy)
{
    struct selection *s = &app.sel;
    if (s->active) {
        struct gfx_rect wr = view_rect_from_canvas(s->rect);
        enum handle h = handle_at(wr, e->x, e->y);
        bool inside = selection_contains(s, cx, cy) ||
                      (s->floating && gfx_rect_contains(s->rect, cx, cy));
        if (h != H_NONE || inside) {
            if (s->floating && ctrl_down(e)) {
                if (!selection_stamp_copy())
                    return;
            } else if (!selection_start_float(ctrl_down(e), ctrl_down(e) ? "Copy selection"
                                                                         : "Move selection")) {
                return;
            }
            app.drag_rect = s->rect;
            app.drag_x = cx;
            app.drag_y = cy;
            app.drag_handle = h;
            app.drag = h != H_NONE ? DRAG_RESIZE_SELECTION : DRAG_MOVE_SELECTION;
            redraw_live();
            return;
        }
        selection_commit();
    }
    app.drag_x = cx;
    app.drag_y = cy;
    if (app.tool == TOOL_SELECT_FREE) {
        app.lasso_count = 0;
        lasso_add(view_to_canvas_fx(e->x), view_to_canvas_fy(e->y));
        app.drag = DRAG_LASSO;
    } else {
        app.drag = DRAG_MARQUEE;
        app.drag_rect = gfx_rect_make(cx, cy, 1, 1);
    }
}

static void press_text(const struct input_event *e, int32_t cx, int32_t cy, int button)
{
    if (app.text.active) {
        struct gfx_rect wb = view_rect_from_canvas(app.text.box);
        if (gfx_rect_contains(gfx_rect_inset(wb, 4), e->x, e->y)) {
            if (!gfx_rect_contains(gfx_rect_inset(wb, -4), e->x, e->y)) {
                /* On the frame: move the box. */
                app.drag = DRAG_TEXT_MOVE;
                app.drag_rect = app.text.box;
                app.drag_x = cx;
                app.drag_y = cy;
            } else {
                app.text.caret = text_offset_at(cx, cy);
                view_damage_canvas(app.text.box, HANDLE_SIZE + 4);
            }
            return;
        }
        text_commit();
        return;                             /* (mspaint: a click outside only commits) */
    }
    app.drag = DRAG_TEXT_NEW;
    app.drag_button = button;
    app.drag_x = cx;
    app.drag_y = cy;
    app.drag_rect = gfx_rect_make(cx, cy, 1, 1);
}

static void on_press(const struct input_event *e, int button)
{
    int32_t cx, cy;
    canvas_point(e, &cx, &cy);
    app.drag_button = button;
    /* The canvas size handles. */
    for (int i = 0; i < 3; i++)
        if (gfx_rect_contains(gfx_rect_inset(view_canvas_handle(i), 3), e->x, e->y) &&
            button == 0) {
            tools_commit();
            if (app.sel.active)
                selection_commit();
            app.drag = DRAG_CANVAS;
            app.canvas_handle = i;
            app.canvas_w = app.img.width;
            app.canvas_h = app.img.height;
            return;
        }
    switch (app.tool) {
    case TOOL_SELECT_RECT:
    case TOOL_SELECT_FREE:
        press_select(e, cx, cy);
        break;
    case TOOL_PENCIL:
    case TOOL_ERASER:
    case TOOL_BRUSH:
        if (history_begin(&app.hist, &app.img, stroke_name(), false) < 0) {
            status_message(true, "Not enough memory to draw.");
            return;
        }
        app.drag = DRAG_STROKE;
        app.last_cx = cx;
        app.last_cy = cy;
        app.spray_seed = (uint32_t)app_clock() * 2654435761u + 1;
        app.next_spray = app_clock() + SPRAY_EVERY_MS;
        stroke_to(cx, cy);
        break;
    case TOOL_FILL: {
        if (!gfx_rect_contains(gfx_surface_rect(&app.img), cx, cy))
            return;
        if (history_begin(&app.hist, &app.img, "Fill", false) < 0) {
            status_message(true, "Not enough memory to fill.");
            return;
        }
        struct target t = make_target(app.color[button]);
        int64_t n = raster_flood_fill(&t, cx, cy);
        history_commit(&app.hist);
        if (n < 0)
            status_message(true, "Not enough memory to fill this area.");
        else
            check_target(&t);
        view_damage(app.view.workspace);
        break;
    }
    case TOOL_PICKER:
        if (gfx_rect_contains(gfx_surface_rect(&app.img), cx, cy)) {
            app.color[button] = gfx_get_pixel(&app.img, cx, cy) | 0xFF000000u;
            tool_select(app.previous_tool);
            tools_refresh_live();
        }
        break;
    case TOOL_MAGNIFIER:
        view_zoom_step(button == 0 && !shift_down(e) ? 1 : -1, e->x, e->y);
        break;
    case TOOL_TEXT:
        press_text(e, cx, cy, button);
        break;
    case TOOL_SHAPE:
        press_shape(e, cx, cy, button);
        break;
    default:
        break;
    }
}

static void on_move(const struct input_event *e)
{
    int32_t cx, cy;
    canvas_point(e, &cx, &cy);
    struct shape *sh = &app.shape;
    switch (app.drag) {
    case DRAG_STROKE:
        if (cx != app.last_cx || cy != app.last_cy)
            stroke_to(cx, cy);
        break;
    case DRAG_MARQUEE: {
        view_damage_canvas(app.drag_rect, 4);
        int32_t x1 = cx, y1 = cy;
        if (shift_down(e)) {
            int32_t d = (x1 - app.drag_x) * (x1 < app.drag_x ? -1 : 1) >
                                (y1 - app.drag_y) * (y1 < app.drag_y ? -1 : 1)
                            ? x1 - app.drag_x : y1 - app.drag_y;
            d = d < 0 ? -d : d;
            x1 = app.drag_x + (x1 < app.drag_x ? -d : d);
            y1 = app.drag_y + (y1 < app.drag_y ? -d : d);
        }
        app.drag_rect = box_between(app.drag_x, app.drag_y, x1, y1);
        view_damage_canvas(app.drag_rect, 4);
        break;
    }
    case DRAG_LASSO: {
        int prev = app.lasso_count;
        lasso_add(view_to_canvas_fx(e->x), view_to_canvas_fy(e->y));
        if (app.lasso_count > prev && prev > 0) {
            struct fpoint a = app.lasso[prev - 1], b = app.lasso[app.lasso_count - 1];
            view_damage_canvas(box_between((int32_t)a.x, (int32_t)a.y, (int32_t)b.x,
                                           (int32_t)b.y), 3);
        }
        break;
    }
    case DRAG_MOVE_SELECTION:
        selection_damage();
        app.sel.rect.x = app.drag_rect.x + (cx - app.drag_x);
        app.sel.rect.y = app.drag_rect.y + (cy - app.drag_y);
        redraw_live();
        break;
    case DRAG_RESIZE_SELECTION:
        selection_damage();
        app.sel.rect = box_dragged(app.drag_rect, app.drag_handle, cx - app.drag_x,
                                   cy - app.drag_y);
        redraw_live();
        break;
    case DRAG_SHAPE_NEW: {
        int32_t x1 = cx, y1 = cy;
        if (sh->kind == SHAPE_LINE || sh->kind == SHAPE_CURVE || sh->kind == SHAPE_POLYGON) {
            if (shift_down(e))
                snap_45(app.drag_x, app.drag_y, &x1, &y1);
            sh->p[1] = (struct fpoint){ (float)x1 + 0.5f, (float)y1 + 0.5f };
            if (sh->kind == SHAPE_CURVE)
                sh->p[2] = sh->p[3] = sh->p[1];
        } else {
            if (shift_down(e)) {
                int32_t dx = x1 - app.drag_x, dy = y1 - app.drag_y;
                int32_t m = (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx)
                                                                       : (dy < 0 ? -dy : dy);
                x1 = app.drag_x + (dx < 0 ? -m : m);
                y1 = app.drag_y + (dy < 0 ? -m : m);
            }
            sh->box = box_between(app.drag_x, app.drag_y, x1, y1);
        }
        redraw_live();
        break;
    }
    case DRAG_SHAPE_POINT:
        if (sh->kind == SHAPE_CURVE) {
            struct fpoint pt = { (float)cx + 0.5f, (float)cy + 0.5f };
            if (sh->phase == 1)
                sh->p[1] = sh->p[2] = pt;
            else
                sh->p[2] = pt;
        } else if (sh->kind == SHAPE_POLYGON && sh->count > 0) {
            int32_t x1 = cx, y1 = cy;
            if (shift_down(e) && sh->count > 1)
                snap_45((int32_t)sh->p[sh->count - 2].x, (int32_t)sh->p[sh->count - 2].y, &x1,
                        &y1);
            sh->p[sh->count - 1] = (struct fpoint){ (float)x1 + 0.5f, (float)y1 + 0.5f };
        }
        redraw_live();
        break;
    case DRAG_SHAPE_MOVE: {
        int32_t dx = cx - app.drag_x, dy = cy - app.drag_y;
        float mx = app.drag_fx + (float)dx - sh->p[0].x, my = app.drag_fy + (float)dy - sh->p[0].y;
        for (int i = 0; i < sh->count; i++) {
            sh->p[i].x += mx;
            sh->p[i].y += my;
        }
        sh->box = gfx_rect_make(app.drag_rect.x + dx, app.drag_rect.y + dy, app.drag_rect.w,
                                app.drag_rect.h);
        redraw_live();
        break;
    }
    case DRAG_SHAPE_RESIZE:
        if (sh->kind == SHAPE_LINE) {
            int32_t x1 = cx, y1 = cy;
            int other = app.drag_handle == 0 ? 1 : 0;
            if (shift_down(e))
                snap_45((int32_t)sh->p[other].x, (int32_t)sh->p[other].y, &x1, &y1);
            sh->p[app.drag_handle] = (struct fpoint){ (float)x1 + 0.5f, (float)y1 + 0.5f };
            sh->box = points_box();
        } else {
            struct gfx_rect old = sh->box;
            struct gfx_rect nb = box_dragged(app.drag_rect, app.drag_handle, cx - app.drag_x,
                                             cy - app.drag_y);
            if (sh->kind == SHAPE_POLYGON) {
                /* Scale the corners with the box. */
                for (int i = 0; i < sh->count; i++) {
                    sh->p[i].x = (float)nb.x + (sh->p[i].x - (float)old.x) * (float)nb.w /
                                                   (float)old.w;
                    sh->p[i].y = (float)nb.y + (sh->p[i].y - (float)old.y) * (float)nb.h /
                                                   (float)old.h;
                }
            }
            sh->box = nb;
        }
        redraw_live();
        break;
    case DRAG_TEXT_NEW:
        view_damage_canvas(app.drag_rect, 4);
        app.drag_rect = box_between(app.drag_x, app.drag_y, cx, cy);
        view_damage_canvas(app.drag_rect, 4);
        break;
    case DRAG_TEXT_MOVE:
        app.text.box.x = app.drag_rect.x + (cx - app.drag_x);
        app.text.box.y = app.drag_rect.y + (cy - app.drag_y);
        redraw_live();
        break;
    case DRAG_CANVAS: {
        view_damage(app.view.workspace);
        int32_t w = app.img.width, h = app.img.height;
        int32_t nx = view_to_canvas_x(e->x + app.view.zoom / 16);
        int32_t ny = view_to_canvas_y(e->y + app.view.zoom / 16);
        if (app.canvas_handle != 1)
            w = nx;
        if (app.canvas_handle != 0)
            h = ny;
        app.canvas_w = w < 1 ? 1 : w > PAINT_MAX_SIDE ? PAINT_MAX_SIDE : w;
        app.canvas_h = h < 1 ? 1 : h > PAINT_MAX_SIDE ? PAINT_MAX_SIDE : h;
        break;
    }
    default:
        break;
    }
}

static void on_release(const struct input_event *e)
{
    int32_t cx, cy;
    canvas_point(e, &cx, &cy);
    struct shape *sh = &app.shape;
    enum drag drag = app.drag;
    app.drag = DRAG_NONE;
    switch (drag) {
    case DRAG_STROKE:
        history_commit(&app.hist);
        break;
    case DRAG_MARQUEE:
        view_damage_canvas(app.drag_rect, 4);
        if (app.drag_rect.w > 1 || app.drag_rect.h > 1)
            selection_set_rect(&app.sel, &app.img, app.drag_rect);
        selection_damage();
        break;
    case DRAG_LASSO:
        view_damage(app.view.workspace);
        if (app.lasso_count >= 3)
            selection_set_lasso(&app.sel, &app.img, app.lasso, app.lasso_count);
        app.lasso_count = 0;
        break;
    case DRAG_SHAPE_NEW:
        if (sh->kind == SHAPE_CURVE) {
            if ((int32_t)sh->p[0].x == (int32_t)sh->p[1].x &&
                (int32_t)sh->p[0].y == (int32_t)sh->p[1].y) {
                tools_cancel();
                break;
            }
            /* p[3] is the end; the two bends start at the ends. */
            sh->p[3] = sh->p[1];
            sh->p[1] = sh->p[0];
            sh->p[2] = sh->p[3];
            sh->count = 4;
            sh->phase = 1;
            redraw_live();
        } else if (sh->kind == SHAPE_POLYGON) {
            sh->phase = 1;
            if (sh->count < SHAPE_MAX_POINTS)
                sh->p[sh->count++] = sh->p[1];  /* the next corner follows the pointer */
            redraw_live();
        } else if (sh->kind == SHAPE_LINE) {
            if ((int32_t)sh->p[0].x == (int32_t)sh->p[1].x &&
                (int32_t)sh->p[0].y == (int32_t)sh->p[1].y) {
                tools_cancel();
                break;
            }
            sh->box = points_box();
            sh->adjustable = true;
            redraw_live();
        } else {
            if (sh->box.w <= 1 && sh->box.h <= 1) {
                tools_cancel();             /* a click draws nothing */
                break;
            }
            sh->adjustable = true;
            redraw_live();
        }
        break;
    case DRAG_SHAPE_POINT:
        if (sh->kind == SHAPE_CURVE) {
            sh->phase++;
            if (sh->phase > 2)
                shape_commit();
        } else if (sh->kind == SHAPE_POLYGON) {
            if (sh->count < SHAPE_MAX_POINTS) {
                sh->p[sh->count] = sh->p[sh->count - 1];   /* the next follower */
                sh->count++;
            }
            redraw_live();
        }
        break;
    case DRAG_SHAPE_MOVE:
    case DRAG_SHAPE_RESIZE:
        redraw_live();
        break;
    case DRAG_TEXT_NEW: {
        view_damage_canvas(app.drag_rect, 4);
        struct gfx_rect box = app.drag_rect;
        if (box.w < 8 || box.h < 8) {
            /* A click: a box of a reasonable size from there. */
            int32_t scale;
            const struct gfx_font *font = text_font(&scale);
            box = gfx_rect_make(app.drag_x, app.drag_y, 18 * font->line_height * scale / 2,
                                font->line_height * scale + 2 * TEXT_PAD);
        }
        text_start(box, app.drag_button == 1);
        break;
    }
    case DRAG_CANVAS:
        view_damage(app.view.workspace);
        if (app.canvas_w != app.img.width || app.canvas_h != app.img.height) {
            struct gfx_surface next;
            int err = image_canvas_size(&app.img, app.canvas_w, app.canvas_h, app.color[1],
                                        &next);
            if (err < 0) {
                status_message(true, "Can't resize the canvas: %s", paint_error_text(err));
            } else {
                history_replace_picture(&app.hist, &app.img, &next, "Canvas size");
                tools_reset();
                view_layout();
                view_damage_all();
            }
        }
        break;
    default:
        break;
    }
}

void tools_pointer(enum pointer_what what, int32_t x, int32_t y, int button,
                   uint32_t modifiers)
{
    struct input_event e = { .type = INPUT_EVENT_POINTER, .x = x, .y = y,
                             .modifiers = (uint16_t)modifiers };
    switch (what) {
    case POINTER_DOWN:
        if (app.drag != DRAG_NONE) {
            /* A release that never came (the window lost the pointer):
             * the old drag ends where it is first. */
            on_move(&e);
            on_release(&e);
        }
        if (!gfx_rect_contains(app.view.workspace, x, y))
            return;
        on_press(&e, button == 1 ? 1 : 0);
        app.last_click_ms = app_clock();
        app.last_click_x = x;
        app.last_click_y = y;
        return;
    case POINTER_DRAG:
        if (app.drag != DRAG_NONE)
            on_move(&e);
        return;
    case POINTER_UP:
        if (app.drag != DRAG_NONE) {
            on_move(&e);
            on_release(&e);
        }
        return;
    case POINTER_MOVE:
        if (app.drag == DRAG_NONE && app.shape.active && app.shape.kind == SHAPE_POLYGON &&
            app.shape.phase == 1 && app.shape.count > 0) {
            /* The next corner follows the pointer. */
            app.drag = DRAG_SHAPE_POINT;
            on_move(&e);
            app.drag = DRAG_NONE;
        }
        return;
    }
}

uint64_t tools_next_tick(void)
{
    if (app.drag == DRAG_STROKE && app.tool == TOOL_BRUSH && app.brush == BRUSH_AIRBRUSH)
        return app.next_spray;
    return 0;
}

void tools_tick(void)
{
    uint64_t now = app_clock();
    if (tools_next_tick() != 0 && now >= app.next_spray) {
        /* The airbrush keeps spraying while it is held still. */
        stroke_to(app.last_cx, app.last_cy);
        app.next_spray = now + SPRAY_EVERY_MS;
    }
}

/* ------------------------------------------------------------ keyboard -- */

bool tools_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return false;
    if (app.text.active) {
        if (e->key == KEY_ESCAPE) {
            tools_cancel();
            return true;
        }
        if (ctrl_down(e) && e->key != KEY_V && e->codepoint != 'v')
            return false;                   /* Ctrl+S etc. still work */
        return text_key(e);
    }
    if (e->key == KEY_ESCAPE)
        return tools_cancel();
    if ((e->key == KEY_ENTER || e->key == KEY_KP_ENTER)) {
        if (app.shape.active && app.shape.kind == SHAPE_POLYGON && app.shape.phase == 1) {
            polygon_finish();
            return true;
        }
        if (app.shape.active || app.sel.floating) {
            tools_commit();
            return true;
        }
        return false;
    }
    /* Arrows nudge the selection (or the adjustable shape) a pixel. */
    int32_t dx = e->key == KEY_LEFT ? -1 : e->key == KEY_RIGHT ? 1 : 0;
    int32_t dy = e->key == KEY_UP ? -1 : e->key == KEY_DOWN ? 1 : 0;
    if ((dx || dy) && !ctrl_down(e)) {
        if (shift_down(e)) {
            dx *= 10;
            dy *= 10;
        }
        if (app.sel.active) {
            if (!selection_start_float(false, "Move selection"))
                return true;
            selection_damage();
            app.sel.rect.x += dx;
            app.sel.rect.y += dy;
            redraw_live();
            return true;
        }
        if (app.shape.active && app.shape.adjustable) {
            for (int i = 0; i < app.shape.count; i++) {
                app.shape.p[i].x += (float)dx;
                app.shape.p[i].y += (float)dy;
            }
            app.shape.box.x += dx;
            app.shape.box.y += dy;
            redraw_live();
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------ overlays -- */

/* A dashed rectangle outline: black and white dashes, visible on any
 * picture. */
static void dashed_rect(struct gfx_surface *s, struct gfx_rect r)
{
    int32_t x1 = r.x + r.w - 1, y1 = r.y + r.h - 1;
    for (int32_t x = r.x; x <= x1; x++) {
        uint32_t c = ((x - r.x) / 4) % 2 ? gfx_rgb(255, 255, 255) : gfx_rgb(0, 0, 0);
        gfx_put_pixel(s, x, r.y, c);
        gfx_put_pixel(s, x, y1, c);
    }
    for (int32_t y = r.y; y <= y1; y++) {
        uint32_t c = ((y - r.y) / 4) % 2 ? gfx_rgb(255, 255, 255) : gfx_rgb(0, 0, 0);
        gfx_put_pixel(s, r.x, y, c);
        gfx_put_pixel(s, x1, y, c);
    }
}

static void handles_paint(struct gfx_surface *s, struct gfx_rect wr)
{
    for (int h = H_NW; h <= H_W; h++) {
        struct gfx_rect r = handle_rect(wr, (enum handle)h);
        view_handle_paint(s, r);
    }
}

void tools_paint_overlay(struct gfx_surface *s, struct gfx_rect clip)
{
    (void)clip;
    /* The selection: a dashed frame (around the free-form one's box)
     * and handles. */
    if (app.sel.active) {
        struct gfx_rect wr = gfx_rect_inset(view_rect_from_canvas(app.sel.rect), 1);
        dashed_rect(s, wr);
        handles_paint(s, gfx_rect_inset(wr, -1));
    }
    if (app.drag == DRAG_MARQUEE || app.drag == DRAG_TEXT_NEW)
        dashed_rect(s, gfx_rect_inset(view_rect_from_canvas(app.drag_rect), 1));
    if (app.drag == DRAG_LASSO) {
        for (int i = 1; i < app.lasso_count; i++) {
            int32_t x0 = view_from_canvas_x((int64_t)app.lasso[i - 1].x);
            int32_t y0 = view_from_canvas_y((int64_t)app.lasso[i - 1].y);
            int32_t x1 = view_from_canvas_x((int64_t)app.lasso[i].x);
            int32_t y1 = view_from_canvas_y((int64_t)app.lasso[i].y);
            gfx_draw_line(s, x0, y0, x1, y1, i / 4 % 2 ? gfx_rgb(255, 255, 255) : gfx_rgb(0, 0, 0));
        }
    }
    if (app.shape.active && app.shape.adjustable) {
        if (app.shape.kind == SHAPE_LINE) {
            for (int i = 0; i < 2; i++) {
                int32_t x = view_from_canvas_x((int64_t)app.shape.p[i].x);
                int32_t y = view_from_canvas_y((int64_t)app.shape.p[i].y);
                struct gfx_rect r = gfx_rect_make(x - HANDLE_SIZE / 2 + app.view.zoom / 16,
                                                  y - HANDLE_SIZE / 2 + app.view.zoom / 16,
                                                  HANDLE_SIZE, HANDLE_SIZE);
                view_handle_paint(s, r);
            }
        } else {
            struct gfx_rect wr = view_rect_from_canvas(app.shape.box);
            dashed_rect(s, gfx_rect_inset(wr, 1));
            handles_paint(s, wr);
        }
    }
    if (app.text.active) {
        struct gfx_rect wr = view_rect_from_canvas(app.text.box);
        dashed_rect(s, gfx_rect_inset(wr, 1));
        if (app_canvas_has_keys()) {
            int32_t x, y, h;
            text_caret(&x, &y, &h);
            int32_t sx = view_from_canvas_x(x), sy = view_from_canvas_y(y);
            int32_t sh = view_from_canvas_y((int64_t)y + h) - sy;
            gfx_fill_rect(s, gfx_rect_make(sx, sy, 2, sh), gfx_rgb(0x2D, 0x7D, 0xD2));
        }
    }
}

/* Names, for the ribbon, the status bar and the meaning tree. */
const char *shape_name(enum shape_kind k)
{
    return k < SHAPE_COUNT ? shape_names[k] : "";
}

const char *tool_name(enum tool t)
{
    static const char *const names[TOOL_COUNT] = {
        "Rectangle selection", "Free-form selection", "Pencil", "Fill", "Text", "Eraser",
        "Colour picker", "Magnifier", "Brush", "Shape",
    };
    return t < TOOL_COUNT ? names[t] : "";
}

const char *brush_name(enum brush b)
{
    static const char *const names[BRUSH_COUNT] = {
        "Brush", "Calligraphy brush 1", "Calligraphy brush 2", "Airbrush", "Marker",
    };
    return b < BRUSH_COUNT ? names[b] : "";
}
