/*
 * muslframes.c - how fast whole frames get from a musl program to the
 * screen (docs/MUSL.md section 8.2; the groundwork for video playback).
 *
 * A video player converts each decoded picture (libswscale) into its
 * window and shows it, 24 to 60 times a second, at up to 1920x1080 - 8 MB
 * a frame. This program does the same with ready-made pictures instead of
 * a decoder, as fast as the screen takes them, and says where the time
 * goes:
 *   draw      writing the picture into the window's surface (what
 *             libswscale's output costs at least: one pass over 8 MB)
 *   present   wm_window_present: in the plain path the library copies the
 *             changed part from the program's private surface into the
 *             shared buffer (another 8 MB); with WM_FLAG_FLIP it only
 *             sends a message (the program drew straight into the frame
 *             the desktop doesn't show)
 *   compose   the desktop's frame: its copy of the window into its own
 *             picture and the copy of that to the screen (its statistics,
 *             WM_GET_STATS), of which "to screen" is the last copy
 * It draws on frame callbacks (WM_EVENT_FRAME), as a player should, so
 * it never runs faster than the screen: the result is how many frames a
 * second reached the screen against the refresh rate, and the budget a
 * frame left. Both paths are measured, plain and flip. Standalone (no
 * desktop) the window is the screen and only the plain path exists.
 *
 *   muslframes [seconds]   measure each path for that long (default 5)
 *   muslframes --selftest  for the kernel's test (src/proc/musl_window_test.c):
 *                          five solid colours flipped one after the
 *                          other, each kept on the screen until the test
 *                          has seen it there (files in /tmp), with the
 *                          window maximized in between (a new buffer)
 *                          and full screen for the last one; then one
 *                          second of each path.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kovalen.h"
#include "wm/wm.h"
#include "gfx/gfx.h"

#define SHOWN_FILE  "/tmp/muslframes.shown"
#define NEXT_FILE   "/tmp/muslframes.next"

/* The self-test's colours (the kernel's test has the same list). */
static const uint32_t colours[5] = { 0xD02020, 0x20B040, 0x2040E0, 0xE0C010, 0x10C0C0 };
#define COLOURS     5
#define FULL_SCREEN 4               /* the colour shown full screen */

static uint64_t now_ns(void)
{
    return uptime_ns();
}

/* ------------------------------------------------------------ pictures -- */

/* Two "decoded" pictures of the window's size, ready to be copied in:
 * a video player's converted frames. */
static uint32_t *pictures[2];
static int32_t   picture_w, picture_h;

static bool make_pictures(int32_t w, int32_t h)
{
    if (w == picture_w && h == picture_h && pictures[0] != NULL)
        return true;
    for (int i = 0; i < 2; i++) {
        free(pictures[i]);
        pictures[i] = malloc((size_t)w * (size_t)h * 4);
        if (pictures[i] == NULL)
            return false;
        for (int32_t y = 0; y < h; y++)
            for (int32_t x = 0; x < w; x++)
                pictures[i][(size_t)y * (size_t)w + (size_t)x] =
                    0xFF000000u | (uint32_t)((x + i * 64) & 0xFF) << 16 |
                    (uint32_t)((y + i * 32) & 0xFF) << 8 | (uint32_t)((x ^ y) & 0xFF);
    }
    picture_w = w;
    picture_h = h;
    return true;
}

/* Frame n: picture n % 2 with a bar that moves, so every frame differs. */
static void draw_frame(struct gfx_surface *s, uint64_t n)
{
    const uint32_t *src = pictures[n % 2];
    for (int32_t y = 0; y < s->height && y < picture_h; y++)
        memcpy(s->pixels + (size_t)y * (size_t)s->stride, src + (size_t)y * (size_t)picture_w,
               (size_t)(s->width < picture_w ? s->width : picture_w) * 4);
    int32_t bar = (int32_t)(n * 8 % (uint64_t)(s->width > 40 ? s->width - 40 : 1));
    gfx_fill_rect(s, gfx_rect_make(bar, 0, 40, s->height), gfx_rgb(0xFF, 0xFF, 0xFF));
}

/* ---------------------------------------------------------- measuring -- */

struct result {
    int32_t  width, height;
    uint64_t frames;            /* presented, one per frame callback    */
    uint64_t elapsed_ns;
    uint64_t draw_ns, present_ns;           /* sums */
    uint64_t busy;              /* presents refused: the flip not taken yet */
    struct wm_ev_stats before, after;
    bool     stats;
    int      error;             /* what stopped it early (0: nothing)    */
};

