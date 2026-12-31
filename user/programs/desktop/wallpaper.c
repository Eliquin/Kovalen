/*
 * wallpaper.c - the wallpaper, decoded off the desktop's main thread
 * (audit 15, r2 F4 / r4 X6).
 *
 * The wallpaper is a file the person chose - from anywhere: a USB stick,
 * a download - so it is untrusted input to an image decoder. Decoding it
 * on the main thread froze the whole desktop (input, the compositor,
 * every window) for as long as the decoder took, and a hostile picture
 * could make that seconds. So:
 *
 *   wallpaper_show(file, fit)   paints the plain gradient at once (cheap:
 *                               the desktop is usable on it) and hands the
 *                               picture to ONE worker thread; a second
 *                               request while one is busy cancels the
 *                               busy one (the decoder's progress callback
 *                               says stop) and runs after it.
 *   wallpaper_tick()            (main loop) takes a finished picture: the
 *                               worker composed a whole screen-sized
 *                               surface, the main thread only swaps it in
 *                               and damages the screen. Returns how soon
 *                               to look again: WALLPAPER_POLL_MS while a
 *                               job runs, never when idle (no idle wake).
 *   wallpaper_wait(ms)          start-up: waits for the first picture up
 *                               to `ms`, so the first frame normally shows
 *                               it (and a slow file can't hold the start).
 *   wallpaper_stop()            shut-down: cancels and joins the worker.
 *
 * Limits: the decode has WALLPAPER_MAX_MEMORY in all (gfx's budget, found
 * from the headers before anything is allocated), the file at most
 * gfx_image_load's 64 MiB, and a JPEG is decoded at the smallest 1/2^n
 * that still covers the screen (far faster and smaller). A picture that
 * can't be shown leaves the gradient, and a line in the log says why.
 *
 * The worker touches nothing of the desktop's: it gets the file, the fit
 * and the screen's size, and gives back a surface and an error. The two
 * threads share only `job`, its fields written before `done` is set
 * (release) and read after it is seen (acquire).
 */
#include "desktop.h"
#include "gfx/image.h"
#include "gfx/system.h"

#define WALLPAPER_POLL_MS     15                    /* a job running: look this often */
#define WALLPAPER_MAX_MEMORY  (256ull << 20)        /* the decode's budget            */
#define WALLPAPER_FILE_MAX    (64u * 1024 * 1024)   /* as gfx_image_load              */

struct wallpaper_job {
    char               file[FILE_PATH_MAX];
    char               fit[16];
    int32_t            width, height;  /* the screen's                   */
    uint32_t           cancel;         /* set by the main thread         */
    uint32_t           done;           /* set by the worker, last        */
    int                err;            /* 0, or why it isn't shown       */
    struct gfx_surface result;         /* the whole screen, composed     */
};

static struct {
    struct wallpaper_job *job;          /* the running one (or finished, not yet taken) */
    thread_t              thread;
    bool                  queued;       /* another wanted after it        */
    char                  next_file[FILE_PATH_MAX];
    char                  next_fit[16];
} wp;

/* Test hook (`desktop --selftest wallpaper`): the worker waits up to this
 * long before decoding, as a slow file would, so the test can prove the
 * main thread never waits for it. 0 (always, outside the self-test). */
static uint32_t test_hold_ms;

static void paint_gradient(struct gfx_surface *s)
{
    gfx_fill_gradient(s, gfx_surface_rect(s), gfx_rgb(0x1B, 0x5A, 0x9C),
                      gfx_rgb(0x0A, 0x24, 0x48), GFX_VERTICAL);
}

static bool still_wanted(void *context, uint32_t permille)
{
    (void)permille;
    const struct wallpaper_job *job = context;
    return __atomic_load_n(&job->cancel, __ATOMIC_ACQUIRE) == 0;
}

