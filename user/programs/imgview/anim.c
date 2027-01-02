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
 *
 * THE LOAD IS OFF THE WINDOW'S THREAD (audit 18 M4, K1883): reading up to
 * 16 MB (from a slow stick, seconds), checking the header and drawing the
 * first frame happen on a thread of their own; the window keeps answering
 * and takes the result at its next tick. Moving away (anim_stop) never
 * waits for that thread: the load is left to it, and it frees what it
 * read when it sees nobody wants it (a reference count of two: the
 * window's and the thread's). The frames themselves are still decoded
 * here, in the window's process, past the helpers' crash wall - the GIF
 * player is fuzzed (tools/fuzz/images), and playing inside a helper is
 * debt K1884.
 */
#include "photos.h"

static uint32_t loops_done;

struct anim_load {
    mutex_t  lock;
    int      refs;                  /* the window's and the thread's       */
    bool     done, ok;
    char     path[FILE_PATH_MAX];
    uint8_t *data;                  /* ok: the file (memory_unmap)         */
    size_t   size;
    struct gfx_gif gif;             /* ok: open, the first frame drawn     */
    uint32_t delay;
};

/* Drop one reference; the last frees what the load still holds. */
static void load_release(struct anim_load *l)
{
    mutex_lock(&l->lock);
    bool last = --l->refs == 0;
    mutex_unlock(&l->lock);
    if (!last)
        return;
    if (l->ok) {
        gfx_gif_close(&l->gif);
        memory_unmap(l->data);
    }
    free(l);
}

static int load_thread(void *argument)
{
    struct anim_load *l = argument;
    bool ok = false;
    struct file_info st;
    uint8_t *data = NULL;
    size_t size = 0;
    if (file_stat(l->path, &st) == 0 && st.size <= ANIM_MAX_FILE &&
        gfx_file_read_all(l->path, ANIM_MAX_FILE, &data, &size) == 0) {
        struct gfx_image_info info;
        if (gfx_image_info(data, size, &info) == GFX_IMAGE_OK && info.format == GFX_FORMAT_GIF &&
            info.frame_count >= 2 &&
            (uint64_t)info.width * (uint64_t)info.height <= ANIM_MAX_PIXELS &&
            gfx_gif_open(&l->gif, data, size, NULL) == GFX_IMAGE_OK) {
            if (gfx_gif_next(&l->gif, &l->delay) >= 0)
                ok = true;
            else
                gfx_gif_close(&l->gif);
        }
        if (!ok)
            memory_unmap(data);
    }
    mutex_lock(&l->lock);
    if (ok) {
        l->data = data;
        l->size = size;
    }
    l->ok = ok;
    l->done = true;
    mutex_unlock(&l->lock);
    load_release(l);
    return 0;
}

bool anim_start(struct anim *a, int index, const char *path)
{
    anim_stop(a);
    struct anim_load *l = calloc(1, sizeof *l);
    if (l == NULL || strlen(path) >= sizeof l->path) {
        free(l);
        return false;
    }
    strlcpy(l->path, path, sizeof l->path);
    l->refs = 2;
    thread_t thread;
    if (thread_create(&thread, load_thread, l) < 0) {
        free(l);
        return false;                   /* shown still, with its first frame */
    }
    thread_detach(thread);
    a->loading = l;
    a->index = index;
    return true;
}

void anim_stop(struct anim *a)
{
    if (a->active) {
        gfx_gif_close(&a->gif);
        memory_unmap(a->data);
    }
    if (a->loading != NULL)
        load_release(a->loading);       /* the thread frees it when done */
    memset(a, 0, sizeof *a);
    a->index = -1;
}

/* The load's thread has finished: take the animation, or give up (shown
 * still). true when it starts playing. */
static bool take_load(struct anim *a, uint64_t now)
{
    struct anim_load *l = a->loading;
    mutex_lock(&l->lock);
    bool done = l->done;
    mutex_unlock(&l->lock);
    if (!done)
        return false;
    a->loading = NULL;
    bool ok = l->ok;
    if (ok) {
        a->gif = l->gif;
        a->data = l->data;
        a->size = l->size;
        a->active = true;
        a->paused = false;
        a->next_ms = now + l->delay;
        loops_done = 0;
        l->ok = false;                  /* it is the animation's now */
    }
    load_release(l);
    return ok;
}

bool anim_loading(const struct anim *a)
{
    return a->loading != NULL;
}

bool anim_tick(struct anim *a, uint64_t now)
{
    if (a->loading != NULL)
        return take_load(a, now);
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
    if (a->loading != NULL)
        return 20;                      /* look again soon for the load */
    if (!a->active || a->paused)
        return TIMEOUT_FOREVER;
    return a->next_ms > now ? a->next_ms - now : 0;
}
