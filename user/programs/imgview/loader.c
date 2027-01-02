/*
 * loader.c - the window's side of the helpers, and the picture cache.
 *
 * TWO HELPERS (worker.c), each a process:
 *   0 "pictures"  - whole pictures: the one shown, then its neighbours
 *                   (preloading, so the next arrow press is instant);
 *   1 "small"     - thumbnails for the filmstrip and the grid, and a
 *                   quick PREVIEW of the shown photo (a JPEG decodes at
 *                   1/8 size about eight times faster), shown blurred
 *                   until the real one is ready.
 * Each does one job at a time. Messages come into one port of ours and
 * are told apart by the sender's process id; anything from a process
 * that isn't one of our helpers is ignored.
 *
 * MEMORY
 * Decoded pictures are big (a 12-megapixel photo is 48 MB, plus 16 MB of
 * mipmaps), so the cache has a budget: a third of the free memory at the
 * start, at most 192 MB. cache_plan() lists what to keep around the
 * shown picture, nearest first, while it fits: the shown one, the next,
 * the previous, the one after next, the one before previous. A picture
 * outside that list is kept as long as there is room and thrown away,
 * farthest first, when the budget needs it. The shown picture is always
 * loaded, even over the budget (alone).
 *
 * WHEN THINGS GO WRONG
 *   - a helper that dies (crashed on a file) is noticed through its port
 *     hanging up and through wait_child; its job fails with "the decoder
 *     stopped on this file" (never retried), and a new helper starts when
 *     there is work;
 *   - a job no longer wanted is CANCELled; a helper that doesn't stop
 *     within a second and a half is killed and replaced;
 *   - a job that is still wanted has a deadline too (audit 18 M3, K1882),
 *     from the file's size and, once the helper said it, the picture's
 *     pixels (job_deadline): a picture that makes a decoder spin, or a
 *     huge one on a slow stick, fails with "it took too long" and its
 *     helper is replaced, so it can't hold up every other picture and
 *     thumbnail; the window wakes only when a deadline is due;
 *   - if no helper can be started at all, the shown picture is decoded
 *     here, in the window's process (it freezes for that long, but works).
 */
#include "photos.h"

#define WORKER_PICTURES 0
#define WORKER_SMALL    1
#define WORKERS         2

#define CANCEL_PATIENCE_MS 1500
#define STATUS_CRASHED     (-100)
#define STATUS_NO_HELPER   (-101)
#define STATUS_NO_ROOM     (-102)      /* a neighbour skipped: no memory left */
#define STATUS_TOO_SLOW    (-103)      /* past its deadline: helper replaced  */

/* A job's deadline: 20 s, plus 1 ms per 8 KB of the file (256 MB: 32 s
 * more, a slow stick's read) and 1 ms per 4 000 pixels of the result
 * (64 megapixels: 16 s more), at most 5 minutes. Generous: a real decode
 * on the Legion takes a fraction of this; it is there for a decoder that
 * never ends. */
#define DEADLINE_BASE_MS   20000u
#define DEADLINE_MAX_MS    300000u

int loader_test_deadline_ms;            /* the self-test's: 0, computed   */

enum purpose { FOR_PICTURE, FOR_THUMB, FOR_PREVIEW };

struct job {
    bool     active;
    uint32_t id;
    enum purpose purpose;
    int      index;                 /* folder index                         */
    int      slot;                  /* cache slot (FOR_PICTURE)             */
    bool     cancelled;
    uint64_t cancelled_ms;
    uint64_t started_ms;
    uint64_t file_bytes;            /* the file's size when asked for it    */
    uint64_t deadline_ms;           /* uptime: past it, the job fails       */
    struct layout layout;
    void    *blocks[LAYOUT_MAX_BLOCKS];
    int      block_count;
};

struct worker {
    int64_t  pid;                   /* -1: not running                      */
    int      port;                  /* its port (after HELLO), or -1        */
    struct job job;
};

struct thumb {
    struct gfx_surface surface;     /* pixels malloc'd; NULL = none         */
    uint8_t  state;                 /* enum entry_state                     */
    uint64_t used;
};

static struct {
    char     self[32];              /* our port's published name            */
    int      inbox;
    struct worker worker[WORKERS];
    int      spawns;
    bool     no_helpers;            /* spawning failed: decode here         */
    uint32_t next_id;
    uint64_t clock;                 /* use counter for LRU                  */

    const struct folder *folder;
    int      current;
    int32_t  area_w, area_h;

    struct cache_entry slot[CACHE_SLOTS];
    uint64_t budget, picture_bytes;

    struct thumb *thumbs;           /* one per folder picture               */
    int      thumb_count;
    uint64_t thumb_bytes, thumb_budget;
    int      visible_first, visible_last;

    struct gfx_surface preview;     /* of preview_index (malloc'd pixels)   */
    int      preview_index;
    int      preview_failed_index;
    int      preview_checked_index;     /* wants_preview's answer is for... */
    bool     preview_checked;           /* ...this picture                  */
    int      early_deaths;              /* helpers that died before HELLO   */
    bool     scene;                     /* loader_scene_begin: no helpers,
                                           nothing read, only what the
                                           scene put in                     */
} L;

/* ---------------------------------------------------------- the plan -- */

int cache_plan(int current, int count, bool wrap, uint64_t budget,
               uint64_t (*bytes_of)(void *ctx, int index), void *ctx, int *out, int max)
{
    if (current < 0 || current >= count || max < 1)
        return 0;
    int n = 0;
    uint64_t used = 0;
    static const int order[] = { 0, 1, -1, 2, -2 };
    for (size_t k = 0; k < sizeof order / sizeof order[0] && n < max; k++) {
        int i = nav_step(current, count, order[k], wrap);
        if (i < 0)
            continue;
        bool seen = false;
        for (int j = 0; j < n; j++)
            seen |= out[j] == i;
        if (seen)
            continue;
        uint64_t b = bytes_of(ctx, i);
        if (n > 0 && used + b > budget)
            break;                      /* nearest first: stop at the first miss */
        used += b;
        out[n++] = i;
    }
    return n;
}