/* The smallest JPEG scale (1/2^n) whose picture still covers the screen. */
static uint8_t scale_for(const struct gfx_image_info *info, int32_t width, int32_t height)
{
    if (info->format != GFX_FORMAT_JPEG)
        return 0;
    uint8_t shift = 0;
    while (shift < 3 && (info->width >> (shift + 1)) >= width &&
           (info->height >> (shift + 1)) >= height)
        shift++;
    return shift;
}

/* The picture onto the gradient in `wp`, as `fit` says (see main.c's
 * update_wallpaper for the three fits). */
static void compose(struct gfx_surface *out, const struct gfx_surface *image, const char *fit)
{
    struct gfx_rect src = gfx_surface_rect(image);
    struct gfx_rect dst = gfx_surface_rect(out);
    int64_t lhs = (int64_t)image->width * out->height;
    int64_t rhs = (int64_t)image->height * out->width;
    if (strcmp(fit, "stretch") == 0) {
        /* as it is: src and dst are both whole */
    } else if (strcmp(fit, "fit") == 0) {
        if (lhs > rhs) {                /* wider: bands above and below */
            int32_t h = (int32_t)(rhs / image->width);
            dst = gfx_rect_make(0, (out->height - h) / 2, out->width, h);
        } else if (lhs < rhs) {         /* taller: bands at the sides   */
            int32_t w = (int32_t)(lhs / image->height);
            dst = gfx_rect_make((out->width - w) / 2, 0, w, out->height);
        }
    } else {                            /* "fill", and anything unknown */
        if (lhs > rhs) {                /* wider: crop the sides        */
            int32_t w = (int32_t)(rhs / out->height);
            src = gfx_rect_make((image->width - w) / 2, 0, w, image->height);
        } else if (lhs < rhs) {         /* taller: crop top and bottom  */
            int32_t h = (int32_t)(lhs / out->width);
            src = gfx_rect_make(0, (image->height - h) / 2, image->width, h);
        }
    }
    if (src.w > 0 && src.h > 0 && dst.w > 0 && dst.h > 0)
        gfx_blit_scaled(out, dst, image, src, GFX_SCALE_SMOOTH);
}

static int decode_error(int image_error)
{
    return image_error == GFX_IMAGE_TOO_LARGE  ? -EFBIG
         : image_error == GFX_IMAGE_NO_MEMORY  ? -ENOMEM
         : image_error == GFX_IMAGE_CANCELLED  ? -ECANCELED : -EINVAL;
}

static int worker(void *argument)
{
    struct wallpaper_job *job = argument;
    if (test_hold_ms != 0) {
        uint64_t until = uptime_ms() + test_hold_ms;
        while (uptime_ms() < until && still_wanted(job, 0))
            sleep_ms(5);
    }
    uint8_t *data = NULL;
    size_t size = 0;
    int err = gfx_file_read_all(job->file, WALLPAPER_FILE_MAX, &data, &size);
    struct gfx_surface image = { 0 };
    if (err == 0) {
        struct gfx_image_info info;
        struct gfx_decode_options o = { 0 };
        o.progress = still_wanted;
        o.progress_context = job;
        o.max_memory = WALLPAPER_MAX_MEMORY;
        if (gfx_image_info(data, size, &info) == 0)
            o.scale_shift = scale_for(&info, job->width, job->height);
        int image_error = gfx_image_decode(data, size, &o, &image, NULL);
        memory_unmap(data);
        if (image_error < 0)
            err = decode_error(image_error);
    }
    if (err == 0 && !still_wanted(job, 0))
        err = -ECANCELED;
    if (err == 0)
        err = gfx_surface_alloc(&job->result, job->width, job->height);
    if (err == 0) {
        paint_gradient(&job->result);
        compose(&job->result, &image, job->fit);
    }
    gfx_image_free(&image);
    job->err = err;
    __atomic_store_n(&job->done, 1, __ATOMIC_RELEASE);
    return 0;
}

