/*
 * view.c - the picture into the window, and the few shapes the controls
 * need.
 *
 * THE PICTURE: libswscale converts the decoded picture (yuv420p,
 * yuv420p10, nv12...) to the window's pixels (B, G, R, X: BGR0) and
 * scales it in one pass, writing straight into the frame of the window's
 * shared buffer that the desktop is not showing (wm.h, WM_FLAG_FLIP) - no
 * copy in between. Its shape is kept (the pixels' own shape too: DVDs and
 * some TV recordings have non-square pixels); what is left of the window
 * is black.
 *
 * The scaler is chosen by its SWS_* flag (settings: [video] scaler):
 * "bilinear" by default - at the screen's own size (1080p in full screen)
 * nothing is scaled and every filter costs the same; "fast" (libswscale's
 * fast bilinear) is cheaper when it does scale; video --bench measures
 * either.
 */
#include <math.h>
#include <string.h>

#include <libavutil/pixdesc.h>

#include "video.h"
#include "gfx/font.h"

int scaler_flags_for(const char *name)
{
    if (strcmp(name, "fast") == 0)
        return SWS_FAST_BILINEAR;
    if (strcmp(name, "bilinear") == 0)
        return SWS_BILINEAR;
    if (strcmp(name, "bicubic") == 0)
        return SWS_BICUBIC;
    if (strcmp(name, "point") == 0)
        return SWS_POINT;
    return -1;
}

void scaler_free(struct scaler *sc)
{
    sws_free_context(&sc->sws);
    av_frame_free(&sc->out);
}

void picture_fit(const AVFrame *f, AVRational stream_sar, int32_t w, int32_t h,
                 int32_t *x, int32_t *y, int32_t *pw, int32_t *ph)
{
    AVRational sar = f->sample_aspect_ratio.num > 0 ? f->sample_aspect_ratio : stream_sar;
    double aspect = f->height > 0 ? (double)f->width / f->height : 1.0;
    if (sar.num > 0 && sar.den > 0)
        aspect *= av_q2d(sar);
    if (aspect <= 0 || !isfinite(aspect))
        aspect = 1.0;
    int32_t fw = w, fh = (int32_t)lrint(w / aspect);
    if (fh > h) {
        fh = h;
        fw = (int32_t)lrint(h * aspect);
    }
    if (fw > w)
        fw = w;
    if (fw < 1)
        fw = 1;
    if (fh < 1)
        fh = 1;
    *pw = fw;
    *ph = fh;
    *x = (w - fw) / 2;
    *y = (h - fh) / 2;
}

int scale_into(struct scaler *sc, const AVFrame *src, uint32_t *dst, int32_t stride,
               int32_t pw, int32_t ph)
{
    if (sc->sws == NULL) {
        sc->sws = sws_alloc_context();
        if (sc->sws == NULL)
            return AVERROR(ENOMEM);
        sc->sws->flags = (unsigned)sc->flags;
        sc->sws->threads = 0;                   /* slices on every processor */
    }
    if (sc->out == NULL && (sc->out = av_frame_alloc()) == NULL)
        return AVERROR(ENOMEM);
    /* The window's pixels, described as a frame that owns nothing. */
    AVFrame *out = sc->out;
    out->format = AV_PIX_FMT_BGR0;
    out->width = pw;
    out->height = ph;
    out->data[0] = (uint8_t *)dst;
    out->linesize[0] = stride * 4;
    out->color_range = AVCOL_RANGE_JPEG;
    out->sample_aspect_ratio = (AVRational){ 1, 1 };
    return sws_scale_frame(sc->sws, out, src);
}

/* ------------------------------------------------------------ subtitles */

/* One line, outlined: the text in black at eight places around it, then
 * in white on top - it reads on any picture. */
static void outlined(struct gfx_surface *s, const struct gfx_font *font, int32_t x, int32_t y,
                     const char *text, size_t n, int32_t width)
{
    for (int dy = -width; dy <= width; dy += width)
        for (int dx = -width; dx <= width; dx += width)
            if (dx != 0 || dy != 0)
                gfx_draw_text_n(s, font, x + dx, y + dy, text, n, gfx_rgba(0, 0, 0, 0xE0));
    gfx_draw_text_n(s, font, x, y, text, n, gfx_rgb(0xFF, 0xFF, 0xFF));
}

/* Split `text` into the lines drawn: its own lines, each wrapped at word
 * edges to `width`. Returns the count. */
static int wrap_lines(const struct gfx_font *font, const char *text, int32_t width,
                      const char **starts, size_t *lengths, int max)
{
    int count = 0;
    const char *p = text;
    while (*p != '\0' && count < max) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && count < max) {
            size_t fit = len;
            if (gfx_text_width_n(font, p, len) > width) {
                /* The longest start that fits, cut at a space. */
                size_t lo = 1, hi = len;
                while (lo < hi) {
                    size_t mid = (lo + hi + 1) / 2;
                    if (gfx_text_width_n(font, p, mid) <= width)
                        lo = mid;
                    else
                        hi = mid - 1;
                }
                fit = lo;
                size_t space = fit;
                while (space > 0 && p[space] != ' ')
                    space--;
                if (space > 0)
                    fit = space;
                while (fit < len && (((unsigned char)p[fit] & 0xC0) == 0x80))
                    fit++;                          /* never inside a character */
            }
            starts[count] = p;
            lengths[count++] = fit;
            p += fit;
            len -= fit;
            while (len > 0 && *p == ' ') {
                p++;
                len--;
            }
        }
        p = eol ? eol + 1 : p + len;
    }
    return count;
}