/* What picture i will cost: known once a helper said its size; else a
 * guess (a 12-megapixel photo with its mipmaps). */
static uint64_t entry_bytes_guess(void *ctx, int index)
{
    (void)ctx;
    for (int s = 0; s < CACHE_SLOTS; s++)
        if (L.slot[s].index == index && L.slot[s].width > 0) {
            struct layout lay;
            if (layout_make(L.slot[s].width, L.slot[s].height, true, &lay))
                return lay.total;
            return 0;
        }
    return 64ull << 20;
}

static bool wrap_setting(void)
{
    return prefs.wrap;
}

static int plan(int *out, int max)
{
    if (L.folder == NULL)
        return 0;
    return cache_plan(L.current, L.folder->count, wrap_setting(), L.budget, entry_bytes_guess,
                      NULL, out, max);
}

static bool in_plan(int index)
{
    int p[5];
    int n = plan(p, 5);
    for (int i = 0; i < n; i++)
        if (p[i] == index)
            return true;
    return false;
}

/* How far picture i is from the shown one (going round when wrapping). */
static int distance(int i)
{
    int count = L.folder != NULL ? L.folder->count : 0;
    int d = i > L.current ? i - L.current : L.current - i;
    if (wrap_setting() && count > 0 && count - d < d)
        d = count - d;
    return d;
}

/* ------------------------------------------------------------ memory -- */

static void free_blocks(void **blocks, int count)
{
    for (int b = 0; b < count; b++)
        if (blocks[b] != NULL) {
            memory_unmap(blocks[b]);
            blocks[b] = NULL;
        }
}

static void picture_release(struct picture *p)
{
    if (p->blocks != NULL) {
        free_blocks(p->blocks, p->block_count);
        free(p->blocks);
    }
    free(p->row_table);
    memset(p, 0, sizeof *p);
}

static void slot_free(struct cache_entry *e)
{
    if (e->state == ENTRY_READY) {
        L.picture_bytes -= e->picture.bytes;
        picture_release(&e->picture);
    }
    memset(e, 0, sizeof *e);
    e->index = -1;
}

static void thumb_free(struct thumb *t)
{
    if (t->surface.pixels != NULL) {
        L.thumb_bytes -= (uint64_t)t->surface.width * t->surface.height * 4;
        free(t->surface.pixels);
    }
    memset(t, 0, sizeof *t);
}

static void preview_free(void)
{
    free(L.preview.pixels);
    memset(&L.preview, 0, sizeof L.preview);
    L.preview_index = -1;
}

/* Make room for `bytes` more of pictures: drop decoded pictures other
 * than the shown one and `keep`, those outside the plan first, farthest
 * first. true if it fits now. */
static bool make_room(uint64_t bytes, int keep)
{
    while (L.picture_bytes + bytes > L.budget) {
        int victim = -1, worst = -1;
        bool victim_planned = true;
        for (int s = 0; s < CACHE_SLOTS; s++) {
            struct cache_entry *e = &L.slot[s];
            if (e->state != ENTRY_READY || e->index == L.current || e->index == keep)
                continue;
            bool planned = in_plan(e->index);
            int d = distance(e->index);
            if (victim < 0 || (victim_planned && !planned) ||
                (planned == victim_planned && d > worst)) {
                victim = s;
                worst = d;
                victim_planned = planned;
            }
        }
        if (victim < 0)
            return false;
        slot_free(&L.slot[victim]);
    }
    return true;
}

/* A slot for picture `index`: its own, a free one, or the least useful
 * one not being worked on. */
static struct cache_entry *slot_for(int index, bool create)
{
    for (int s = 0; s < CACHE_SLOTS; s++)
        if (L.slot[s].index == index)
            return &L.slot[s];
    if (!create)
        return NULL;
    int best = -1, worst = -1;
    for (int s = 0; s < CACHE_SLOTS; s++) {
        struct cache_entry *e = &L.slot[s];
        if (e->index < 0) {
            best = s;
            break;
        }
        if (e->state == ENTRY_LOADING || e->index == L.current)
            continue;
        int d = distance(e->index) + (in_plan(e->index) ? 0 : 1000);
        if (d > worst) {
            worst = d;
            best = s;
        }
    }
    if (best < 0)
        return NULL;
    slot_free(&L.slot[best]);
    struct cache_entry *e = &L.slot[best];
    e->index = index;
    if (L.folder != NULL)
        folder_path(L.folder, index, e->path, sizeof e->path);
    return e;
}

/* ------------------------------------------------------------ helpers -- */

static void worker_reset(struct worker *w)
{
    if (w->port >= 0)
        handle_close(w->port);
    w->port = -1;
    w->pid = -1;
    if (w->job.active)
        free_blocks(w->job.blocks, w->job.block_count);
    memset(&w->job, 0, sizeof w->job);
}

static bool worker_spawn(struct worker *w)
{
    const char *argv[3] = { "imgview", "--worker", L.self };
    int64_t pid = spawn("imgview", argv, 3);
    if (pid < 0) {
        L.no_helpers = true;
        return false;
    }
    w->pid = pid;
    w->port = -1;
    L.spawns++;
    return true;
}

static void job_fail(struct job *j, int32_t status);

/* The helper is gone (crashed, or we killed it). */
static void worker_lost(struct worker *w, bool crashed)
{
    if (w->job.active && !w->job.cancelled)
        job_fail(&w->job, crashed ? STATUS_CRASHED : GFX_IMAGE_CANCELLED);
    worker_reset(w);
}

static void worker_kill(struct worker *w)
{
    if (w->pid >= 0) {
        kill(w->pid);
        int code;
        wait_child(w->pid, &code);
    }
    worker_lost(w, false);
}

