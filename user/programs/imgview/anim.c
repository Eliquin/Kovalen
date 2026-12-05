/*
 * anim.c - playing an animated GIF.
 *
 * The helper decodes the first frame like any picture (with mipmaps, so
 * it zooms and shrinks well). When the picture has more frames, the
 * window plays it itself with the gfx library's GIF player: it keeps the
 * file in memory and decodes one frame at a time onto a canvas, when the
 * frame is due. That costs only the file and two canvases of memory,
 * whatever the number of frames, and a frame is quick to decode.
 *
 * Only GIFs that are cheap enough are played (a file of at most 16 MB, a
 * canvas of at most 4 megapixels): a bigger one would make the window
 * stutter, so it is shown still, with its first frame.
 *
 * Timing follows the file: each frame's own delay (the library turns the
 * very short ones into 100 ms, as browsers do), looping as often as the
 * file says (0 = forever), then stopping on the last frame.
 */
#include "photos.h"

static uint32_t loops_done;

bool anim_start(struct anim *a, int index, const char *path)
{
    anim_stop(a);
    struct file_info st;
    if (file_stat(path, &st) < 0 || st.size > ANIM_MAX_FILE)
        return false;
    uint8_t *data;
    size_t size;
    if (gfx_file_read_all(path, ANIM_MAX_FILE, &data, &size) < 0)
        return false;
    struct gfx_image_info info;
    if (gfx_image_info(data, size, &info) != GFX_IMAGE_OK || info.format != GFX_FORMAT_GIF ||
        info.frame_count < 2 ||
        (uint64_t)info.width * (uint64_t)info.height > ANIM_MAX_PIXELS) {
        memory_unmap(data);
        return false;
    }
    if (gfx_gif_open(&a->gif, data, size, NULL) != GFX_IMAGE_OK) {
        memory_unmap(data);
        return false;
    }
    uint32_t delay;
    if (gfx_gif_next(&a->gif, &delay) < 0) {
        gfx_gif_close(&a->gif);
        memory_unmap(data);
        return false;
    }
    a->data = data;
    a->size = size;
    a->active = true;
    a->paused = false;
    a->index = index;
    a->next_ms = uptime_ms() + delay;
    loops_done = 0;
    return true;
}

void anim_stop(struct anim *a)
{
    if (a->active) {
        gfx_gif_close(&a->gif);
        memory_unmap(a->data);
    }
    memset(a, 0, sizeof *a);
    a->index = -1;
}

bool anim_tick(struct anim *a, uint64_t now)
{
    if (!a->active || a->paused || now < a->next_ms)
        return false;
    /* Stop on the last frame once the file's loops are done. */
    if (a->gif.loop_count != 0 && a->gif.frame + 1 >= a->gif.frame_count &&
        loops_done >= a->gif.loop_count) {
        a->paused = true;
        return false;
    }
    uint32_t delay = 100;
    int r = gfx_gif_next(&a->gif, &delay);
    if (r < 0) {
        a->paused = true;               /* a broken frame: stay on the last */
        return false;
    }
    if (r == 1)
        loops_done++;
    /* Late (the window was busy)? Don't try to catch up in a burst. */
    a->next_ms = (now > a->next_ms + 200 ? now : a->next_ms) + delay;
    return true;
}

uint64_t anim_wait(const struct anim *a, uint64_t now)
{
    if (!a->active || a->paused)
        return TIMEOUT_FOREVER;
    return a->next_ms > now ? a->next_ms - now : 0;
}
