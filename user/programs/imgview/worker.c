/*
 * worker.c - `imgview --worker NAME`: the helper process that decodes.
 *
 * WHY A SEPARATE PROCESS
 * A Kovalen program has one thread. Decoding a 12-megapixel JPEG takes a
 * good part of a second on real hardware and several seconds in an
 * emulator; if the window decoded it, it would not redraw, answer keys
 * or move for that long. So the window starts helpers (two: one for the
 * pictures themselves, one for thumbnails and previews) and keeps
 * answering the user while they work - on other processors, when there
 * are several. A helper is also a safety wall: a file that made a
 * decoder crash would only end the helper (the window shows "can't be
 * shown" and starts a new one).
 *
 * THE CONVERSATION (all messages are small, see photos.h)
 *   1. The helper finds the window's port by the name it was given and
 *      sends HELLO with a port of its own attached.
 *   2. The window sends REQUEST: a path, and "whole picture" or "at most
 *      w x h" (a thumbnail).
 *   3. The helper reads the file and answers SIZE: how big the result
 *      will be, and how many memory blocks it needs - or an error.
 *   4. The window makes those blocks (shared memory: the window decides
 *      how much it can spare, and knows every size, so nothing the helper
 *      writes can make it read out of bounds) and sends them, one BLOCK
 *      message each. Or CANCEL: no longer wanted.
 *   5. The helper decodes straight into the blocks (the mipmaps too),
 *      sending PROGRESS now and then, and DONE at the end.
 * A CANCEL at any time makes the helper stop at the next chance (the
 * decoders call back every few rows) and answer DONE (cancelled).
 *
 * The helper ends when the window does (its port hangs up).
 */
#include "photos.h"

static int parent_port = -1, my_port = -1;
static uint32_t job_id;
static bool cancelled;
static uint64_t last_progress_ms;

/* ---------------------------------------------------------------- layout -- */

bool layout_make(int32_t w, int32_t h, bool mipmaps, struct layout *out)
{
    memset(out, 0, sizeof *out);
    if (w < 1 || h < 1 || (uint64_t)w * (uint64_t)h > GFX_IMAGE_MAX_PIXELS ||
        w > GFX_IMAGE_MAX_SIDE || h > GFX_IMAGE_MAX_SIDE)
        return false;
    int n = 0;
    out->level[n].width = w;
    out->level[n].height = h;
    n++;
    /* Halves down to about 32 pixels: smaller than that is never shown. */
    while (mipmaps && n < PICTURE_LEVELS && (out->level[n - 1].width > 32 ||
                                             out->level[n - 1].height > 32) &&
           out->level[n - 1].width > 1 && out->level[n - 1].height > 1) {
        out->level[n].width = (out->level[n - 1].width + 1) / 2;
        out->level[n].height = (out->level[n - 1].height + 1) / 2;
        n++;
    }
    out->level_count = n;
    uint64_t level0 = (uint64_t)w * (uint64_t)h * 4, rest = 0;
    for (int l = 1; l < n; l++)
        rest += (uint64_t)out->level[l].width * (uint64_t)out->level[l].height * 4;
    /* Block 0: header page, small levels, and level 0 when it all fits. */
    uint64_t at = RESULT_HEADER_BYTES;
    for (int l = 1; l < n; l++) {
        out->level[l].block = 0;
        out->level[l].offset = at;
        at += (uint64_t)out->level[l].width * (uint64_t)out->level[l].height * 4;
    }
    if (at + level0 <= LAYOUT_BAND_BYTES) {
        out->level[0].block = 0;
        out->level[0].offset = at;
        at += level0;
        out->block_count = 1;
        out->block_bytes[0] = at;
    } else {
        /* Level 0 in bands of rows, one block each. */
        uint64_t row = (uint64_t)w * 4;
        int32_t band = (int32_t)(LAYOUT_BAND_BYTES / row);
        int32_t bands = (h + band - 1) / band;
        if (bands + 1 > LAYOUT_MAX_BLOCKS)
            return false;
        out->block_bytes[0] = at;
        out->level[0].block = 1;
        out->level[0].offset = 0;
        out->level[0].band_rows = band;
        for (int32_t b = 0; b < bands; b++) {
            int32_t rows = h - b * band < band ? h - b * band : band;
            out->block_bytes[1 + b] = (uint64_t)rows * row;
        }
        out->block_count = 1 + bands;
    }
    out->total = 0;
    for (int b = 0; b < out->block_count; b++)
        out->total += out->block_bytes[b];
    (void)rest;
    return true;
}

