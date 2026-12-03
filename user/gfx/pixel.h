/*
 * pixel.h - the arithmetic of mixing pixels. Internal to the library.
 *
 * DIVIDING BY 255, FAST
 * Blending needs x * f / 255 (f = an opacity 0-255) for every channel of
 * every pixel - millions of times per frame. A real division is slow. The
 * classic trick: for t = x * f + 128,
 *
 *     t / 255  ==  (t + (t >> 8)) >> 8       (exactly, rounded, for x, f <= 255)
 *
 * and it can do TWO channels at once: red and blue sit 16 bits apart in
 * the pixel (0x00RR00BB after masking), far enough that their products
 * (at most 255 * 255 < 65536) never spill into each other. Alpha and green
 * are done the same way after shifting them down by 8.
 */
#ifndef GFX_PIXEL_H
#define GFX_PIXEL_H

#include <stdint.h>

/* Every channel of p times f / 255 (rounded). */
static inline uint32_t px_scale(uint32_t p, uint32_t f)
{
    uint32_t rb = (p & 0x00FF00FFu) * f + 0x00800080u;
    rb = ((rb + ((rb >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
    uint32_t ag = ((p >> 8) & 0x00FF00FFu) * f + 0x00800080u;
    ag = (ag + ((ag >> 8) & 0x00FF00FFu)) & 0xFF00FF00u;
    return rb | ag;
}

/* Premultiplied `src` drawn over `dst` ("source over"). Because src's
 * channels are at most its alpha, the sum can't overflow a channel. */
static inline uint32_t px_over(uint32_t dst, uint32_t src)
{
    uint32_t a = src >> 24;
    if (a == 255)
        return src;
    if (a == 0)
        return dst;
    return src + px_scale(dst, 255 - a);
}

/* Premultiplied `src` at `coverage` (0-255) drawn over `dst`: for the
 * edges of smooth shapes and letters. */
static inline uint32_t px_over_coverage(uint32_t dst, uint32_t src, uint32_t coverage)
{
    if (coverage >= 255)
        return px_over(dst, src);
    if (coverage == 0)
        return dst;
    return px_over(dst, px_scale(src, coverage));
}

/* A straight colour in the premultiplied format. */
static inline uint32_t px_premultiply(uint32_t c)
{
    uint32_t a = c >> 24;
    if (a == 255)
        return c;
    /* Scaling with alpha forced to 255 leaves exactly `a` in the alpha. */
    return px_scale(c | 0xFF000000u, a);
}

/* Square root with the CPU's own instruction (no C library here). */
static inline float px_sqrtf(float x)
{
    float result;
    __asm__ ("sqrtss %1, %0" : "=x"(result) : "x"(x));
    return result;
}

static inline float px_clampf(float x, float lo, float hi)
{
    return x < lo ? lo : x > hi ? hi : x;
}

/* 0.0-1.0 -> 0-255, rounded. */
static inline uint32_t px_coverage(float c)
{
    if (c <= 0.0f)
        return 0;
    if (c >= 1.0f)
        return 255;
    return (uint32_t)(c * 255.0f + 0.5f);
}

static inline int32_t px_floor(float x)
{
    int32_t i = (int32_t)x;
    return (float)i > x ? i - 1 : i;
}

static inline int32_t px_ceil(float x)
{
    int32_t i = (int32_t)x;
    return (float)i < x ? i + 1 : i;
}

#endif
