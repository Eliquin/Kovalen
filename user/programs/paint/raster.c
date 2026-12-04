/*
 * raster.c - putting pixels on the picture: spans, pen tips, lines,
 * shapes and the flood fill.
 *
 * ONE DOOR FOR PIXELS. Everything here ends in raster_span(), which draws
 * one row of pixels and first TOUCHES the history (history.c), so the
 * tiles it is about to change are saved for undo. Shapes are therefore
 * drawn as rows ("scanline" rasterisation): an ellipse is the list of its
 * rows, a polygon is filled row by row from where its edges cross the
 * row. That keeps every drawing operation undoable without the shapes
 * having to know anything about undo.
 *
 * CRISP PIXELS. Paint draws without smoothing (no anti-aliasing): a
 * pixel is either the colour or untouched. That is what a pixel editor
 * needs - the fill bucket can then fill a shape exactly to its edge,
 * and pixel art stays pixel art. Shapes are sampled at pixel CENTRES:
 * pixel (x, y) is inside a shape if the point (x + 0.5, y + 0.5) is.
 *
 * Coordinates may be anything (far off the picture, negative): every row
 * is cut to the target's clip rectangle before a pixel is written.
 */
#include "paint.h"

void target_init(struct target *t, struct gfx_surface *img, struct history *hist)
{
    memset(t, 0, sizeof *t);
    t->img = img;
    t->hist = hist;
    t->clip = gfx_surface_rect(img);
    t->ink = INK_SOLID;
    t->color = gfx_rgb(0, 0, 0);
    t->alpha = 255;
}

/* -------------------------------------------------------------- spans -- */

/* May rectangle r be drawn? Touches the history; see paint.h (MEMORY). */
bool raster_prepare(struct target *t, struct gfx_rect r)
{
    if (t->hist == NULL)
        return true;
    int err = history_touch(t->hist, t->img, r);
    if (err == 0)
        return true;
    if (t->error == 0)
        t->error = err;
    if (t->hist->live)
        return false;                       /* could not be taken back */
    t->hist->lost = true;                   /* drawn, but without undo */
    return true;
}

void raster_span(struct target *t, int32_t x0, int32_t x1, int32_t y)
{
    if (x0 > x1) {
        int32_t s = x0;
        x0 = x1;
        x1 = s;
    }
    struct gfx_rect c = t->clip;
    if (y < c.y || y >= c.y + c.h || x1 < c.x || x0 >= c.x + c.w)
        return;
    if (x0 < c.x)
        x0 = c.x;
    if (x1 > c.x + c.w - 1)
        x1 = c.x + c.w - 1;
    if (!raster_prepare(t, gfx_rect_make(x0, y, x1 - x0 + 1, 1)))
        return;
    uint32_t *row = t->img->pixels + (size_t)y * t->img->stride;
    if (t->ink == INK_SOLID) {
        uint32_t color = t->color | 0xFF000000u;
        for (int32_t x = x0; x <= x1; x++)
            row[x] = color;
    } else {
        /* The marker: see-through, always over what was there BEFORE
         * this stroke, so overlapping dabs don't pile up. */
        for (int32_t x = x0; x <= x1; x++) {
            uint32_t under = history_original(t->hist, t->img, x, y);
            row[x] = gfx_mix(under, t->color, t->alpha) | 0xFF000000u;
        }
    }
}

void raster_pixel(struct target *t, int32_t x, int32_t y)
{
    raster_span(t, x, x, y);
}

void raster_fill_rect(struct target *t, struct gfx_rect r)
{
    r = gfx_rect_intersect(r, t->clip);
    for (int32_t y = r.y; y < r.y + r.h; y++)
        raster_span(t, r.x, r.x + r.w - 1, y);
}

/* ----------------------------------------------------------- pen tips -- */

/* The smallest integer >= x and the largest <= x. */
static int32_t ceil_i(float x)
{
    int32_t i = (int32_t)x;
    return (float)i < x ? i + 1 : i;
}