uint32_t *layout_row(const struct layout *lay, void *const *blocks, int l, int32_t y)
{
    const struct layout_level *lv = &lay->level[l];
    uint64_t row = (uint64_t)lv->width * 4;
    if (lv->band_rows > 0) {
        int32_t b = y / lv->band_rows;
        return (uint32_t *)((uint8_t *)blocks[lv->block + b] +
                            (uint64_t)(y - b * lv->band_rows) * row);
    }
    return (uint32_t *)((uint8_t *)blocks[lv->block] + lv->offset + (uint64_t)y * row);
}

/* --------------------------------------------------------------- messages -- */

static void send_size(int32_t status, const struct gfx_image_info *info, int32_t out_w,
                      int32_t out_h, uint32_t blocks)
{
    struct msg_size m = { .kind = MSG_SIZE, .id = job_id, .status = status,
                          .out_w = out_w, .out_h = out_h, .blocks = blocks };
    if (info != NULL) {
        m.format = info->format;
        m.width = info->width;
        m.height = info->height;
    }
    port_send(parent_port, &m, sizeof m, NO_HANDLE, 0);
}

static void send_done(int32_t status)
{
    struct msg_done m = { .kind = MSG_DONE, .id = job_id, .status = status };
    port_send(parent_port, &m, sizeof m, NO_HANDLE, 0);
}

/* Look at waiting messages without blocking: a CANCEL for this job sets
 * `cancelled` (others are dropped: the window sends nothing else while a
 * job runs). */
static void check_cancel(void)
{
    uint8_t buffer[PORT_MESSAGE_MAX];
    struct port_message_info info;
    while (port_receive(my_port, buffer, sizeof buffer, &info, 0) >= 4) {
        if (info.handle != NO_HANDLE)
            handle_close(info.handle);
        const struct msg_block *m = (const void *)buffer;
        if (info.size >= 8 && m->kind == MSG_CANCEL && m->id == job_id)
            cancelled = true;
    }
}

static bool on_progress(void *context, uint32_t permille)
{
    (void)context;
    check_cancel();
    uint64_t now = uptime_ms();
    if (!cancelled && now - last_progress_ms >= 120) {
        last_progress_ms = now;
        struct msg_progress m = { .kind = MSG_PROGRESS, .id = job_id, .permille = permille };
        port_send(parent_port, &m, sizeof m, NO_HANDLE, 0);
    }
    return !cancelled;
}

/*
 * Wait for the `count` blocks of this job and map them. false if the job
 * was cancelled instead (or something is wrong); mapped blocks are then
 * unmapped again.
 */