void draw_subtitle(struct gfx_surface *s, struct gfx_rect area, int32_t bottom, const char *text)
{
    /* Big enough to read from the sofa: 28 px from about 600 px high. */
    const struct gfx_font *font = gfx_font_get(GFX_FONT_SANS_BOLD, area.h >= 600 ? 28 : 20);
    int32_t outline = area.h >= 600 ? 2 : 1;
    const char *starts[8];
    size_t lengths[8];
    int lines = wrap_lines(font, text, area.w * 9 / 10, starts, lengths, 8);
    int32_t y = bottom - lines * font->line_height;
    for (int i = 0; i < lines; i++) {
        int32_t w = gfx_text_width_n(font, starts[i], lengths[i]);
        outlined(s, font, area.x + (area.w - w) / 2, y, starts[i], lengths[i], outline);
        y += font->line_height;
    }
}

/* ---------------------------------------------------------------- icons */

/* A convex polygon (points in the unit square, clockwise) filled at
 * (x, y), size x size, with smooth edges (16 samples a pixel). */
static void fill_poly(struct gfx_surface *s, const float *px, const float *py, int n, int32_t x,
                      int32_t y, int32_t size, uint32_t color)
{
    enum { MAX = 48 };
    uint8_t mask[MAX * MAX];
    if (size <= 0 || size > MAX)
        return;
    for (int32_t j = 0; j < size; j++)
        for (int32_t i = 0; i < size; i++) {
            int hits = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    float u = (i + (sx + 0.5f) / 4) / size, v = (j + (sy + 0.5f) / 4) / size;
                    bool in = true;
                    for (int k = 0; k < n && in; k++) {
                        int l = (k + 1) % n;
                        in = (px[l] - px[k]) * (v - py[k]) - (py[l] - py[k]) * (u - px[k]) >= 0;
                    }
                    hits += in;
                }
            mask[j * size + i] = (uint8_t)(hits * 255 / 16);
        }
    gfx_fill_mask(s, x, y, mask, size, size, size, color);
}

void draw_icon(struct gfx_surface *s, enum video_icon icon, int32_t x, int32_t y, int32_t size,
               uint32_t color)
{
    switch (icon) {
    case VIDEO_ICON_PLAY: {
        static const float px[] = { 0.28f, 0.84f, 0.28f }, py[] = { 0.14f, 0.5f, 0.86f };
        fill_poly(s, px, py, 3, x, y, size, color);
        break;
    }
    case VIDEO_ICON_PAUSE:
        gfx_fill_round_rect(s, gfx_rect_make(x + size * 24 / 100, y + size * 16 / 100,
                                             size * 18 / 100, size * 68 / 100), 2, color);
        gfx_fill_round_rect(s, gfx_rect_make(x + size * 58 / 100, y + size * 16 / 100,
                                             size * 18 / 100, size * 68 / 100), 2, color);
        break;
    case VIDEO_ICON_SPEAKER: {
        static const float px[] = { 0.3f, 0.56f, 0.56f, 0.3f }, py[] = { 0.36f, 0.12f, 0.88f, 0.64f };
        gfx_fill_rect(s, gfx_rect_make(x + size / 10, y + size * 36 / 100, size / 5 + 1,
                                       size * 28 / 100), color);
        fill_poly(s, px, py, 4, x, y, size, color);
        break;
    }
    case VIDEO_ICON_FULLSCREEN:
    case VIDEO_ICON_WINDOWED: {
        /* Four corners: pointing out (full screen) or in (back). */
        float a = size * 0.2f, b = size * 0.8f, l = size * 0.22f;
        bool out = icon == VIDEO_ICON_FULLSCREEN;
        float cx[4] = { a, b, a, b }, cy[4] = { a, a, b, b };
        for (int i = 0; i < 4; i++) {
            float sx = (i % 2 == 0) == out ? 1 : -1, sy = (i < 2) == out ? 1 : -1;
            float ox = x + cx[i] + (out ? 0 : -sx * l), oy = y + cy[i] + (out ? 0 : -sy * l);
            gfx_draw_line_smooth(s, ox, oy, ox + sx * l, oy, 2.0f, color);
            gfx_draw_line_smooth(s, ox, oy, ox, oy + sy * l, 2.0f, color);
        }
        break;
    }
    }
}

/* The speaker's waves (as Music draws them): one or two arcs, or a cross. */
void draw_waves(struct gfx_surface *s, struct gfx_rect r, uint32_t color, bool muted,
                unsigned volume)
{
    float cx = r.x + r.w * 0.62f, cy = r.y + r.h * 0.5f;
    if (muted) {
        float d = r.w * 0.12f, x = cx + r.w * 0.14f;
        gfx_draw_line_smooth(s, x - d, cy - d, x + d, cy + d, 2.0f, color);
        gfx_draw_line_smooth(s, x - d, cy + d, x + d, cy - d, 2.0f, color);
        return;
    }
    int waves = volume == 0 ? 0 : volume < 40 ? 1 : 2;
    for (int i = 0; i < waves; i++) {
        float rad = r.w * (0.14f + 0.13f * i);
        float px = cx + rad * 0.5f, py = cy - rad * 0.866f;
        static const float c[4] = { 0.5f, 0.92f, 0.92f, 0.5f };
        static const float sn[4] = { -0.866f, -0.38f, 0.38f, 0.866f };
        for (int k = 1; k < 4; k++) {
            float qx = cx + rad * c[k], qy = cy + rad * sn[k];
            gfx_draw_line_smooth(s, px, py, qx, qy, 1.8f, color);
            px = qx;
            py = qy;
        }
    }
}
