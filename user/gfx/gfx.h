/*
 * gfx.h - the LearnOS graphics library: drawing into pixel buffers.
 *
 * Programs that draw - the demo, the image viewer, and in Stage 8 the
 * window manager and every app - use this library. It runs in USER mode
 * and knows nothing about the screen: it draws into a SURFACE, a block of
 * memory holding pixels. Showing a surface on the screen is a separate
 * step (display_present in learnos.h), done only for the parts that
 * changed (see gfx/damage.h). Drawing a whole frame first and then showing
 * it in one go is "double buffering": the screen never shows a half-drawn
 * picture, so nothing flickers.
 *
 * PIXELS
 * Every pixel is 32 bits: 0xAARRGGBB - alpha (opacity), red, green, blue,
 * 0-255 each. In a surface, colours are stored PREMULTIPLIED: red, green
 * and blue are already multiplied by alpha (a half-transparent white is
 * 0x80808080, not 0x80FFFFFF). That makes drawing one picture over another
 * ("compositing") a single multiply per channel:
 *
 *     result = source + destination * (255 - source alpha) / 255
 *
 * and makes scaling transparent images look right (no dark fringes).
 * Colours you PASS to the drawing functions are ordinary ("straight")
 * colours, made with gfx_rgb() / gfx_rgba(); the functions convert them.
 * A surface meant for the screen simply keeps alpha = 255 everywhere.
 *
 * CLIPPING
 * Every surface has a clip rectangle: drawing never changes a pixel outside
 * it (nor outside the surface). Set it to draw only into one part - a
 * window, a damaged area - and nothing else can be touched by accident.
 * Coordinates may be anything, even far off the surface: everything is
 * clipped before a single pixel is written, so a wrong coordinate costs
 * nothing and corrupts nothing.
 *
 * The library is plain C with no system calls and no memory allocation:
 * memory for surfaces comes from the caller (gfx_surface_alloc in the user
 * library, or a shared memory block).
 */
#ifndef GFX_GFX_H
#define GFX_GFX_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ------------------------------------------------------------ colours -- */

/* Straight (not premultiplied) colours, for passing to drawing functions. */
static inline uint32_t gfx_rgb(uint32_t r, uint32_t g, uint32_t b)
{
    return 0xFF000000u | (r & 0xFF) << 16 | (g & 0xFF) << 8 | (b & 0xFF);
}

static inline uint32_t gfx_rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    return (a & 0xFF) << 24 | (r & 0xFF) << 16 | (g & 0xFF) << 8 | (b & 0xFF);
}

/* The same colour with a different opacity. */
static inline uint32_t gfx_with_alpha(uint32_t color, uint32_t alpha)
{
    return (color & 0x00FFFFFFu) | (alpha & 0xFF) << 24;
}

/* Straight <-> premultiplied (the surface format). */
uint32_t gfx_premultiply(uint32_t straight);
uint32_t gfx_unpremultiply(uint32_t premultiplied);

/* A colour between a and b: t = 0 gives a, t = 255 gives b. */
uint32_t gfx_mix(uint32_t a, uint32_t b, uint32_t t);

/* Sine and cosine of an angle in radians, accurate to about 1e-6 - enough
 * for drawing (there is no maths library in LearnOS). */
float gfx_sin(float radians);
float gfx_cos(float radians);

/* ---------------------------------------------------------- rectangles -- */

struct gfx_rect {
    int32_t x, y;           /* top-left corner                         */
    int32_t w, h;           /* size; <= 0 in either means "empty"      */
};

static inline struct gfx_rect gfx_rect_make(int32_t x, int32_t y, int32_t w, int32_t h)
{
    struct gfx_rect r = { x, y, w, h };
    return r;
}

static inline bool gfx_rect_empty(struct gfx_rect r)
{
    return r.w <= 0 || r.h <= 0;
}

static inline bool gfx_rect_contains(struct gfx_rect r, int32_t x, int32_t y)
{
    return x >= r.x && y >= r.y && (int64_t)x < (int64_t)r.x + r.w &&
           (int64_t)y < (int64_t)r.y + r.h;
}

/* The common part of a and b (empty if they don't overlap). */
struct gfx_rect gfx_rect_intersect(struct gfx_rect a, struct gfx_rect b);
/* The smallest rectangle around both (an empty one is ignored). */
struct gfx_rect gfx_rect_union(struct gfx_rect a, struct gfx_rect b);
bool gfx_rect_overlaps(struct gfx_rect a, struct gfx_rect b);
/* r grown by `by` pixels on every side (shrunk if negative). */
struct gfx_rect gfx_rect_inset(struct gfx_rect r, int32_t by);
/* Pixels in r (0 if empty). */
uint64_t gfx_rect_area(struct gfx_rect r);

/* ------------------------------------------------------------ surfaces -- */

struct gfx_surface {
    uint32_t *pixels;       /* pixel (x, y) is pixels[y * stride + x]     */
    int32_t   width, height;
    int32_t   stride;       /* pixels from one row to the next (>= width) */
    struct gfx_rect clip;   /* drawing is limited to this                 */
};

/* Describe existing memory as a surface (clip = all of it). Returns false
 * (and an empty surface) for nonsense sizes. */