static int32_t floor_i(float x)
{
    int32_t i = (int32_t)x;
    return (float)i > x ? i - 1 : i;
}

static float sqrt_f(float x)
{
    if (x <= 0.0f)
        return 0.0f;
    float r;
    __asm__ ("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
}

/*
 * A round tip of `size` pixels across: the pixels whose centres are
 * inside the circle of diameter `size` around the tip's centre. The row
 * widths are worked out once per size and kept (a stroke stamps the same
 * tip thousands of times).
 */
#define TIP_MAX 256
static int32_t round_size = -1;
static int16_t round_from[TIP_MAX], round_to[TIP_MAX];

static void round_rows(int32_t size)
{
    if (size == round_size)
        return;
    float r = (float)size / 2.0f;
    for (int32_t j = 0; j < size; j++) {
        float dy = (float)j + 0.5f - r;
        float half = sqrt_f(r * r - dy * dy);
        round_from[j] = (int16_t)ceil_i(r - half - 0.5f);
        round_to[j] = (int16_t)floor_i(r + half - 0.5f);
    }
    round_size = size;
}

void raster_stamp(struct target *t, enum tip tip, int32_t size, int32_t x, int32_t y)
{
    if (size < 1)
        size = 1;
    if (size > TIP_MAX)
        size = TIP_MAX;
    /* The tip's box: size pixels, centred on (x, y) (an even size has its
     * extra pixel right and below). */
    int32_t left = x - (size - 1) / 2, top = y - (size - 1) / 2;
    switch (tip) {
    case TIP_SQUARE:
        raster_fill_rect(t, gfx_rect_make(left, top, size, size));
        break;
    case TIP_ROUND:
        round_rows(size);
        for (int32_t j = 0; j < size; j++)
            if (round_from[j] <= round_to[j])
                raster_span(t, left + round_from[j], left + round_to[j], top + j);
        break;
    case TIP_SLASH:
    case TIP_BACKSLASH:
        /* A thin slanted nib, two pixels thick so diagonal strokes along
         * it don't fall apart. */
        for (int32_t j = 0; j < size; j++) {
            int32_t col = tip == TIP_SLASH ? size - 1 - j : j;
            raster_span(t, left + col, left + col + (size > 1 ? 1 : 0), top + j);
        }
        break;
    }
}

int32_t raster_line_points(int32_t x0, int32_t y0, int32_t x1, int32_t y1, point_fn fn,
                           void *context)
{
    /* Bresenham's line: step along the longer axis one pixel at a time,
     * keeping an integer error term for the shorter one. */
    int64_t dx = x1 > x0 ? (int64_t)x1 - x0 : (int64_t)x0 - x1;
    int64_t dy = y1 > y0 ? (int64_t)y1 - y0 : (int64_t)y0 - y1;
    int32_t sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int64_t err = dx - dy;
    int32_t n = 0;
    for (;;) {
        fn(context, x0, y0);
        n++;
        if (x0 == x1 && y0 == y1)
            break;
        int64_t e2 = 2 * err;
        if (e2 > -dy) {
            err -= dy;
            x0 += sx;
        }
        if (e2 < dx) {
            err += dx;
            y0 += sy;
        }
    }
    return n;
}

struct line_context {
    struct target *t;
    enum tip tip;
    int32_t size;
};

static void line_dab(void *context, int32_t x, int32_t y)
{
    struct line_context *c = context;
    if (c->size <= 1)
        raster_span(c->t, x, x, y);
    else
        raster_stamp(c->t, c->tip, c->size, x, y);
}

void raster_line(struct target *t, enum tip tip, int32_t size, int32_t x0, int32_t y0,
                 int32_t x1, int32_t y1)
{
    /* A line far longer than any picture is cut first, so a wild
     * coordinate can't make us step through millions of points. */
    const int32_t far = 4 * PAINT_MAX_SIDE;
    if (x0 < -far || x0 > far || y0 < -far || y0 > far || x1 < -far || x1 > far ||
        y1 < -far || y1 > far)
        return;
    struct line_context c = { t, tip, size };
    raster_line_points(x0, y0, x1, y1, line_dab, &c);
}

void raster_spray(struct target *t, int32_t size, int32_t x, int32_t y, int32_t count,
                  uint32_t *seed)
{
    int32_t r = size / 2 > 1 ? size / 2 : 1;
    for (int32_t i = 0; i < count; i++) {
        /* A small "xorshift" random generator: plenty for paint drops. */
        int32_t dx, dy;
        do {
            uint32_t s = *seed;
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            *seed = s;
            dx = (int32_t)(s % (uint32_t)(2 * r + 1)) - r;
            dy = (int32_t)((s >> 16) % (uint32_t)(2 * r + 1)) - r;
        } while (dx * dx + dy * dy > r * r);
        raster_pixel(t, x + dx, y + dy);
    }
}

/* ---------------------------------------------- ellipses, rectangles -- */

/*
 * A shape whose every row is ONE run of pixels (an ellipse, a rounded
 * rectangle): row_extent gives the run's ends at row centre yc, as
 * picture x coordinates, or false if the row misses the shape.
 */
struct rowshape {
    float x0, y0, x1, y1;           /* the box's edges                    */
    float radius;                   /* rounded rect corners; < 0: ellipse */
};

static bool row_extent(const struct rowshape *s, float yc, float *xa, float *xb)
{
    if (yc < s->y0 || yc > s->y1 || s->x1 <= s->x0 || s->y1 <= s->y0)
        return false;
    float off;
    if (s->radius < 0.0f) {
        float a = (s->x1 - s->x0) / 2.0f, b = (s->y1 - s->y0) / 2.0f;
        float dy = (yc - (s->y0 + b)) / b;
        float half = a * sqrt_f(1.0f - dy * dy);
        off = a - half;
    } else {
        float r = s->radius;
        float max_r = (s->x1 - s->x0) / 2.0f;
        if ((s->y1 - s->y0) / 2.0f < max_r)
            max_r = (s->y1 - s->y0) / 2.0f;
        if (r > max_r)
            r = max_r;
        float d = 0.0f;
        if (yc < s->y0 + r)
            d = s->y0 + r - yc;
        else if (yc > s->y1 - r)
            d = yc - (s->y1 - r);
        off = d > 0.0f ? r - sqrt_f(r * r - d * d) : 0.0f;
    }
    *xa = s->x0 + off;
    *xb = s->x1 - off;
    return *xb >= *xa;
}

/* The pixels with centres in [xa, xb]. */
static bool centre_run(float xa, float xb, int32_t *a, int32_t *b)
{
    *a = ceil_i(xa - 0.5f);
    *b = floor_i(xb - 0.5f);
    return *a <= *b;
}

/*
 * The run of pixels the shape covers on row y. Sampling at pixel
 * centres alone would leave a thin ellipse short of its box (no centre
 * on the top row, the sides missed on a flat one); like the classic
 * paint programs, the shape must always touch all four sides of the box
 * it was dragged out in. So the middle row(s) span the whole width, and
 * a row the shape crosses without covering a centre gets its middle
 * pixel(s).
 */
static bool row_run(const struct rowshape *s, int32_t y, int32_t *a, int32_t *b)
{
    float yc = (float)y + 0.5f, xa, xb;
    if (!row_extent(s, yc, &xa, &xb))
        return false;
    float cy = (s->y0 + s->y1) / 2.0f;
    if (yc >= cy - 0.5f && yc <= cy + 0.5f)
        return centre_run(s->x0, s->x1, a, b);
    if (centre_run(xa, xb, a, b))
        return true;
    float mid = (xa + xb) / 2.0f;
    *a = ceil_i(mid - 1.0f);
    *b = floor_i(mid);
    return *a <= *b;
}

/* The rows of the box that can be drawn (inside the clip). */
static void row_range(const struct target *t, float y0, float y1, int32_t *top, int32_t *bottom)
{
    if (y0 < (float)t->clip.y)
        y0 = (float)t->clip.y;
    if (y1 > (float)(t->clip.y + t->clip.h))
        y1 = (float)(t->clip.y + t->clip.h);
    *top = floor_i(y0);
    *bottom = ceil_i(y1);
}

static void rowshape_fill(struct target *t, const struct rowshape *s)
{
    int32_t top, bottom;
    row_range(t, s->y0, s->y1, &top, &bottom);
    for (int32_t y = top; y < bottom; y++) {
        int32_t a, b;
        if (row_run(s, y, &a, &b))
            raster_span(t, a, b, y);
    }
}

/* The ring between `outer` and `inner`: per row, the outer run minus the
 * inner one - so the outline is closed whatever its slope. */
static void rowshape_ring(struct target *t, const struct rowshape *outer,
                          const struct rowshape *inner)
{
    int32_t top, bottom;
    row_range(t, outer->y0, outer->y1, &top, &bottom);
    for (int32_t y = top; y < bottom; y++) {
        int32_t a, b, c, d;
        if (!row_run(outer, y, &a, &b))
            continue;
        if (row_run(inner, y, &c, &d) && c > a && d < b) {
            raster_span(t, a, c - 1, y);
            raster_span(t, d + 1, b, y);
        } else {
            raster_span(t, a, b, y);
        }
    }
}

static struct rowshape rowshape_of(struct gfx_rect r, float radius)
{
    struct rowshape s = { (float)r.x, (float)r.y, (float)(r.x + r.w), (float)(r.y + r.h),
                          radius };
    return s;
}

static struct rowshape rowshape_inset(struct rowshape s, float by)
{
    s.x0 += by;
    s.y0 += by;
    s.x1 -= by;
    s.y1 -= by;
    if (s.radius >= 0.0f)
        s.radius = s.radius > by ? s.radius - by : 0.0f;
    return s;
}

void raster_ellipse_fill(struct target *t, struct gfx_rect r)
{
    struct rowshape s = rowshape_of(r, -1.0f);
    rowshape_fill(t, &s);
}

void raster_ellipse_outline(struct target *t, struct gfx_rect r, int32_t width)
{
    struct rowshape s = rowshape_of(r, -1.0f);
    struct rowshape inner = rowshape_inset(s, (float)width);
    rowshape_ring(t, &s, &inner);
}

void raster_rect_outline(struct target *t, struct gfx_rect r, int32_t width)
{
    if (width * 2 >= r.w || width * 2 >= r.h) {
        raster_fill_rect(t, r);
        return;
    }
    raster_fill_rect(t, gfx_rect_make(r.x, r.y, r.w, width));
    raster_fill_rect(t, gfx_rect_make(r.x, r.y + r.h - width, r.w, width));
    raster_fill_rect(t, gfx_rect_make(r.x, r.y + width, width, r.h - 2 * width));
    raster_fill_rect(t, gfx_rect_make(r.x + r.w - width, r.y + width, width, r.h - 2 * width));
}

void raster_round_rect_fill(struct target *t, struct gfx_rect r, int32_t radius)
{
    struct rowshape s = rowshape_of(r, (float)radius);
    rowshape_fill(t, &s);
}

void raster_round_rect_outline(struct target *t, struct gfx_rect r, int32_t radius,
                               int32_t width)
{
    struct rowshape s = rowshape_of(r, (float)radius);
    struct rowshape inner = rowshape_inset(s, (float)width);
    rowshape_ring(t, &s, &inner);
}

/* ------------------------------------------------------------ polygons -- */

int shape_outline(enum shape_kind kind, float x0, float y0, float x1, float y1,
                  struct fpoint *out)
{
    float w = x1 - x0, h = y1 - y0, mx = x0 + w / 2.0f, my = y0 + h / 2.0f;
    int n = 0;
#define PT(px, py) (out[n].x = (px), out[n].y = (py), n++)
    switch (kind) {
    case SHAPE_TRIANGLE:
        PT(mx, y0); PT(x1, y1); PT(x0, y1);
        break;
    case SHAPE_RIGHT_TRIANGLE:
        PT(x0, y0); PT(x1, y1); PT(x0, y1);
        break;
    case SHAPE_DIAMOND:
        PT(mx, y0); PT(x1, my); PT(mx, y1); PT(x0, my);
        break;
    case SHAPE_HEXAGON:
        PT(x0 + w / 4.0f, y0); PT(x1 - w / 4.0f, y0); PT(x1, my);
        PT(x1 - w / 4.0f, y1); PT(x0 + w / 4.0f, y1); PT(x0, my);
        break;
    case SHAPE_ARROW: {
        /* Pointing right: a shaft half as tall as the box, then the head. */
        float neck = x0 + w * 0.55f, shaft = h * 0.25f;
        PT(x0, y0 + shaft); PT(neck, y0 + shaft); PT(neck, y0); PT(x1, my);
        PT(neck, y1); PT(neck, y1 - shaft); PT(x0, y1 - shaft);
        break;
    }
    case SHAPE_STAR:
        /* Five points; the inner corners at 0.38 of the outer radius
         * (the proportion of a regular five-pointed star). */
        for (int k = 0; k < 10; k++) {
            float angle = (-90.0f + 36.0f * (float)k) * 3.14159265f / 180.0f;
            float f = k % 2 == 0 ? 1.0f : 0.382f;
            PT(mx + gfx_cos(angle) * w / 2.0f * f, my + gfx_sin(angle) * h / 2.0f * f);
        }
        break;
    default:
        break;
    }
#undef PT
    return n;
}

/*
 * Even-odd polygon filling: on each row, find where the edges cross the
 * row's centre line, sort those crossings, and fill between pairs. An
 * edge counts on a row when it crosses yc from one side to the other
 * (one end included, the other not), so a vertex on the line is counted
 * exactly once and the result has no stray pixels.
 */
#define CROSSINGS_MAX 4096

void polygon_spans(const struct fpoint *p, int count, struct gfx_rect clip, span_fn fn,
                   void *context)
{
    static float xs[CROSSINGS_MAX];
    if (count < 3)
        return;
    if (count > CROSSINGS_MAX)
        count = CROSSINGS_MAX;
    float top = p[0].y, bottom = p[0].y;
    for (int i = 1; i < count; i++) {
        if (p[i].y < top)
            top = p[i].y;
        if (p[i].y > bottom)
            bottom = p[i].y;
    }
    /* (Clamped in float first: a wild coordinate must not overflow.) */
    if (top < (float)clip.y)
        top = (float)clip.y;
    if (bottom > (float)(clip.y + clip.h))
        bottom = (float)(clip.y + clip.h);
    int32_t y0 = floor_i(top), y1 = ceil_i(bottom);
    for (int32_t y = y0; y < y1; y++) {
        float yc = (float)y + 0.5f;
        int n = 0;
        for (int i = 0; i < count; i++) {
            const struct fpoint *a = &p[i], *b = &p[(i + 1) % count];
            if ((a->y <= yc && b->y > yc) || (b->y <= yc && a->y > yc)) {
                float x = a->x + (yc - a->y) * (b->x - a->x) / (b->y - a->y);
                /* Insertion sort as we go: crossings are few per row. */
                int j = n++;
                while (j > 0 && xs[j - 1] > x) {
                    xs[j] = xs[j - 1];
                    j--;
                }
                xs[j] = x;
            }
        }
        for (int i = 0; i + 1 < n; i += 2) {
            int32_t a, b;
            /* Clamp before converting: x may be far outside. */
            float xa = xs[i] < (float)clip.x - 1.0f ? (float)clip.x - 1.0f : xs[i];
            float xb = xs[i + 1] > (float)(clip.x + clip.w + 1) ? (float)(clip.x + clip.w + 1)
                                                                 : xs[i + 1];
            if (centre_run(xa, xb, &a, &b))
                fn(context, a, b, y);
        }
    }
}

static void fill_span(void *context, int32_t a, int32_t b, int32_t y)
{
    raster_span(context, a, b, y);
}

void raster_polygon_fill(struct target *t, const struct fpoint *p, int count)
{
    polygon_spans(p, count, t->clip, fill_span, t);
}

void raster_polygon_outline(struct target *t, const struct fpoint *p, int count, int32_t width,
                            bool closed)
{
    for (int i = 0; i + 1 < count + (closed ? 1 : 0); i++) {
        const struct fpoint *a = &p[i], *b = &p[(i + 1) % count];
        raster_line(t, TIP_ROUND, width, floor_i(a->x), floor_i(a->y), floor_i(b->x),
                    floor_i(b->y));
    }
    if (count == 1)
        raster_stamp(t, TIP_ROUND, width, floor_i(p[0].x), floor_i(p[0].y));
}

void raster_curve(struct target *t, const struct fpoint p[4], int32_t width)
{
    /* Enough segments that each is a few pixels long: the polyline then
     * looks like the curve. */
    float length = 0.0f;
    for (int i = 0; i < 3; i++) {
        float dx = p[i + 1].x - p[i].x, dy = p[i + 1].y - p[i].y;
        length += sqrt_f(dx * dx + dy * dy);
    }
    int segments = (int)(length / 4.0f);
    if (segments < 8)
        segments = 8;
    if (segments > 400)
        segments = 400;
    struct fpoint prev = p[0];
    for (int i = 1; i <= segments; i++) {
        float u = (float)i / (float)segments, v = 1.0f - u;
        float b0 = v * v * v, b1 = 3 * u * v * v, b2 = 3 * u * u * v, b3 = u * u * u;
        struct fpoint q = { b0 * p[0].x + b1 * p[1].x + b2 * p[2].x + b3 * p[3].x,
                            b0 * p[0].y + b1 * p[1].y + b2 * p[2].y + b3 * p[3].y };
        raster_line(t, TIP_ROUND, width, floor_i(prev.x), floor_i(prev.y), floor_i(q.x),
                    floor_i(q.y));
        prev = q;
    }
}

/* -------------------------------------------------------- flood fill -- */

struct run {
    int32_t x0, x1, y;              /* look for the area in row y, x0..x1 */
};

#define FLOOD_STACK_MAX 16384
size_t flood_stack_limit = FLOOD_STACK_MAX;

struct flood {
    struct target *t;
    struct gfx_rect area;           /* the clip: walls all around         */
    uint32_t  from;                 /* the colour being replaced          */
    uint8_t  *filled;               /* 1 bit per pixel of `area`          */
    uint8_t  *pending;              /* 1 byte per row: scan it again      */
    bool      any_pending;
    struct run *stack;
    size_t    depth;
    int64_t   count;
};

static inline uint32_t flood_pixel(const struct flood *f, int32_t x, int32_t y)
{
    return f->t->img->pixels[(size_t)y * f->t->img->stride + x];
}

static inline bool flood_was_filled(const struct flood *f, int32_t x, int32_t y)
{
    size_t bit = (size_t)(y - f->area.y) * (size_t)f->area.w + (size_t)(x - f->area.x);
    return (f->filled[bit >> 3] >> (bit & 7)) & 1;
}

static void flood_push(struct flood *f, int32_t x0, int32_t x1, int32_t y)
{
    if (y < f->area.y || y >= f->area.y + f->area.h)
        return;
    if (f->depth < flood_stack_limit) {
        f->stack[f->depth++] = (struct run){ x0, x1, y };
    } else {
        /* No room: remember the row instead; it is scanned again once the
         * stack is empty. */
        f->pending[y - f->area.y] = 1;
        f->any_pending = true;
    }
}

/* Fill the run of `from` pixels through (x, y) and queue its neighbours.
 * Returns the run's right end (to continue scanning after it), or -1
 * on error. */
static int32_t flood_run(struct flood *f, int32_t x, int32_t y)
{
    int32_t left = x, right = x;
    int32_t min_x = f->area.x, max_x = f->area.x + f->area.w - 1;
    while (left > min_x && flood_pixel(f, left - 1, y) == f->from)
        left--;
    while (right < max_x && flood_pixel(f, right + 1, y) == f->from)
        right++;
    raster_span(f->t, left, right, y);
    if (flood_pixel(f, left, y) == f->from)
        return -1;                          /* could not draw: stop, don't loop */
    size_t bit = (size_t)(y - f->area.y) * (size_t)f->area.w + (size_t)(left - f->area.x);
    for (int32_t i = left; i <= right; i++, bit++)
        f->filled[bit >> 3] |= (uint8_t)(1u << (bit & 7));
    f->count += right - left + 1;
    flood_push(f, left, right, y - 1);
    flood_push(f, left, right, y + 1);
    return right;
}

/* Fill every `from` run in row y between x0 and x1. */
static int flood_scan(struct flood *f, int32_t x0, int32_t x1, int32_t y)
{
    for (int32_t x = x0; x <= x1; x++) {
        if (flood_pixel(f, x, y) != f->from)
            continue;
        int32_t end = flood_run(f, x, y);
        if (end < 0)
            return -1;
        x = end;
    }
    return 0;
}

int64_t raster_flood_fill(struct target *t, int32_t x, int32_t y)
{
    static struct run stack[FLOOD_STACK_MAX];
    struct flood f;
    memset(&f, 0, sizeof f);
    f.t = t;
    f.area = gfx_rect_intersect(t->clip, gfx_surface_rect(t->img));
    if (!gfx_rect_contains(f.area, x, y))
        return 0;
    f.from = flood_pixel(&f, x, y);
    if (f.from == (t->color | 0xFF000000u) || t->ink != INK_SOLID)
        return 0;                           /* already that colour */
    if (flood_stack_limit > FLOOD_STACK_MAX || flood_stack_limit < 1)
        flood_stack_limit = FLOOD_STACK_MAX;
    size_t bits = (size_t)f.area.w * (size_t)f.area.h;
    f.filled = paint_malloc((bits + 7) / 8);
    f.pending = paint_malloc((size_t)f.area.h);
    if (f.filled == NULL || f.pending == NULL) {
        free(f.filled);
        free(f.pending);
        return -ENOMEM;
    }
    memset(f.filled, 0, (bits + 7) / 8);
    memset(f.pending, 0, (size_t)f.area.h);
    f.stack = stack;

    int err = flood_run(&f, x, y) < 0 ? -1 : 0;
    while (err == 0) {
        while (err == 0 && f.depth > 0) {
            struct run r = f.stack[--f.depth];
            err = flood_scan(&f, r.x0, r.x1, r.y);
        }
        if (err < 0 || !f.any_pending)
            break;
        /* Rows that didn't fit on the stack: any `from` pixel there next
         * to a pixel this fill painted belongs to the area. */
        f.any_pending = false;
        for (int32_t row = 0; row < f.area.h && err == 0; row++) {
            if (!f.pending[row])
                continue;
            f.pending[row] = 0;
            int32_t yy = f.area.y + row;
            for (int32_t xx = f.area.x; xx < f.area.x + f.area.w && err == 0; xx++) {
                if (flood_pixel(&f, xx, yy) != f.from)
                    continue;
                bool next_to = (yy > f.area.y && flood_was_filled(&f, xx, yy - 1)) ||
                               (yy + 1 < f.area.y + f.area.h && flood_was_filled(&f, xx, yy + 1));
                if (next_to) {
                    int32_t end = flood_run(&f, xx, yy);
                    if (end < 0)
                        err = -1;
                    else
                        xx = end;
                }
            }
        }
    }
    free(f.filled);
    free(f.pending);
    if (err < 0)
        return t->error < 0 ? t->error : -ENOMEM;
    return f.count;
}