/* Did a helper end? (Collects its exit code too.) */
static bool reap_workers(void)
{
    bool any = false;
    for (int i = 0; i < WORKERS; i++) {
        struct worker *w = &L.worker[i];
        int code;
        if (w->pid >= 0 && w->port >= 0) {
            /* Its port hung up: it is ending (or ended) - collect it. */
            struct handle_wait hw = { .handle = w->port, .wanted = 0 };
            if (handle_wait(&hw, 1, 0) > 0 && (hw.ready & (HANDLE_HUNG_UP | HANDLE_INVALID))) {
                wait_child(w->pid, &code);
                worker_lost(w, true);
                any = true;
                continue;
            }
        }
        if (w->pid >= 0 && wait_child_no_hang(w->pid, &code) == w->pid) {
            /* Helpers that can't even say hello: stop starting them. */
            if (w->port < 0 && ++L.early_deaths >= 3)
                L.no_helpers = true;
            worker_lost(w, true);
            any = true;
        }
    }
    return any;
}

/* When job j must be done by (see DEADLINE_BASE_MS), `pixels` of result
 * (0 while not known). */
static uint64_t job_deadline(const struct job *j, uint64_t pixels)
{
    if (loader_test_deadline_ms > 0)
        return j->started_ms + (uint64_t)loader_test_deadline_ms;
    uint64_t ms = DEADLINE_BASE_MS + j->file_bytes / 8192 + pixels / 4000;
    return j->started_ms + (ms < DEADLINE_MAX_MS ? ms : DEADLINE_MAX_MS);
}

static void send_cancel(struct worker *w)
{
    if (!w->job.active || w->job.cancelled)
        return;
    w->job.cancelled = true;
    w->job.cancelled_ms = uptime_ms();
    struct msg_block m = { .kind = MSG_CANCEL, .id = w->job.id };
    if (w->port >= 0)
        port_send(w->port, &m, sizeof m, NO_HANDLE, 0);
    if (w->job.purpose == FOR_PICTURE) {
        struct cache_entry *e = &L.slot[w->job.slot];
        if (e->index == w->job.index && e->state == ENTRY_LOADING)
            slot_free(e);
    }
}

static bool send_request(struct worker *w, const char *path, enum request_kind kind,
                         int32_t max_w, int32_t max_h)
{
    struct msg_request m;
    memset(&m, 0, sizeof m);
    m.kind = MSG_REQUEST;
    m.id = ++L.next_id;
    m.request = kind;
    m.max_w = max_w;
    m.max_h = max_h;
    int attach = NO_HANDLE;
    if (strlen(path) < REQUEST_PATH_MAX) {
        strlcpy(m.path, path, sizeof m.path);
    } else {
        /* A long path goes in a page of its own. */
        attach = shm_create(FILE_PATH_MAX);
        if (attach < 0)
            return false;
        int err;
        char *page = shm_map(attach, MAP_READ | MAP_WRITE, &err);
        if (page == NULL) {
            handle_close(attach);
            return false;
        }
        strlcpy(page, path, FILE_PATH_MAX);
        memory_unmap(page);
    }
    int r = port_send(w->port, &m, sizeof m, attach, RIGHT_READ);
    if (attach != NO_HANDLE)
        handle_close(attach);
    if (r < 0)
        return false;
    memset(&w->job, 0, sizeof w->job);
    w->job.active = true;
    w->job.id = m.id;
    struct file_info st;
    w->job.file_bytes = file_stat(path, &st) == 0 ? st.size : 0;
    w->job.started_ms = uptime_ms();
    w->job.deadline_ms = job_deadline(&w->job, 0);
    return true;
}

/* -------------------------------------------------------- job results -- */

static void job_fail(struct job *j, int32_t status)
{
    free_blocks(j->blocks, j->block_count);
    if (j->purpose == FOR_PICTURE) {
        struct cache_entry *e = &L.slot[j->slot];
        if (e->index == j->index) {
            if (e->state == ENTRY_READY)
                slot_free(e);
            e->index = j->index;
            e->state = ENTRY_FAILED;
            e->status = status;
        }
    } else if (j->purpose == FOR_THUMB) {
        if (j->index >= 0 && j->index < L.thumb_count) {
            thumb_free(&L.thumbs[j->index]);
            L.thumbs[j->index].state = ENTRY_FAILED;
        }
    } else {
        L.preview_failed_index = j->index;
    }
    j->active = false;
}

#define FIX_BOOL(field) do { uint8_t b_; memcpy(&b_, &(field), 1); (field) = b_ != 0; } while (0)
#define FIX_TEXT(field) ((field)[sizeof (field) - 1] = '\0')

/* Copy and check what the helper wrote in block 0. */
static bool read_header(const struct job *j, struct result_header *h)
{
    memcpy(h, j->blocks[0], sizeof *h);
    if (h->magic != RESULT_MAGIC || h->id != j->id)
        return false;
    FIX_BOOL(h->info.has_alpha);
    FIX_BOOL(h->info.palette);
    FIX_BOOL(h->info.interlaced);
    FIX_BOOL(h->info.progressive);
    FIX_BOOL(h->info.partial);
    FIX_BOOL(h->exif.present);
    FIX_BOOL(h->exif.has_gps);
    FIX_BOOL(h->exif.has_altitude);
    FIX_TEXT(h->info.color);
    FIX_TEXT(h->exif.make);
    FIX_TEXT(h->exif.model);
    FIX_TEXT(h->exif.software);
    FIX_TEXT(h->exif.date_taken);
    if ((uint32_t)h->info.format > GFX_FORMAT_GIF)
        h->info.format = GFX_FORMAT_UNKNOWN;
    return true;
}

