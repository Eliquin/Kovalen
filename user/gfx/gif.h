/*
 * gif.h - playing animated GIFs.
 *
 * gfx_image_decode() gives the first frame of a GIF like any picture.
 * To play an animation, open it as a gfx_gif and ask for one frame after
 * the other; each call draws the next frame onto `canvas` (the frames of
 * a GIF are usually small rectangles drawn over what was there) and says
 * how long to show it:
 *
 *     struct gfx_gif gif;
 *     if (gfx_gif_open(&gif, data, size, NULL) == 0) {
 *         uint32_t delay;
 *         while (playing && gfx_gif_next(&gif, &delay) >= 0) {
 *             show(&gif.canvas);
 *             sleep(delay);
 *         }
 *         gfx_gif_close(&gif);
 *     }
 *
 * After the last frame it starts again at the first (returning 1 for
 * that frame), as GIFs loop; gif.loop_count says how often the file
 * wants that (0 = forever). The data must stay in memory while open:
 * frames are decoded from it as they are needed, so a long animation
 * costs only its file and two canvases of memory, never all its frames.
 *
 * DISPOSAL - what happens to a frame's rectangle before the next one:
 * 0/1 it stays, 2 it is cleared (to transparent, as browsers do), 3 it
 * goes back to what was there before the frame.
 */
#ifndef GFX_GIF_H
#define GFX_GIF_H

#include "gfx/image.h"

struct gfx_gif {
    /* Public, read only. */
    struct gfx_surface canvas;      /* the current frame, composed          */
    int32_t  width, height;
    uint32_t frame_count;           /* frames in the file                   */
    uint32_t frame;                 /* the one on the canvas (0 = first)    */
    uint32_t loop_count;            /* 0 = forever                          */
    bool     partial;               /* some frame was damaged               */

    /* Private. */
    const uint8_t *data;
    size_t   size;
    size_t   first;                 /* where the first block after the
                                       header and global palette is         */
    size_t   pos;                   /* the next block                       */
    uint32_t global[256];
    uint32_t global_count;
    uint8_t *indexes;               /* one frame's palette indexes          */
    uint32_t *saved;                /* the canvas before a disposal-3 frame
                                       (only saved_rect of it is kept)      */
    struct gfx_rect saved_rect;     /* the part of the canvas it drew on    */
    struct gfx_rect last;           /* the last frame's rectangle...        */
    int      last_disposal;         /* ...and what to do with it            */
    const struct gfx_decode_options *options;
};

/* Open the GIF in data[0..size) (which must stay valid until close).
 * Draws nothing yet: call gfx_gif_next for the first frame. 0 or a
 * GFX_IMAGE_* error. */
int  gfx_gif_open(struct gfx_gif *g, const void *data, size_t size,
                  const struct gfx_decode_options *options);

/* Draw the next frame on the canvas; *delay_ms is how long to show it
 * (at least 20 ms; files asking for less get 100 ms, as in browsers).
 * 0, 1 if this was the first frame again (the animation looped), or a
 * negative error if no frame at all can be drawn. */
int  gfx_gif_next(struct gfx_gif *g, uint32_t *delay_ms);

/* Back to before the first frame (the canvas is cleared). */
void gfx_gif_rewind(struct gfx_gif *g);

void gfx_gif_close(struct gfx_gif *g);

#endif