/* Draw on frame callbacks for `seconds` in a window opened with `flags`. */
static int measure(uint32_t flags, unsigned seconds, struct result *r)
{
    memset(r, 0, sizeof *r);
    int err = 0;
    struct wm_window *w = wm_window_open("muslframes", 1920, 1080, flags, NULL, &err);
    if (w == NULL)
        return r->error = err;
    struct gfx_surface *s = wm_window_surface(w);
    if (!make_pictures(s->width, s->height)) {
        wm_window_close(w);
        return -ENOMEM;
    }
    r->width = s->width;
    r->height = s->height;
    r->stats = wm_desktop_stats(&r->before) == 0;
    wm_window_animate(w, true);
    uint64_t start = now_ns(), end = start + (uint64_t)seconds * 1000000000ull;
    uint64_t n = 0;
    while (now_ns() < end) {
        struct wm_event e;
        int got = wm_wait_event(&e, 100);
        if (got < 0) {
            err = got;
            break;
        }
        if (got == 0 || e.window != w)
            continue;
        if (e.type == WM_EVENT_CLOSE || e.type == WM_EVENT_GONE) {
            err = -ECANCELED;
            break;
        }
        if (e.type == WM_EVENT_RESIZE) {
            if (!make_pictures(s->width, s->height)) {
                err = -ENOMEM;
                break;
            }
            r->width = s->width;
            r->height = s->height;
        }
        if (e.type != WM_EVENT_FRAME)
            continue;                   /* (animating: the first comes at once) */
        if (!wm_window_ready(w)) {
            r->busy++;
            continue;
        }
        uint64_t t0 = now_ns();
        draw_frame(s, n);
        uint64_t t1 = now_ns();
        int p = wm_window_present(w, NULL, 0);
        uint64_t t2 = now_ns();
        if (p == -EBUSY) {
            r->busy++;
            continue;
        }
        if (p < 0) {
            err = p;
            break;
        }
        r->draw_ns += t1 - t0;
        r->present_ns += t2 - t1;
        n++;
    }
    r->elapsed_ns = now_ns() - start;
    r->frames = n;
    if (r->stats)
        r->stats = wm_desktop_stats(&r->after) == 0;
    wm_window_animate(w, false);
    wm_window_close(w);
    return r->error = err;
}

static double ms(uint64_t ns)
{
    return (double)ns / 1e6;
}

static void report(const char *name, const struct result *r)
{
    if (r->frames == 0) {
        printf("  %-6s no frames (%s)\n", name, r->error < 0 ? error_name(-r->error) : "none came");
        return;
    }
    double fps = (double)r->frames * 1e9 / (double)r->elapsed_ns;
    double draw = ms(r->draw_ns / r->frames), present = ms(r->present_ns / r->frames);
    printf("  %-6s %dx%d: %.1f frames/s; per frame: draw %.2f ms, present %.2f ms",
           name, (int)r->width, (int)r->height, fps, draw, present);
    double compose = 0, to_screen = 0;
    if (r->stats) {
        compose = ms(r->after.compose_ns_avg);
        to_screen = ms(r->after.copy_ns_avg);
        printf(", desktop %.2f ms (to screen %.2f ms, worst %.2f ms), missed %llu",
               compose, to_screen, ms(r->after.compose_ns_max),
               (unsigned long long)(r->after.missed - r->before.missed));
    }
    if (r->busy)
        printf(", %llu not ready", (unsigned long long)r->busy);
    printf("\n");
    /* The same costs for a 1920x1080 picture (per pixel), and what that
     * leaves: the program's part and the desktop's run side by side (two
     * processors), so the slower one sets the pace. */
    double scale = 1920.0 * 1080.0 / ((double)r->width * (double)r->height);
    double program = (draw + present) * scale, desktop = compose * scale;
    double slowest = program > desktop ? program : desktop;
    printf("         at 1920x1080: program %.2f ms, desktop %.2f ms a frame -> at most %.0f "
           "frames/s\n", program, desktop, slowest > 0 ? 1000.0 / slowest : 0.0);
}

/* ---------------------------------------------------------- self-test -- */

static bool note_says(const char *path, int value)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return false;
    int got = -1;
    bool ok = fscanf(f, "%d", &got) == 1 && got == value;
    fclose(f);
    return ok;
}

static void note_write(const char *path, int value)
{
    FILE *f = fopen(path, "w");
    if (f != NULL) {
        fprintf(f, "%d\n", value);
        fclose(f);
    }
}

/* Wait for an event of `type` on w (others are handled or dropped);
 * false after `ms` or when the window is gone. */
