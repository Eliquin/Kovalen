/*
 * surface.c - colours, rectangles and surfaces: the basics. See gfx.h.
 */
#include "gfx/gfx.h"
#include "gfx/pixel.h"

/* ------------------------------------------------------------ colours -- */

uint32_t gfx_premultiply(uint32_t straight)
{
    return px_premultiply(straight);
}

uint32_t gfx_unpremultiply(uint32_t p)
{
    uint32_t a = p >> 24;
    if (a == 255)
        return p;
    if (a == 0)
        return 0;
    uint32_t out = a << 24;
    for (int shift = 0; shift <= 16; shift += 8) {
        uint32_t c = (((p >> shift) & 0xFF) * 255 + a / 2) / a;
        out |= (c > 255 ? 255 : c) << shift;
    }
    return out;
}

uint32_t gfx_mix(uint32_t a, uint32_t b, uint32_t t)
{
    if (t > 255)
        t = 255;
    /* a * (255 - t) + b * t, per channel, with the same two-at-once trick. */
    return px_scale(a, 255 - t) + px_scale(b, t);
}

/*
 * Sine: first bring the angle into [-pi, pi] (subtract whole turns), then
 * fold it into [-pi/2, pi/2] (sin(pi - x) = sin(x)), where a short
 * polynomial (the Taylor series up to x^11) is accurate to about 1e-7.
 */
float gfx_sin(float radians)
{
    const double pi = 3.14159265358979323846, two_pi = 2 * pi;
    double x = radians;
    if (x != x || x > 1e9 || x < -1e9)
        return 0.0f;                    /* NaN or absurd: no meaningful answer */
    double turns = x / two_pi;
    long whole = (long)(turns < 0 ? turns - 0.5 : turns + 0.5);
    x -= (double)whole * two_pi;        /* now in [-pi, pi] */
    if (x > pi / 2)
        x = pi - x;
    else if (x < -pi / 2)
        x = -pi - x;
    double x2 = x * x;
    double result = x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72 *
                    (1 - x2 / 110)))));
    return (float)result;
}

float gfx_cos(float radians)
{
    return gfx_sin(radians + 1.57079632679489661923f);
}

/* --------------------------------------------------------- rectangles -- */

/* 64-bit edges, so x + w never overflows. */
struct gfx_rect gfx_rect_intersect(struct gfx_rect a, struct gfx_rect b)
{
    if (gfx_rect_empty(a) || gfx_rect_empty(b))
        return gfx_rect_make(0, 0, 0, 0);
    int64_t x0 = a.x > b.x ? a.x : b.x;
    int64_t y0 = a.y > b.y ? a.y : b.y;
    int64_t ax1 = (int64_t)a.x + a.w, bx1 = (int64_t)b.x + b.w;
    int64_t ay1 = (int64_t)a.y + a.h, by1 = (int64_t)b.y + b.h;
    int64_t x1 = ax1 < bx1 ? ax1 : bx1;
    int64_t y1 = ay1 < by1 ? ay1 : by1;
    if (x1 <= x0 || y1 <= y0)
        return gfx_rect_make(0, 0, 0, 0);
    return gfx_rect_make((int32_t)x0, (int32_t)y0, (int32_t)(x1 - x0), (int32_t)(y1 - y0));
}

static int32_t clamp32(int64_t v)
{
    return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v;
}

struct gfx_rect gfx_rect_union(struct gfx_rect a, struct gfx_rect b)
{
    if (gfx_rect_empty(a))
        return gfx_rect_empty(b) ? gfx_rect_make(0, 0, 0, 0) : b;
    if (gfx_rect_empty(b))
        return a;
    int64_t x0 = a.x < b.x ? a.x : b.x;
    int64_t y0 = a.y < b.y ? a.y : b.y;
    int64_t ax1 = (int64_t)a.x + a.w, bx1 = (int64_t)b.x + b.w;
    int64_t ay1 = (int64_t)a.y + a.h, by1 = (int64_t)b.y + b.h;
    int64_t x1 = ax1 > bx1 ? ax1 : bx1;
    int64_t y1 = ay1 > by1 ? ay1 : by1;
    return gfx_rect_make((int32_t)x0, (int32_t)y0, clamp32(x1 - x0), clamp32(y1 - y0));
}

bool gfx_rect_overlaps(struct gfx_rect a, struct gfx_rect b)
{
    return !gfx_rect_empty(gfx_rect_intersect(a, b));
}

struct gfx_rect gfx_rect_inset(struct gfx_rect r, int32_t by)
{
    return gfx_rect_make(clamp32((int64_t)r.x - by), clamp32((int64_t)r.y - by),
                         clamp32((int64_t)r.w + 2 * (int64_t)by),
                         clamp32((int64_t)r.h + 2 * (int64_t)by));
}

uint64_t gfx_rect_area(struct gfx_rect r)
{
    return gfx_rect_empty(r) ? 0 : (uint64_t)r.w * (uint64_t)r.h;
}

/* ----------------------------------------------------------- surfaces -- */

/* Larger than any screen; keeps width * height * 4 far from overflowing. */
#define MAX_SIDE 16384

bool gfx_surface_init(struct gfx_surface *s, uint32_t *pixels, int32_t width,
                      int32_t height, int32_t stride)
{
    if (pixels == NULL || width <= 0 || height <= 0 || width > MAX_SIDE ||
        height > MAX_SIDE || stride < width || stride > 4 * MAX_SIDE) {
        s->pixels = NULL;
        s->width = s->height = s->stride = 0;
        s->clip = gfx_rect_make(0, 0, 0, 0);
        return false;
    }
    s->pixels = pixels;
    s->width = width;
    s->height = height;
    s->stride = stride;
    s->clip = gfx_rect_make(0, 0, width, height);
    return true;
}

void gfx_surface_sub(const struct gfx_surface *parent, struct gfx_rect r,
                     struct gfx_surface *child)
{
    struct gfx_rect part = gfx_rect_intersect(r, gfx_surface_rect(parent));
    if (gfx_rect_empty(part) || parent->pixels == NULL) {
        child->pixels = NULL;
        child->width = child->height = child->stride = 0;
        child->clip = gfx_rect_make(0, 0, 0, 0);
        return;
    }
    child->pixels = parent->pixels + (size_t)part.y * (size_t)parent->stride + (size_t)part.x;
    child->width = part.w;
    child->height = part.h;
    child->stride = parent->stride;
    /* The parent's clip still applies, in the child's coordinates. */
    struct gfx_rect clip = gfx_rect_intersect(parent->clip, part);
    clip.x -= part.x;
    clip.y -= part.y;
    child->clip = clip;
}

void gfx_set_clip(struct gfx_surface *s, struct gfx_rect r)
{
    s->clip = gfx_rect_intersect(r, gfx_surface_rect(s));
}

void gfx_reset_clip(struct gfx_surface *s)
{
    s->clip = gfx_surface_rect(s);
}

uint32_t gfx_get_pixel(const struct gfx_surface *s, int32_t x, int32_t y)
{
    if (s->pixels == NULL || x < 0 || y < 0 || x >= s->width || y >= s->height)
        return 0;
    return s->pixels[(size_t)y * (size_t)s->stride + (size_t)x];
}