static void start(const char *file, const char *fit)
{
    struct wallpaper_job *job = calloc(1, sizeof *job);
    if (job == NULL) {
        printf("desktop: can't show the wallpaper %s: %s\n", file, error_name(-ENOMEM));
        return;
    }
    strlcpy(job->file, file, sizeof job->file);
    strlcpy(job->fit, fit, sizeof job->fit);
    job->width = desktop.wallpaper.width;
    job->height = desktop.wallpaper.height;
    int err = thread_create_sized(&wp.thread, worker, job, 256u * 1024);
    if (err < 0) {
        printf("desktop: can't show the wallpaper %s: %s\n", file, error_name(err));
        free(job);
        return;
    }
    wp.job = job;
}

/* The finished job: joined, its picture swapped in (when it has one), and
 * the queued request started. True if the shown wallpaper changed. */
static bool take(void)
{
    struct wallpaper_job *job = wp.job;
    thread_join(wp.thread, NULL);       /* done is set: it is returning */
    wp.job = NULL;
    bool changed = false;
    if (job->err == 0 && !wp.queued) {
        gfx_surface_free(&desktop.wallpaper);
        desktop.wallpaper = job->result;
        changed = true;
    } else {
        if (job->err < 0 && job->err != -ECANCELED)
            printf("desktop: can't show the wallpaper %s: %s\n", job->file,
                   error_name(job->err));
        gfx_surface_free(&job->result);
    }
    free(job);
    if (wp.queued) {
        wp.queued = false;
        start(wp.next_file, wp.next_fit);
    }
    return changed;
}

void wallpaper_show(const char *file, const char *fit)
{
    paint_gradient(&desktop.wallpaper);
    if (wp.job != NULL) {
        /* Busy: stop it, and this one runs after it (the last asked wins). */
        __atomic_store_n(&wp.job->cancel, 1, __ATOMIC_RELEASE);
        wp.queued = file[0] != '\0';
        strlcpy(wp.next_file, file, sizeof wp.next_file);
        strlcpy(wp.next_fit, fit, sizeof wp.next_fit);
        return;
    }
    if (file[0] != '\0')
        start(file, fit);
}

uint64_t wallpaper_tick(void)
{
    if (wp.job == NULL)
        return UINT64_MAX;
    if (__atomic_load_n(&wp.job->done, __ATOMIC_ACQUIRE) == 0)
        return WALLPAPER_POLL_MS;
    if (take())
        damage_all();
    return wp.job != NULL ? WALLPAPER_POLL_MS : UINT64_MAX;
}

bool wallpaper_busy(void)
{
    return wp.job != NULL;
}

void wallpaper_wait(uint64_t ms)
{
    uint64_t until = uptime_ms() + ms;
    while (wp.job != NULL && uptime_ms() < until) {
        if (wallpaper_tick() == UINT64_MAX)
            break;
        sleep_ms(5);
    }
}

void wallpaper_stop(void)
{
    wp.queued = false;
    if (wp.job == NULL)
        return;
    __atomic_store_n(&wp.job->cancel, 1, __ATOMIC_RELEASE);
    thread_join(wp.thread, NULL);
    gfx_surface_free(&wp.job->result);
    free(wp.job);
    wp.job = NULL;
}

/* ------------------------------------------------------------ selftest -- */

#define CHECK SELFTEST_CHECK

/* A wallpaper file: w x h of one colour, saved as BMP. */
static bool write_picture(const char *path, int32_t w, int32_t h, uint32_t colour)
{
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, w, h) < 0)
        return false;
    gfx_fill_rect(&s, gfx_surface_rect(&s), colour);
    bool ok = gfx_image_save(path, &s, gfx_surface_rect(&s), false) == 0;
    gfx_surface_free(&s);
    return ok;
}

static uint32_t centre(void)
{
    return desktop.wallpaper.pixels[(desktop.wallpaper.height / 2) * desktop.wallpaper.stride +
                                    desktop.wallpaper.width / 2] & 0xFFFFFFu;
}