static bool wait_for(struct wm_window *w, enum wm_event_type type, uint64_t ms)
{
    uint64_t end = uptime_ms() + ms;
    while (uptime_ms() < end) {
        struct wm_event e;
        int got = wm_wait_event(&e, 50);
        if (got < 0)
            return false;
        if (got > 0 && (e.type == WM_EVENT_GONE || e.type == WM_EVENT_CLOSE))
            return false;
        if (got > 0 && e.type == type && e.window == w)
            return true;
    }
    return false;
}

static int selftest(void)
{
    int err = 0;
    struct wm_window *w = wm_window_open("muslframes", 1920, 1080, WM_FLAG_FLIP |
                                         WM_FLAG_RESIZABLE, NULL, &err);
    if (w == NULL) {
        printf("muslframes: no window: %s\n", error_name(-err));
        return 1;
    }
    struct gfx_surface *s = wm_window_surface(w);
    int resized = 0;
    for (int i = 0; i < COLOURS; i++) {
        if (i == FULL_SCREEN) {
            /* The whole screen: the answer is a resize to its size. */
            if (wm_window_set_fullscreen(w, true) != 0 || !wait_for(w, WM_EVENT_RESIZE, 5000)) {
                printf("muslframes: no full screen\n");
                return 7;
            }
            resized++;
        }
        /* Ready: the last flip was taken (the window's frame callback came
         * after it), so the back frame is ours. */
        uint64_t end = uptime_ms() + 5000;
        while (!wm_window_ready(w) && uptime_ms() < end) {
            struct wm_event e;
            wm_wait_event(&e, 20);
        }
        if (!wm_window_ready(w)) {
            printf("muslframes: never ready for colour %d\n", i);
            return 2;
        }
        gfx_clear(s, 0xFF000000u | colours[i]);
        if (wm_window_present(w, NULL, 0) != 0) {
            printf("muslframes: the flip of colour %d failed\n", i);
            return 3;
        }
        wm_window_request_frame(w);
        if (!wait_for(w, WM_EVENT_FRAME, 5000)) {
            printf("muslframes: no frame after colour %d\n", i);
            return 4;
        }
        note_write(SHOWN_FILE, i);
        /* The test looks at the screen, then says go on (it may maximize
         * the window first: a resize, a new buffer). */
        end = uptime_ms() + 30000;
        while (!note_says(NEXT_FILE, i) && uptime_ms() < end) {
            struct wm_event e;
            if (wm_wait_event(&e, 20) > 0 && e.type == WM_EVENT_RESIZE && e.window == w)
                resized++;
        }
        if (!note_says(NEXT_FILE, i)) {
            printf("muslframes: the test never said go on after colour %d\n", i);
            return 5;
        }
    }
    /* And back to the frame it had (maximized): another resize. */
    if (wm_window_set_fullscreen(w, false) != 0 || !wait_for(w, WM_EVENT_RESIZE, 5000)) {
        printf("muslframes: full screen never ended\n");
        return 8;
    }
    resized++;
    wm_window_close(w);
    printf("muslframes: %d colours flipped, %d resize(s)\n", COLOURS, resized);

    struct result plain, flip;
    int a = measure(WM_FLAG_RESIZABLE, 1, &plain);        /* (each one a new connection, */
    int b = measure(WM_FLAG_RESIZABLE | WM_FLAG_FLIP, 1, &flip);   /* made at once) */
    report("plain", &plain);
    report("flip", &flip);
    bool ok = a == 0 && b == 0 && plain.frames > 0 && flip.frames > 0;
    printf("muslframes: %s\n", ok ? "all checks passed" : "FAILED");
    return ok ? 0 : 6;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    unsigned seconds = 5;
    if (argc > 1) {
        seconds = (unsigned)atoi(argv[1]);
        if (seconds < 1 || seconds > 600) {
            fprintf(stderr, "usage: muslframes [seconds | --selftest]\n");
            return 2;
        }
    }
    struct result plain, flip;
    printf("muslframes: whole frames to the screen, %u s for each path\n", seconds);
    int err = measure(WM_FLAG_RESIZABLE, seconds, &plain);
    if (err < 0 && plain.frames == 0) {
        printf("muslframes: %s\n", error_name(-err));
        return 1;
    }
    report("plain", &plain);
    if (wm_standalone()) {
        printf("  (no desktop: the window is the screen; the flip needs the desktop)\n");
        return 0;
    }
    measure(WM_FLAG_RESIZABLE | WM_FLAG_FLIP, seconds, &flip);
    report("flip", &flip);
    if (plain.stats)
        printf("  screen refresh %u.%03u Hz\n", plain.after.refresh_mhz / 1000,
               plain.after.refresh_mhz % 1000);
    return 0;
}