/* Point a picture's levels at the job's blocks. */
static bool picture_build(struct picture *p, struct job *j, const struct result_header *h)
{
    memset(p, 0, sizeof *p);
    const struct layout *lay = &j->layout;
    size_t rows = 0;
    for (int l = 0; l < lay->level_count; l++)
        rows += (size_t)lay->level[l].height;
    p->row_table = malloc(rows * sizeof *p->row_table);
    p->blocks = malloc((size_t)j->block_count * sizeof *p->blocks);
    if (p->row_table == NULL || p->blocks == NULL) {
        free(p->row_table);
        free(p->blocks);
        memset(p, 0, sizeof *p);
        return false;
    }
    size_t at = 0;
    for (int l = 0; l < lay->level_count; l++) {
        p->level[l].width = lay->level[l].width;
        p->level[l].height = lay->level[l].height;
        p->level[l].rows = p->row_table + at;
        for (int32_t y = 0; y < lay->level[l].height; y++)
            p->row_table[at++] = layout_row(lay, j->blocks, l, y);
    }
    p->level_count = lay->level_count;
    for (int b = 0; b < j->block_count; b++) {
        p->blocks[b] = j->blocks[b];
        j->blocks[b] = NULL;
    }
    p->block_count = j->block_count;
    p->bytes = lay->total;
    p->info = h->info;
    p->exif = h->exif;
    p->file_size = h->file_size;
    p->modified = h->modified;
    p->has_alpha = h->has_alpha != 0;
    return true;
}

/* A small result (thumbnail, preview) copied into private memory. */
static bool copy_small(struct job *j, struct gfx_surface *out)
{
    const struct layout_level *lv = &j->layout.level[0];
    uint32_t *pixels = malloc((size_t)lv->width * lv->height * 4);
    if (pixels == NULL)
        return false;
    for (int32_t y = 0; y < lv->height; y++)
        memcpy(pixels + (size_t)y * lv->width, layout_row(&j->layout, j->blocks, 0, y),
               (size_t)lv->width * 4);
    gfx_surface_init(out, pixels, lv->width, lv->height, lv->width);
    return true;
}

static void job_done(struct job *j)
{
    struct result_header h;
    if (!read_header(j, &h) || h.info.width < 1 || h.info.height < 1) {
        job_fail(j, GFX_IMAGE_CORRUPT);
        return;
    }
    if (j->purpose == FOR_PICTURE) {
        struct cache_entry *e = &L.slot[j->slot];
        if (e->index != j->index || e->state != ENTRY_LOADING ||
            h.info.width != j->layout.level[0].width ||
            h.info.height != j->layout.level[0].height) {
            job_fail(j, GFX_IMAGE_CORRUPT);
            return;
        }
        if (!picture_build(&e->picture, j, &h)) {
            job_fail(j, GFX_IMAGE_NO_MEMORY);
            return;
        }
        e->state = ENTRY_READY;
        e->used = ++L.clock;
        L.picture_bytes += e->picture.bytes;
        if (e->index == L.preview_index)
            preview_free();             /* the real one is here */
    } else if (j->purpose == FOR_THUMB) {
        if (j->index >= 0 && j->index < L.thumb_count) {
            struct thumb *t = &L.thumbs[j->index];
            thumb_free(t);
            if (copy_small(j, &t->surface)) {
                t->state = ENTRY_READY;
                t->used = ++L.clock;
                L.thumb_bytes += (uint64_t)t->surface.width * t->surface.height * 4;
            } else {
                t->state = ENTRY_FAILED;
            }
        }
    } else if (j->index == L.current) {
        struct cache_entry *e = slot_for(j->index, false);
        if (e == NULL || e->state != ENTRY_READY) {
            preview_free();
            if (copy_small(j, &L.preview))
                L.preview_index = j->index;
        }
    }
    free_blocks(j->blocks, j->block_count);
    j->active = false;
}

/* Give up on a job with `status` (its picture shows why), and wait for
 * the helper to confirm with DONE before giving it another. */
static void job_abandon(struct worker *w, int32_t status)
{
    struct job *j = &w->job;
    struct msg_block m = { .kind = MSG_CANCEL, .id = j->id };
    if (w->port >= 0)
        port_send(w->port, &m, sizeof m, NO_HANDLE, 0);
    job_fail(j, status);
    j->active = true;
    j->cancelled = true;
    j->cancelled_ms = uptime_ms();
}

/* The helper says how big the result is: make its memory, or give up. */
static void job_size(struct worker *w, const struct msg_size *m)
{
    struct job *j = &w->job;
    if (j->cancelled) {
        if (m->status != 0)
            j->active = false;          /* it stopped before the blocks */
        return;
    }
    if (m->status != 0) {
        job_fail(j, m->status);
        return;
    }
    bool full = j->purpose == FOR_PICTURE;
    if (j->purpose != FOR_PICTURE &&
        (m->out_w > THUMB_SIZE * 16 || m->out_h > THUMB_SIZE * 16)) {
        send_cancel(w);
        return;
    }
    if (!layout_make(m->out_w, m->out_h, full, &j->layout) ||
        (uint32_t)j->layout.block_count != m->blocks) {
        job_abandon(w, GFX_IMAGE_CORRUPT);
        return;
    }
    if (full) {
        struct cache_entry *e = &L.slot[j->slot];
        e->width = m->width;
        e->height = m->height;
        e->format = m->format;
        if (!make_room(j->layout.total, j->index) && j->index != L.current) {
            job_abandon(w, STATUS_NO_ROOM);     /* a neighbour that doesn't fit */
            return;
        }
    }
    j->deadline_ms = job_deadline(j, (uint64_t)m->out_w * (uint64_t)m->out_h);
    j->block_count = j->layout.block_count;
    for (int b = 0; b < j->block_count; b++) {
        int h = shm_create(j->layout.block_bytes[b]);
        int err = h;
        j->blocks[b] = h >= 0 ? shm_map(h, MAP_READ | MAP_WRITE, &err) : NULL;
        struct msg_block msg = { .kind = MSG_BLOCK, .id = j->id, .index = (uint32_t)b,
                                 .count = (uint32_t)j->block_count };
        if (j->blocks[b] == NULL ||
            port_send(w->port, &msg, sizeof msg, h, RIGHT_READ | RIGHT_WRITE) < 0) {
            if (h >= 0)
                handle_close(h);
            j->block_count = b + 1;
            job_abandon(w, j->index == L.current ? GFX_IMAGE_NO_MEMORY : STATUS_NO_ROOM);
            return;
        }
        handle_close(h);
    }
}