static bool receive_blocks(void **blocks, int count)
{
    int got = 0;
    for (int i = 0; i < count; i++)
        blocks[i] = NULL;
    while (got < count) {
        uint8_t buffer[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long n = port_receive(my_port, buffer, sizeof buffer, &info, 30000);
        if (n < 8)
            break;                          /* the window gave up on us */
        const struct msg_block *m = (const void *)buffer;
        if (m->kind == MSG_CANCEL && m->id == job_id) {
            if (info.handle != NO_HANDLE)
                handle_close(info.handle);
            cancelled = true;
            break;
        }
        if (m->kind != MSG_BLOCK || m->id != job_id || n < (long)sizeof *m ||
            m->index >= (uint32_t)count || blocks[m->index] != NULL ||
            info.handle == NO_HANDLE) {
            if (info.handle != NO_HANDLE)
                handle_close(info.handle);
            continue;
        }
        int err;
        blocks[m->index] = shm_map(info.handle, MAP_READ | MAP_WRITE, &err);
        handle_close(info.handle);
        if (blocks[m->index] == NULL)
            break;
        got++;
    }
    if (got == count)
        return true;
    for (int i = 0; i < count; i++)
        if (blocks[i] != NULL)
            memory_unmap(blocks[i]);
    return false;
}

/* ------------------------------------------------------------- decoding -- */

/* The decoder writes level 0 straight into the shared block when level 0
 * is one piece of memory. */
struct direct {
    uint32_t *pixels;
    size_t    bytes;
    bool      used;
};

static void *direct_pixels(void *context, size_t bytes)
{
    struct direct *d = context;
    if (d->used || bytes != d->bytes)
        return NULL;
    d->used = true;
    return d->pixels;
}

/* dst level = src level halved: each pixel the mean of 2 x 2 (fewer at
 * an odd edge), rounded. Rows come from the layout (bands or not). */
static void make_half(const struct layout *lay, void *const *blocks, int l)
{
    const struct layout_level *s = &lay->level[l - 1], *d = &lay->level[l];
    for (int32_t y = 0; y < d->height; y++) {
        const uint32_t *a = layout_row(lay, blocks, l - 1, 2 * y);
        const uint32_t *b = 2 * y + 1 < s->height ? layout_row(lay, blocks, l - 1, 2 * y + 1) : a;
        uint32_t *out = layout_row(lay, blocks, l, y);
        for (int32_t x = 0; x < d->width; x++) {
            int32_t x0 = 2 * x, x1 = 2 * x + 1 < s->width ? 2 * x + 1 : 2 * x;
            uint32_t p[4] = { a[x0], a[x1], b[x0], b[x1] };
            uint32_t rb = 0x00020002u, ag = 0x00020002u;   /* rounding: +2 */
            for (int i = 0; i < 4; i++) {
                rb += p[i] & 0x00FF00FFu;
                ag += (p[i] >> 8) & 0x00FF00FFu;
            }
            out[x] = ((rb >> 2) & 0x00FF00FFu) | ((ag << 6) & 0xFF00FF00u);
        }
        if ((y & 127) == 127)
            check_cancel();
        if (cancelled)
            return;
    }
}

static bool level_has_alpha(const struct layout *lay, void *const *blocks, int l)
{
    for (int32_t y = 0; y < lay->level[l].height; y++) {
        const uint32_t *row = layout_row(lay, blocks, l, y);
        uint32_t all = 0xFFFFFFFFu;
        for (int32_t x = 0; x < lay->level[l].width; x++)
            all &= row[x];
        if ((all >> 24) != 0xFF)
            return true;
    }
    return false;
}

static void write_header(void *block0, const struct gfx_image_info *info,
                         const struct gfx_exif *exif, const struct file_info *st, bool alpha)
{
    struct result_header *h = block0;
    h->magic = RESULT_MAGIC;
    h->id = job_id;
    h->info = *info;
    if (exif != NULL)
        h->exif = *exif;
    h->file_size = st->size;
    h->modified = st->modified;
    h->has_alpha = alpha;
}

static int32_t read_file(const char *path, uint8_t **data, size_t *size, struct file_info *st)
{
    int err = file_stat(path, st);
    if (err < 0)
        return STATUS_FILE_ERROR(err);
    if (st->type == FILE_TYPE_DIR)
        return STATUS_FILE_ERROR(-EISDIR);
    err = gfx_file_read_all(path, 256u << 20, data, size);
    return err < 0 ? STATUS_FILE_ERROR(err) : 0;
}

/* A whole picture: level 0 decoded into its block(s), then the mipmaps. */
static void job_full(const uint8_t *data, size_t size, const struct file_info *st)
{
    struct gfx_image_info info;
    int r = gfx_image_info(data, size, &info);
    struct layout lay;
    if (r == GFX_IMAGE_OK && !layout_make(info.width, info.height, true, &lay))
        r = GFX_IMAGE_TOO_LARGE;
    if (r != GFX_IMAGE_OK) {
        send_size(r, &info, 0, 0, 0);
        return;
    }
    send_size(0, &info, info.width, info.height, (uint32_t)lay.block_count);
    void *blocks[LAYOUT_MAX_BLOCKS];
    if (!receive_blocks(blocks, lay.block_count)) {
        send_done(GFX_IMAGE_CANCELLED);
        return;
    }
    struct gfx_decode_options o;
    memset(&o, 0, sizeof o);
    o.progress = on_progress;
    bool contiguous = lay.level[0].band_rows == 0 || lay.block_count == 2;
    struct direct direct = {
        .pixels = layout_row(&lay, blocks, 0, 0),
        .bytes = (size_t)info.width * (size_t)info.height * 4,
    };
    if (contiguous) {
        o.alloc_pixels = direct_pixels;
        o.alloc_context = &direct;
    }
    struct gfx_surface out;
    struct gfx_image_info got;
    r = gfx_image_decode(data, size, &o, &out, &got);
    if (r == GFX_IMAGE_OK && (out.width != info.width || out.height != info.height))
        r = GFX_IMAGE_CORRUPT;
    if (r == GFX_IMAGE_OK && !contiguous) {
        for (int32_t y = 0; y < out.height; y++)
            memcpy(layout_row(&lay, blocks, 0, y), out.pixels + (size_t)y * out.stride,
                   (size_t)out.width * 4);
    }
    if (!contiguous && out.pixels != NULL)
        gfx_image_free(&out);
    for (int l = 1; r == GFX_IMAGE_OK && l < lay.level_count && !cancelled; l++)
        make_half(&lay, blocks, l);
    if (cancelled)
        r = GFX_IMAGE_CANCELLED;
    if (r == GFX_IMAGE_OK) {
        struct gfx_exif exif;
        if (!gfx_image_exif(data, size, &exif))
            memset(&exif, 0, sizeof exif);
        bool alpha = level_has_alpha(&lay, blocks, lay.level_count > 1 ? 1 : 0);
        write_header(blocks[0], &got, &exif, st, alpha);
    }
    for (int b = 0; b < lay.block_count; b++)
        memory_unmap(blocks[b]);
    send_done(r);
}

/* The camera's own small JPEG inside the photo's EXIF (audit 18 M7):
 * used for a thumbnail when it is at least as big as the thumbnail wants
 * and has the photo's shape (some cameras pad a 3:2 photo into a 4:3
 * preview with black bars: those are not used). It is turned by the
 * photo's orientation, as it carries none of its own. 1 when *thumb
 * holds the thumbnail, 0 to decode the photo itself. */
static int embedded_thumbnail(const uint8_t *data, size_t size, int32_t max_w, int32_t max_h,
                              const struct gfx_decode_options *o, struct gfx_surface *thumb,
                              struct gfx_image_info *info)
{
    const uint8_t *small;
    size_t small_size;
    struct gfx_image_info small_info;
    if (gfx_image_info(data, size, info) != GFX_IMAGE_OK ||
        !gfx_image_exif_thumbnail(data, size, &small, &small_size) ||
        gfx_image_info(small, small_size, &small_info) != GFX_IMAGE_OK)
        return 0;
    /* Its stored shape against the photo's stored shape, within 2 %. */
    int64_t sw = small_info.stored_width, sh = small_info.stored_height;
    int64_t pw = info->stored_width, ph = info->stored_height;
    int64_t skew = sw * ph - sh * pw;
    if (sw <= 0 || sh <= 0 || pw <= 0 || ph <= 0 || (skew < 0 ? -skew : skew) * 50 > sw * ph)
        return 0;
    /* Big enough: the thumbnail fitted into max_w x max_h from the photo. */
    int64_t w = info->width, h = info->height, tw = w, th = h;
    if (tw > max_w) { th = th * max_w / tw; tw = max_w; }
    if (th > max_h) { tw = tw * max_h / th; th = max_h; }
    bool turned = info->orientation >= 5 && info->orientation <= 8;
    int64_t have_w = turned ? sh : sw, have_h = turned ? sw : sh;
    if (have_w < tw || have_h < th)
        return 0;
    struct gfx_surface plain;
    struct gfx_image_info got;
    if (gfx_image_thumbnail_with(small, small_size, (int32_t)(turned ? th : tw),
                                 (int32_t)(turned ? tw : th), o, &plain, &got) != GFX_IMAGE_OK)
        return 0;
    if (info->orientation <= 1 || info->orientation > 8) {
        *thumb = plain;
    } else {
        int32_t ow = turned ? plain.height : plain.width;
        int32_t oh = turned ? plain.width : plain.height;
        /* gfx_pixels_alloc, as the decoders use: gfx_image_free frees it. */
        uint32_t *pixels = gfx_pixels_alloc((size_t)ow * (size_t)oh * 4);
        if (pixels == NULL || !gfx_surface_init(thumb, pixels, ow, oh, ow)) {
            if (pixels != NULL)
                gfx_pixels_free(pixels);
            gfx_image_free(&plain);
            return 0;
        }
        gfx_image_orient(thumb, &plain, info->orientation);
        gfx_image_free(&plain);
    }
    return 1;
}

/* A thumbnail or preview: decoded small first (fast for JPEG), then
 * copied into the one block. */
static void job_scaled(const uint8_t *data, size_t size, const struct file_info *st,
                       int32_t max_w, int32_t max_h)
{
    struct gfx_surface thumb;
    struct gfx_image_info info;
    memset(&info, 0, sizeof info);
    memset(&thumb, 0, sizeof thumb);
    /* With the progress function, so a CANCEL stops a slow decode (a big
     * progressive JPEG, a hostile file) instead of waiting it out; the
     * thumbnail's own memory limit applies (gfx/image.h). */
    struct gfx_decode_options o;
    memset(&o, 0, sizeof o);
    o.progress = on_progress;
    int r = GFX_IMAGE_OK;
    if (!embedded_thumbnail(data, size, max_w, max_h, &o, &thumb, &info))
        r = gfx_image_thumbnail_with(data, size, max_w, max_h, &o, &thumb, &info);
    check_cancel();
    if (r == GFX_IMAGE_OK && cancelled)
        r = GFX_IMAGE_CANCELLED;
    struct layout lay;
    if (r == GFX_IMAGE_OK && !layout_make(thumb.width, thumb.height, false, &lay))
        r = GFX_IMAGE_TOO_LARGE;
    if (r != GFX_IMAGE_OK) {
        if (thumb.pixels != NULL)
            gfx_image_free(&thumb);
        send_size(r, &info, 0, 0, 0);
        return;
    }
    send_size(0, &info, thumb.width, thumb.height, (uint32_t)lay.block_count);
    void *blocks[LAYOUT_MAX_BLOCKS];
    if (!receive_blocks(blocks, lay.block_count)) {
        gfx_image_free(&thumb);
        send_done(GFX_IMAGE_CANCELLED);
        return;
    }
    for (int32_t y = 0; y < thumb.height; y++)
        memcpy(layout_row(&lay, blocks, 0, y), thumb.pixels + (size_t)y * thumb.stride,
               (size_t)thumb.width * 4);
    bool alpha = level_has_alpha(&lay, blocks, 0);
    write_header(blocks[0], &info, NULL, st, alpha);
    gfx_image_free(&thumb);
    for (int b = 0; b < lay.block_count; b++)
        memory_unmap(blocks[b]);
    send_done(GFX_IMAGE_OK);
}

static void handle_request(const struct msg_request *req, int attached)
{
    char path[FILE_PATH_MAX];
    if (attached != NO_HANDLE) {
        /* A long path comes in a page of its own. */
        int err;
        char *page = shm_map(attached, MAP_READ, &err);
        handle_close(attached);
        if (page == NULL) {
            send_size(STATUS_FILE_ERROR(-ENOMEM), NULL, 0, 0, 0);
            return;
        }
        memcpy(path, page, sizeof path);
        memory_unmap(page);
    } else {
        memcpy(path, req->path, REQUEST_PATH_MAX);
        path[REQUEST_PATH_MAX - 1] = '\0';
    }
    path[sizeof path - 1] = '\0';
    uint8_t *data = NULL;
    size_t size = 0;
    struct file_info st;
    int32_t status = read_file(path, &data, &size, &st);
    check_cancel();
    if (status == 0 && cancelled)
        status = GFX_IMAGE_CANCELLED;
    if (status != 0) {
        if (data != NULL)
            memory_unmap(data);
        send_size(status, NULL, 0, 0, 0);
        return;
    }
    if (req->request == REQUEST_SCALED)
        job_scaled(data, size, &st, req->max_w, req->max_h);
    else
        job_full(data, size, &st);
    memory_unmap(data);
}

int worker_main(const char *port_name)
{
    parent_port = port_lookup(port_name);
    if (parent_port < 0)
        return 1;
    my_port = port_create();
    if (my_port < 0)
        return 1;
    uint32_t hello[2] = { MSG_HELLO, 0 };
    if (port_send(parent_port, hello, sizeof hello, my_port, RIGHT_SEND) < 0)
        return 1;
    for (;;) {
        struct handle_wait w[2] = {
            { .handle = my_port, .wanted = HANDLE_READABLE },
            { .handle = parent_port, .wanted = 0 },
        };
        long n = handle_wait(w, 2, TIMEOUT_FOREVER);
        if (n < 0 || (w[1].ready & (HANDLE_HUNG_UP | HANDLE_INVALID)))
            return 0;                       /* the window is gone */
        if (!(w[0].ready & HANDLE_READABLE))
            continue;
        uint8_t buffer[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long got = port_receive(my_port, buffer, sizeof buffer, &info, 0);
        if (got < 8)
            continue;
        const struct msg_request *req = (const void *)buffer;
        if (req->kind != MSG_REQUEST || got < (long)sizeof *req) {
            if (info.handle != NO_HANDLE)
                handle_close(info.handle);
            continue;                       /* a stale CANCEL, or junk */
        }
        job_id = req->id;
        cancelled = false;
        last_progress_ms = uptime_ms();
        handle_request(req, info.handle);
    }
}