bool gfx_surface_init(struct gfx_surface *s, uint32_t *pixels, int32_t width,
                      int32_t height, int32_t stride);

/*
 * A surface for part of another one: same memory, so drawing into the
 * child draws into the parent; its (0, 0) is the parent's (r.x, r.y). The
 * part is cut to the parent's size. For drawing a window's contents with
 * the window's own coordinates.
 */
void gfx_surface_sub(const struct gfx_surface *parent, struct gfx_rect r,
                     struct gfx_surface *child);

/* Limit drawing to r (within the surface); reset to the whole surface. */
void gfx_set_clip(struct gfx_surface *s, struct gfx_rect r);
void gfx_reset_clip(struct gfx_surface *s);

static inline struct gfx_rect gfx_surface_rect(const struct gfx_surface *s)
{
    return gfx_rect_make(0, 0, s->width, s->height);
}

/* Read one pixel (premultiplied); 0 outside the surface. */
uint32_t gfx_get_pixel(const struct gfx_surface *s, int32_t x, int32_t y);

/* ------------------------------------------------------------- drawing -- */

/* Set every pixel in the clip area to `color` (no blending). */
void gfx_clear(struct gfx_surface *s, uint32_t color);

/* Set one pixel, blending if `color` is transparent. */
void gfx_put_pixel(struct gfx_surface *s, int32_t x, int32_t y, uint32_t color);

/* A filled rectangle; transparent colours are blended over what's there. */
void gfx_fill_rect(struct gfx_surface *s, struct gfx_rect r, uint32_t color);

/* A rectangle outline, `thickness` pixels wide, inside r. */
void gfx_draw_rect(struct gfx_surface *s, struct gfx_rect r, int32_t thickness,
                   uint32_t color);

/* Straight lines, 1 pixel, no smoothing (crisp, for UI borders). */
void gfx_draw_hline(struct gfx_surface *s, int32_t x, int32_t y, int32_t length,
                    uint32_t color);
void gfx_draw_vline(struct gfx_surface *s, int32_t x, int32_t y, int32_t length,
                    uint32_t color);
void gfx_draw_line(struct gfx_surface *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                   uint32_t color);

/*
 * A smooth (anti-aliased) line of any width, with round ends. Coordinates
 * are in pixels and may have fractions: (10.5, 10.5) is the CENTRE of pixel
 * (10, 10).
 */
void gfx_draw_line_smooth(struct gfx_surface *s, float x0, float y0, float x1, float y1,
                          float width, uint32_t color);

/* Smooth circles: filled, or a ring `width` pixels wide. */
void gfx_fill_circle(struct gfx_surface *s, float cx, float cy, float radius, uint32_t color);
void gfx_draw_circle(struct gfx_surface *s, float cx, float cy, float radius, float width,
                     uint32_t color);

/* Rectangles with smoothly rounded corners (radius in pixels). */
void gfx_fill_round_rect(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                         uint32_t color);
void gfx_draw_round_rect(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                         int32_t thickness, uint32_t color);

/* A colour gradient across r: top to bottom, or left to right. */
enum gfx_direction { GFX_VERTICAL, GFX_HORIZONTAL };
void gfx_fill_gradient(struct gfx_surface *s, struct gfx_rect r, uint32_t from, uint32_t to,
                       enum gfx_direction direction);

/*
 * A soft shadow around the (rounded) rectangle r: `color` right at its
 * edge, fading to nothing `blur` pixels away. Drawn under a window, it
 * makes the window seem to float. The inside of r is left alone: the
 * window covers it anyway.
 */
void gfx_draw_shadow(struct gfx_surface *s, struct gfx_rect r, int32_t radius, int32_t blur,
                     uint32_t color);

/*
 * Draw a COVERAGE MASK in a colour: mask[y * stride + x] = how much of the
 * pixel the shape covers, 0-255. For single-colour icons and shapes.
 */
void gfx_fill_mask(struct gfx_surface *s, int32_t x, int32_t y, const uint8_t *mask,
                   int32_t width, int32_t height, int32_t stride, uint32_t color);

/* ------------------------------------------------- copying surfaces -- */

/* Copy src_rect of src to (x, y) in dst, replacing what's there. */
void gfx_blit(struct gfx_surface *dst, int32_t x, int32_t y,
              const struct gfx_surface *src, struct gfx_rect src_rect);

/* Draw src_rect of src over dst at (x, y), using its transparency, and
 * additionally made `opacity` (0-255) transparent as a whole. */
void gfx_blend(struct gfx_surface *dst, int32_t x, int32_t y,
               const struct gfx_surface *src, struct gfx_rect src_rect, uint32_t opacity);

/* Flags for gfx_blit_scaled. */
#define GFX_SCALE_SMOOTH  0x1   /* bilinear filtering (else: nearest pixel)    */
#define GFX_SCALE_BLEND   0x2   /* draw over dst using transparency (else copy) */

/* Stretch or shrink src_rect of src to fill dst_rect of dst. */
void gfx_blit_scaled(struct gfx_surface *dst, struct gfx_rect dst_rect,
                     const struct gfx_surface *src, struct gfx_rect src_rect,
                     unsigned flags);

#endif