static bool handle_message(struct worker *w, const uint8_t *buffer, long n, int handle)
{
    uint32_t kind, id;
    memcpy(&kind, buffer, 4);
    memcpy(&id, buffer + 4, 4);
    if (kind == MSG_HELLO) {
        if (w->port >= 0 || handle == NO_HANDLE)
            return false;
        w->port = handle;
        return true;                    /* (the caller keeps the handle) */
    }
    if (!w->job.active || id != w->job.id)
        return false;
    if (kind == MSG_SIZE && n >= (long)sizeof(struct msg_size)) {
        struct msg_size m;
        memcpy(&m, buffer, sizeof m);
        job_size(w, &m);
    } else if (kind == MSG_PROGRESS && n >= (long)sizeof(struct msg_progress)) {
        struct msg_progress m;
        memcpy(&m, buffer, sizeof m);
        if (w->job.purpose == FOR_PICTURE && !w->job.cancelled)
            L.slot[w->job.slot].permille = m.permille > 1000 ? 1000 : m.permille;
    } else if (kind == MSG_DONE && n >= (long)sizeof(struct msg_done)) {
        struct msg_done m;
        memcpy(&m, buffer, sizeof m);
        if (w->job.cancelled) {
            free_blocks(w->job.blocks, w->job.block_count);
            w->job.active = false;
        } else if (m.status != 0) {
            job_fail(&w->job, m.status);
        } else {
            job_done(&w->job);
        }
    }
    return false;
}

/* ------------------------------------------------------- scheduling -- */

/* Decode the shown picture in this process: the last resort when no
 * helper can be started. */
static void decode_here(struct cache_entry *e)
{
    uint8_t *data;
    size_t size;
    int err = gfx_file_read_all(e->path, 256u << 20, &data, &size);
    if (err < 0) {
        e->state = ENTRY_FAILED;
        e->status = STATUS_FILE_ERROR(err);
        return;
    }
    struct gfx_image_info info;
    int r = gfx_image_info(data, size, &info);
    struct job j;
    memset(&j, 0, sizeof j);
    j.purpose = FOR_PICTURE;
    if (r == GFX_IMAGE_OK && !layout_make(info.width, info.height, false, &j.layout))
        r = GFX_IMAGE_TOO_LARGE;
    /* Room for what this picture really takes (audit 18 M4: it was a
     * flat 64 MB whatever the size - too much for a small picture, too
     * little for a large one): the other pictures go first. */
    if (r == GFX_IMAGE_OK)
        make_room(j.layout.total, L.current);
    struct gfx_surface s;
    memset(&s, 0, sizeof s);
    if (r == GFX_IMAGE_OK)
        r = gfx_image_decode(data, size, NULL, &s, &info);
    if (r != GFX_IMAGE_OK) {
        memory_unmap(data);
        e->state = ENTRY_FAILED;
        e->status = r;
        e->format = info.format;
        return;
    }
    /* One level, one block: the decoded surface itself. */
    struct result_header h;
    memset(&h, 0, sizeof h);
    h.info = info;
    if (!gfx_image_exif(data, size, &h.exif))
        memset(&h.exif, 0, sizeof h.exif);
    memory_unmap(data);
    j.layout.level_count = 1;
    j.layout.level[0].width = s.width;
    j.layout.level[0].height = s.height;
    j.layout.level[0].offset = 0;
    j.layout.block_count = 1;
    j.layout.total = (uint64_t)s.width * s.height * 4;
    j.blocks[0] = s.pixels;
    j.block_count = 1;
    if (!picture_build(&e->picture, &j, &h)) {
        gfx_image_free(&s);
        e->state = ENTRY_FAILED;
        e->status = GFX_IMAGE_NO_MEMORY;
        return;
    }
    for (int32_t y = 0; y < 64 && y < s.height; y++)
        if ((s.pixels[(size_t)y * s.width] >> 24) != 255)
            e->picture.has_alpha = true;
    e->picture.has_alpha |= info.has_alpha;
    e->state = ENTRY_READY;
    L.picture_bytes += e->picture.bytes;
}

static bool start_picture_job(struct worker *w)
{
    int p[5];
    int n = plan(p, 5);
    for (int k = 0; k < n; k++) {
        struct cache_entry *e = slot_for(p[k], false);
        if (e != NULL && e->state != ENTRY_EMPTY)
            continue;                   /* ready, failed or loading */
        if (k > 0 && L.picture_bytes + entry_bytes_guess(NULL, p[k]) > L.budget &&
            !make_room(entry_bytes_guess(NULL, p[k]), p[k]))
            return false;               /* no room for preloading */
        e = slot_for(p[k], true);
        if (e == NULL)
            return false;
        if (!send_request(w, e->path, REQUEST_FULL, 0, 0)) {
            e->state = ENTRY_FAILED;
            e->status = GFX_IMAGE_NO_MEMORY;
            return true;
        }
        w->job.purpose = FOR_PICTURE;
        w->job.index = p[k];
        w->job.slot = (int)(e - L.slot);
        e->state = ENTRY_LOADING;
        e->permille = 0;
        return true;
    }
    return false;
}

/* Is a quick preview of the shown picture worth it? A JPEG over a few
 * hundred KB: decoding it at 1/8 size is far faster than the whole. */
static bool wants_preview(void)
{
    if (L.folder == NULL || L.current < 0 || L.current >= L.folder->count ||
        L.preview_index == L.current || L.preview_failed_index == L.current)
        return false;
    struct cache_entry *e = slot_for(L.current, false);
    if (e != NULL && (e->state == ENTRY_READY || e->state == ENTRY_FAILED))
        return false;
    if (L.preview_checked_index == L.current)
        return L.preview_checked;
    L.preview_checked_index = L.current;
    L.preview_checked = false;
    const char *name = L.folder->names[L.current];
    const char *dot = strrchr(name, '.');
    if (dot == NULL || !((dot[1] | 0x20) == 'j'))
        return false;
    char path[FILE_PATH_MAX];
    folder_path(L.folder, L.current, path, sizeof path);
    struct file_info st;
    L.preview_checked = file_stat(path, &st) == 0 && st.size > 300 * 1024;
    return L.preview_checked;
}