static bool wait_idle(uint64_t ms)
{
    uint64_t until = uptime_ms() + ms;
    while (uptime_ms() < until) {
        if (wallpaper_tick() == UINT64_MAX)
            return true;
        sleep_ms(5);
    }
    return false;
}

/*
 * `desktop --selftest wallpaper` (audit 15, r2 F4), without a screen: a
 * picture shows only after the worker took it, and asking returns at once
 * even while the worker is held (a slow file), the main thread's tick
 * too; a second request cancels the first and wins; a missing file and a
 * damaged one leave the gradient; nothing runs once idle.
 */
int wallpaper_selftest(void)
{
    const char *red = "/tmp/desktop-wallpaper-test-red.bmp";
    const char *blue = "/tmp/desktop-wallpaper-test-blue.bmp";
    const char *bad = "/tmp/desktop-wallpaper-test-bad.png";
    CHECK(gfx_surface_alloc(&desktop.wallpaper, 64, 48) == 0, "a small screen");
    CHECK(write_picture(red, 32, 24, gfx_rgb(0xFF, 0, 0)) && write_picture(blue, 128, 96, gfx_rgb(0, 0, 0xFF)),
          "two pictures");
    int fd = file_open(bad, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(fd >= 0, "a damaged file");
    if (fd >= 0) {
        static const uint8_t junk[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 1, 2, 3 };
        file_write(fd, junk, sizeof junk);
        handle_close(fd);
    }
    uint32_t gradient;
    {
        wallpaper_show("", "fill");
        gradient = centre();
        CHECK(!wallpaper_busy() && wallpaper_tick() == UINT64_MAX, "no picture: no worker");
    }

    /* Held: asking and ticking return at once; the picture comes later. */
    test_hold_ms = 1500;
    uint64_t t0 = uptime_ms();
    wallpaper_show(red, "fill");
    uint64_t asked = uptime_ms() - t0;
    CHECK(asked < 300, "asking for the wallpaper took %llu ms (the main thread must not wait)",
          (unsigned long long)asked);
    CHECK(centre() == gradient, "the gradient while the picture is being read");
    t0 = uptime_ms();
    uint64_t again = wallpaper_tick();
    CHECK(uptime_ms() - t0 < 100 && again == WALLPAPER_POLL_MS,
          "a tick while the worker is busy returns at once and asks to look again soon");
    test_hold_ms = 0;
    CHECK(wait_idle(5000), "the picture is read");
    CHECK(centre() == 0xFF0000u, "the picture shows (centre %06x)", centre());
    CHECK(wallpaper_tick() == UINT64_MAX, "idle again: no wake-ups");

    /* A second request cancels the first; the last one wins. */
    test_hold_ms = 1500;
    wallpaper_show(red, "fit");
    wallpaper_show(blue, "stretch");
    test_hold_ms = 0;
    CHECK(wait_idle(5000), "both requests ended");
    CHECK(centre() == 0x0000FFu, "the last request's picture shows (centre %06x)", centre());

    /* Can't be shown: the gradient stays. */
    wallpaper_show("/tmp/desktop-wallpaper-test-missing.bmp", "fill");
    CHECK(wait_idle(5000) && centre() == gradient, "a missing file leaves the gradient");
    wallpaper_show(bad, "fill");
    CHECK(wait_idle(5000) && centre() == gradient, "a damaged file leaves the gradient");

    /* Stopped while held: joined, nothing left behind. */
    test_hold_ms = 3000;
    wallpaper_show(red, "fill");
    t0 = uptime_ms();
    wallpaper_stop();
    CHECK(uptime_ms() - t0 < 1000 && !wallpaper_busy(), "stopping cancels the held worker");
    test_hold_ms = 0;

    file_delete(red);
    file_delete(blue);
    file_delete(bad);
    gfx_surface_free(&desktop.wallpaper);
    int failures = selftest_failures();
    if (failures == 0)
        printf("desktop selftest: the wallpaper's checks passed\n");
    return failures > 100 ? 100 : failures;
}