static bool start_small_job(struct worker *w)
{
    if (wants_preview()) {
        char path[FILE_PATH_MAX];
        folder_path(L.folder, L.current, path, sizeof path);
        int32_t mw = L.area_w > 64 ? L.area_w : 640, mh = L.area_h > 64 ? L.area_h : 480;
        if (send_request(w, path, REQUEST_SCALED, mw / 2, mh / 2)) {
            w->job.purpose = FOR_PREVIEW;
            w->job.index = L.current;
            return true;
        }
    }
    /* The visible thumbnail nearest the shown picture. */
    int best = -1, best_d = 0;
    for (int i = L.visible_first; i <= L.visible_last && i < L.thumb_count; i++) {
        if (i < 0 || L.thumbs[i].state != ENTRY_EMPTY)
            continue;
        int d = distance(i);
        if (best < 0 || d < best_d) {
            best = i;
            best_d = d;
        }
    }
    if (best < 0)
        return false;
    /* Room for it: drop thumbnails far from what is visible. */
    while (L.thumb_bytes + THUMB_SIZE * THUMB_SIZE * 4 > L.thumb_budget) {
        int victim = -1;
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < L.thumb_count; i++)
            if (L.thumbs[i].surface.pixels != NULL &&
                (i < L.visible_first || i > L.visible_last) && L.thumbs[i].used < oldest) {
                oldest = L.thumbs[i].used;
                victim = i;
            }
        if (victim < 0)
            return false;
        thumb_free(&L.thumbs[victim]);
    }
    char path[FILE_PATH_MAX];
    folder_path(L.folder, best, path, sizeof path);
    if (!send_request(w, path, REQUEST_SCALED, THUMB_SIZE, THUMB_SIZE)) {
        L.thumbs[best].state = ENTRY_FAILED;
        return true;
    }
    w->job.purpose = FOR_THUMB;
    w->job.index = best;
    L.thumbs[best].state = ENTRY_LOADING;
    return true;
}

static bool has_small_work(void)
{
    if (wants_preview())
        return true;
    for (int i = L.visible_first; i <= L.visible_last && i < L.thumb_count; i++)
        if (i >= 0 && L.thumbs[i].state == ENTRY_EMPTY)
            return true;
    return false;
}

static bool has_picture_work(void)
{
    int p[5];
    int n = plan(p, 5);
    for (int k = 0; k < n; k++) {
        struct cache_entry *e = slot_for(p[k], false);
        if (e == NULL || e->state == ENTRY_EMPTY)
            return true;
    }
    return false;
}

static bool schedule(void)
{
    bool changed = false;
    if (L.folder == NULL || L.scene)
        return false;
    if (L.no_helpers) {
        /* Last resort: the shown picture, here and now. */
        struct cache_entry *e = slot_for(L.current, false);
        if (L.current >= 0 && L.current < L.folder->count &&
            (e == NULL || e->state == ENTRY_EMPTY)) {
            e = slot_for(L.current, true);
            if (e != NULL) {
                decode_here(e);
                changed = true;
            }
        }
        return changed;
    }
    for (int i = 0; i < WORKERS; i++) {
        struct worker *w = &L.worker[i];
        bool work = i == WORKER_PICTURES ? has_picture_work() : has_small_work();
        if (w->pid < 0) {
            if (work && !worker_spawn(w))
                return schedule();      /* no helpers: decode here */
            continue;
        }
        if (w->port < 0 || w->job.active || !work)
            continue;
        if (i == WORKER_PICTURES)
            changed |= start_picture_job(w);
        else
            changed |= start_small_job(w);
    }
    return changed;
}

/* ---------------------------------------------------------- public -- */

void loader_init(const char *self_name)
{
    memset(&L, 0, sizeof L);
    for (int s = 0; s < CACHE_SLOTS; s++)
        L.slot[s].index = -1;
    for (int i = 0; i < WORKERS; i++) {
        L.worker[i].pid = -1;
        L.worker[i].port = -1;
    }
    L.preview_index = -1;
    L.preview_failed_index = -1;
    L.preview_checked_index = -1;
    L.current = -1;
    L.inbox = -1;
    if (self_name != NULL) {
        L.inbox = port_create();
        /* Our port's name, unique: the process id makes it so. */
        snprintf(L.self, sizeof L.self, "%s-%ld", self_name, (long)getpid());
        if (L.inbox < 0 || port_publish(L.inbox, L.self) < 0)
            L.no_helpers = true;
    } else {
        L.no_helpers = true;            /* a scene: nothing is decoded at all */
    }
    struct system_info si;
    uint64_t avail = system_info(&si) == 0 ? si.ram_available : (256ull << 20);
    L.budget = avail / 3;
    if (L.budget > (192ull << 20))
        L.budget = 192ull << 20;
    if (L.budget < (24ull << 20))
        L.budget = 24ull << 20;
    L.thumb_budget = L.budget / 6;
    if (L.thumb_budget < (4ull << 20))
        L.thumb_budget = 4ull << 20;
}

void loader_shutdown(void)
{
    for (int i = 0; i < WORKERS; i++)
        if (L.worker[i].pid >= 0)
            worker_kill(&L.worker[i]);
    loader_set_folder(NULL);
    if (L.inbox >= 0)
        handle_close(L.inbox);
    L.inbox = -1;
}

size_t loader_wait_handles(int *out, size_t max)
{
    size_t n = 0;
    if (L.inbox >= 0 && n < max)
        out[n++] = L.inbox;
    for (int i = 0; i < WORKERS && n < max; i++)
        if (L.worker[i].port >= 0)
            out[n++] = L.worker[i].port;
    return n;
}

bool loader_poll(void)
{
    bool changed = false;
    uint8_t buffer[PORT_MESSAGE_MAX];
    struct port_message_info info;
    long n;
    while (L.inbox >= 0 &&
           (n = port_receive(L.inbox, buffer, sizeof buffer, &info, 0)) >= 0) {
        struct worker *w = NULL;
        for (int i = 0; i < WORKERS; i++)
            if (L.worker[i].pid >= 0 && L.worker[i].pid == info.sender_pid)
                w = &L.worker[i];
        bool kept = false;
        if (w != NULL && n >= 8) {
            bool was_active = w->job.active;
            kept = handle_message(w, buffer, n, info.handle);
            changed |= was_active != w->job.active || kept;
            /* Progress also redraws (the indicator). */
            uint32_t kind;
            memcpy(&kind, buffer, 4);
            changed |= kind == MSG_PROGRESS;
        }
        if (!kept && info.handle != NO_HANDLE)
            handle_close(info.handle);
    }
    changed |= reap_workers();
    changed |= schedule();
    return changed;
}

uint64_t loader_tick(void)
{
    uint64_t now = uptime_ms();
    uint64_t next = TIMEOUT_FOREVER;
    bool lost = false;
    for (int i = 0; i < WORKERS; i++) {
        struct worker *w = &L.worker[i];
        if (w->pid < 0)
            continue;
        if (w->job.active && w->job.cancelled && now - w->job.cancelled_ms > CANCEL_PATIENCE_MS) {
            worker_kill(w);             /* it didn't stop: replace it */
            lost = true;
            continue;
        }
        if (w->job.active && !w->job.cancelled && now >= w->job.deadline_ms) {
            /* Still wanted, but past its deadline: the picture says it
             * took too long, and the helper is replaced (it may be
             * spinning; a new one takes the next job). */
            job_fail(&w->job, STATUS_TOO_SLOW);
            worker_kill(w);
            lost = true;
            continue;
        }
        /* Wake only when something is due: a deadline, a cancel's
         * patience, a new helper's hello (which comes through its port,
         * but a helper that never says it is noticed here). */
        uint64_t due = TIMEOUT_FOREVER;
        if (w->job.active && w->job.cancelled)
            due = w->job.cancelled_ms + CANCEL_PATIENCE_MS + 1 - now;
        else if (w->job.active)
            due = w->job.deadline_ms - now;
        else if (w->port < 0)
            due = 100;
        if (due < next)
            next = due;
    }
    if (lost)
        schedule();                     /* the other work goes on */
    return lost ? 1 : next;
}

void loader_set_folder(const struct folder *f)
{
    for (int i = 0; i < WORKERS; i++)
        send_cancel(&L.worker[i]);
    for (int i = 0; i < WORKERS; i++)
        if (L.worker[i].job.active)
            L.worker[i].job.index = -1;     /* results go nowhere */
    for (int s = 0; s < CACHE_SLOTS; s++)
        slot_free(&L.slot[s]);
    for (int i = 0; i < L.thumb_count; i++)
        thumb_free(&L.thumbs[i]);
    free(L.thumbs);
    L.thumbs = NULL;
    L.thumb_count = 0;
    L.thumb_bytes = 0;
    L.picture_bytes = 0;
    preview_free();
    L.preview_failed_index = -1;
    L.preview_checked_index = -1;
    L.folder = f;
    L.current = -1;
    L.visible_first = 0;
    L.visible_last = -1;
    if (f != NULL && f->count > 0) {
        L.thumbs = calloc((size_t)f->count, sizeof *L.thumbs);
        if (L.thumbs != NULL)
            L.thumb_count = f->count;
    }
}

void loader_removed(int index)
{
    /* Jobs for it end nowhere; later pictures move down by one. */
    for (int i = 0; i < WORKERS; i++) {
        struct job *j = &L.worker[i].job;
        if (!j->active)
            continue;
        if (j->index == index) {
            send_cancel(&L.worker[i]);
            j->index = -1;
        } else if (j->index > index) {
            j->index--;
        }
    }
    for (int s = 0; s < CACHE_SLOTS; s++) {
        struct cache_entry *e = &L.slot[s];
        if (e->index == index)
            slot_free(e);
        else if (e->index > index)
            e->index--;
    }
    if (index >= 0 && index < L.thumb_count) {
        thumb_free(&L.thumbs[index]);
        memmove(&L.thumbs[index], &L.thumbs[index + 1],
                (size_t)(L.thumb_count - index - 1) * sizeof *L.thumbs);
        L.thumb_count--;
    }
    if (L.preview_index == index)
        preview_free();
    else if (L.preview_index > index)
        L.preview_index--;
    L.preview_failed_index = -1;
    L.preview_checked_index = -1;
    if (L.current > index)
        L.current--;
}

void loader_set_current(int index, int32_t area_w, int32_t area_h)
{
    L.current = index;
    L.area_w = area_w;
    L.area_h = area_h;
    /* Stop work that is no longer wanted. */
    struct worker *w = &L.worker[WORKER_PICTURES];
    if (w->job.active && !w->job.cancelled && !in_plan(w->job.index))
        send_cancel(w);
    w = &L.worker[WORKER_SMALL];
    if (w->job.active && !w->job.cancelled && w->job.purpose == FOR_PREVIEW &&
        w->job.index != index)
        send_cancel(w);
    if (L.preview_index != index)
        preview_free();
    struct cache_entry *e = slot_for(index, false);
    if (e != NULL)
        e->used = ++L.clock;
    /* Skipped for lack of room as a neighbour: shown now, so try. */
    if (e != NULL && e->state == ENTRY_FAILED &&
        (e->status == STATUS_NO_ROOM || e->status == GFX_IMAGE_NO_MEMORY ||
         e->status == GFX_IMAGE_CANCELLED))
        slot_free(e);
    schedule();
}

const struct cache_entry *loader_entry(int index)
{
    return slot_for(index, false);
}

void loader_forget(int index)
{
    struct cache_entry *e = slot_for(index, false);
    if (e != NULL && e->state != ENTRY_LOADING)
        slot_free(e);
    if (index >= 0 && index < L.thumb_count)
        thumb_free(&L.thumbs[index]);
    if (L.preview_index == index)
        preview_free();
}

const struct gfx_surface *loader_thumb(int index, int priority)
{
    (void)priority;
    if (index < 0 || index >= L.thumb_count)
        return NULL;
    struct thumb *t = &L.thumbs[index];
    if (t->state != ENTRY_READY)
        return NULL;
    t->used = ++L.clock;
    return &t->surface;
}

bool loader_thumb_failed(int index)
{
    return index >= 0 && index < L.thumb_count && L.thumbs[index].state == ENTRY_FAILED;
}

const struct gfx_surface *loader_preview(int index)
{
    if (index == L.preview_index && L.preview.pixels != NULL)
        return &L.preview;
    return loader_thumb(index, 0);
}

void loader_thumbs_visible(int first, int last)
{
    if (first == L.visible_first && last == L.visible_last)
        return;
    L.visible_first = first;
    L.visible_last = last;
    schedule();
}

void loader_memory(uint64_t *pictures, uint64_t *thumbs, uint64_t *budget)
{
    *pictures = L.picture_bytes;
    *thumbs = L.thumb_bytes;
    *budget = L.budget;
}

int loader_spawn_count(void)
{
    return L.spawns;
}

int loader_kill_helpers(void)
{
    int killed = 0;
    for (int i = 0; i < WORKERS; i++)
        if (L.worker[i].pid >= 0 && kill(L.worker[i].pid) == 0)
            killed++;
    return killed;
}

/* (Exported for describe_failure.) */
bool loader_status_crashed(int32_t status)
{
    return status == STATUS_CRASHED;
}

bool loader_status_no_helper(int32_t status)
{
    return status == STATUS_NO_HELPER;
}

bool loader_status_too_slow(int32_t status)
{
    return status == STATUS_TOO_SLOW;
}

/* ----------------------------------------------------------- scenes -- */

/*
 * The window drawn headless for its reference pictures (and the window's
 * self-test): no helper is started and nothing is read from the disk;
 * the scene puts the decoded pictures and thumbnails in itself, exactly
 * where a helper's would go, so the window's code is the one that runs.
 */
void loader_scene_begin(void)
{
    loader_init(NULL);
    L.scene = true;
}

int loader_scene_picture(int index, const struct gfx_surface *src,
                         const struct gfx_image_info *info, const struct gfx_exif *exif,
                         uint64_t file_size, int64_t modified)
{
    if (!L.scene || L.folder == NULL || index < 0 || index >= L.folder->count ||
        src == NULL || src->width < 1 || src->height < 1)
        return -EINVAL;
    struct cache_entry *e = slot_for(index, true);
    if (e == NULL)
        return -ENOSPC;
    slot_free(e);
    e->index = index;
    folder_path(L.folder, index, e->path, sizeof e->path);
    int err = 0;
    size_t bytes = (size_t)src->width * (size_t)src->height * 4;
    uint32_t *pixels = memory_map(bytes, &err);
    if (pixels == NULL)
        return err < 0 ? err : -ENOMEM;
    for (int32_t y = 0; y < src->height; y++)
        memcpy(pixels + (size_t)y * (size_t)src->width, src->pixels + (size_t)y * src->stride,
               (size_t)src->width * 4);
    struct job j;
    memset(&j, 0, sizeof j);
    j.purpose = FOR_PICTURE;
    j.layout.level_count = 1;
    j.layout.level[0].width = src->width;
    j.layout.level[0].height = src->height;
    j.layout.block_count = 1;
    j.layout.total = bytes;
    j.blocks[0] = pixels;
    j.block_count = 1;
    struct result_header h;
    memset(&h, 0, sizeof h);
    if (info != NULL)
        h.info = *info;
    h.info.width = src->width;
    h.info.height = src->height;
    if (exif != NULL)
        h.exif = *exif;
    h.file_size = file_size;
    h.modified = modified;
    if (!picture_build(&e->picture, &j, &h)) {
        memory_unmap(pixels);
        slot_free(e);
        return -ENOMEM;
    }
    e->width = src->width;
    e->height = src->height;
    e->format = h.info.format;
    e->state = ENTRY_READY;
    L.picture_bytes += e->picture.bytes;
    return 0;
}

int loader_scene_thumb(int index, const struct gfx_surface *src, bool failed)
{
    if (!L.scene || index < 0 || index >= L.thumb_count)
        return -EINVAL;
    struct thumb *t = &L.thumbs[index];
    thumb_free(t);
    if (failed) {
        t->state = ENTRY_FAILED;
        return 0;
    }
    if (src == NULL || src->width < 1 || src->height < 1 || src->width > THUMB_SIZE ||
        src->height > THUMB_SIZE)
        return -EINVAL;
    uint32_t *pixels = malloc((size_t)src->width * (size_t)src->height * 4);
    if (pixels == NULL)
        return -ENOMEM;
    for (int32_t y = 0; y < src->height; y++)
        memcpy(pixels + (size_t)y * (size_t)src->width, src->pixels + (size_t)y * src->stride,
               (size_t)src->width * 4);
    gfx_surface_init(&t->surface, pixels, src->width, src->height, src->width);
    t->state = ENTRY_READY;
    t->used = ++L.clock;
    L.thumb_bytes += (uint64_t)src->width * src->height * 4;
    return 0;
}

int loader_scene_fail(int index, int32_t status, uint32_t format)
{
    if (!L.scene || L.folder == NULL || index < 0 || index >= L.folder->count)
        return -EINVAL;
    struct cache_entry *e = slot_for(index, true);
    if (e == NULL)
        return -ENOSPC;
    slot_free(e);
    e->index = index;
    folder_path(L.folder, index, e->path, sizeof e->path);
    e->state = ENTRY_FAILED;
    e->status = status;
    e->format = format;
    return 0;
}
