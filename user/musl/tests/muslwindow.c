/*
 * muslwindow.c - a musl program with a Kovalen window and sound (docs/MUSL.md
 * section 3.1, "the bridge").
 *
 * Built with tools/kovalen-musl-gcc against musl's headers and linked with
 * libkovalen-musl.a: Kovalen's window client (wm/wm.h), drawing library
 * (gfx/gfx.h), look and one-line field (look/), and sound helpers, compiled
 * for musl. musl does the C library (printf, malloc, fopen, pthreads); the
 * bridge does windows, shared memory and sound through Kovalen's own calls.
 *
 *   muslwindow             a window to try: type into the field, click
 *                          (a dot where you clicked), resize, Space plays a
 *                          tone, Esc or the X closes it
 *   muslwindow --selftest  the same window for the kernel's test
 *                          (src/proc/musl_test.c, musl_window_*): it says
 *                          it is ready in /tmp/muslwindow.ready, the test
 *                          types "kv", maximizes the window (Super+Up),
 *                          clicks its middle and closes it (Alt+F4); on
 *                          the close it checks it saw all of that, plays a
 *                          short tone and waits until it was heard. Exit
 *                          code 0, or the bits of what was missing.
 *   muslwindow --clock     the sound clock through SYS_AUDIO, as a video
 *                          player would use it (abi/audio.h, "A/V SYNC"):
 *                          it advances at the stream's rate, stands still
 *                          while paused, and after a flush the next sound
 *                          starts where the timeline says. Prints how
 *                          closely the position follows the clock.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kovalen.h"
#include "wm/wm.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "look/look.h"
#include "look/edit.h"

#define READY_FILE      "/tmp/muslwindow.ready"
#define RESIZED_FILE    "/tmp/muslwindow.resized"

/* --selftest's findings: the bits of the exit code for what is missing. */
#define MISSED_TEXT     (1 << 0)        /* "kv" was not typed in the field  */
#define MISSED_RESIZE   (1 << 1)        /* no bigger size came              */
#define MISSED_CLICK    (1 << 2)        /* no left click inside             */
#define MISSED_SOUND    (1 << 3)        /* the tone was not heard in full   */
#define MISSED_TIME     (1 << 4)        /* the test never closed it         */
#define FAILED_START    (1 << 5)        /* no window at all                 */

static struct {
    struct wm_window *window;
    struct look_edit  field;
    char              text[64];
    int32_t           width, height;
    int32_t           click_x, click_y; /* the last left click (-1: none)  */
    bool              resized, clicked;
    unsigned          keys, frames;
    int               tone_stream;      /* -1 until Space or the self-test  */
} app = { .click_x = -1, .click_y = -1, .tone_stream = -1 };

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");         /* musl's stdio, beside the window */
    if (f != NULL) {
        fputs(text, f);
        fclose(f);
    }
}

static struct gfx_rect field_rect(void)
{
    return gfx_rect_make(20, 64, app.width - 40 > 120 ? app.width - 40 : 120, LOOK_FIELD_H);
}

static void draw(void)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    gfx_clear(s, LOOK_WINDOW);
    gfx_draw_text(s, look_font(LOOK_FONT_TITLE), 20, 18, "Hello from musl", LOOK_TEXT);
    look_edit_draw(s, field_rect(), &app.field, "Type here", LOOK_FOCUS);

    /* Shapes: a card with a gradient, circles, a smooth line. */
    struct gfx_rect card = gfx_rect_make(20, 110, 220, 120);
    look_card(s, card);
    gfx_fill_gradient(s, gfx_rect_inset(card, 12), LOOK_ACCENT, gfx_rgb(0x8E, 0x44, 0xAD),
                      GFX_HORIZONTAL);
    gfx_fill_circle(s, 300, 150, 30, LOOK_GOOD);
    gfx_draw_circle(s, 300, 150, 40, 2, LOOK_WARNING);
    gfx_draw_line_smooth(s, 260, 220, 360, 120, 2, LOOK_DANGER);

    char line[128];
    snprintf(line, sizeof line, "%dx%d   keys %u   frames %u   %s", (int)app.width,
             (int)app.height, app.keys, app.frames,
             wm_standalone() ? "alone on the screen" : "on the desktop");
    gfx_draw_text(s, look_font(LOOK_FONT_SMALL), 20, app.height - 24, line, LOOK_TEXT_2);
    if (app.click_x >= 0)
        gfx_fill_circle(s, (float)app.click_x, (float)app.click_y, 5, LOOK_TEXT);
    wm_window_present(app.window, NULL, 0);
}

/* ---------------------------------------------------------------- sound -- */

/* 0.25 s of a 660 Hz tone into a stream of our own (opened once). */
static int play_tone(void)
{
    enum { FRAMES = 12000 };
    if (app.tone_stream < 0) {
        app.tone_stream = audio_stream_open_simple(2, AUDIO_SAMPLE_RATE);
        if (app.tone_stream < 0)
            return app.tone_stream;
    }
    int16_t *tone = malloc(FRAMES * 4);
    if (tone == NULL)
        return -ENOMEM;
    audio_make_tone(tone, FRAMES, 660, 6000);
    long taken = audio_stream_write(app.tone_stream, tone, FRAMES * 4, AUDIO_WRITE_WAIT);
    free(tone);
    return taken == FRAMES * 4 ? 0 : taken < 0 ? (int)taken : -EIO;
}

/* The tone was heard to its last frame (the clock says so). */
static bool tone_heard(void)
{
    if (play_tone() < 0 || audio_stream_drain(app.tone_stream, 5000) != 0)
        return false;
    struct audio_stream_status st;
    return audio_stream_status(app.tone_stream, &st) == 0 &&
           st.played_frames == st.written_frames && st.written_frames > 0 &&
           (st.flags & AUDIO_STREAM_FLAG_DRAINED);
}

/* -------------------------------------------------------------- the window -- */

/* Handle one event; false when the window should close. */
static bool handle(const struct wm_event *e, bool selftest)
{
    switch (e->type) {
    case WM_EVENT_CLOSE:
    case WM_EVENT_GONE:
        return false;
    case WM_EVENT_RESIZE:
        if (e->width > app.width && e->height > app.height)
            app.resized = true;
        app.width = e->width;
        app.height = e->height;
        draw();
        if (selftest && app.resized)
            write_file(RESIZED_FILE, "resized\n");
        break;
    case WM_EVENT_KEY:
        if (e->input.action == KEY_ACTION_RELEASE)
            break;
        app.keys++;
        if (e->input.key == KEY_ESCAPE && !selftest)
            return false;
        if (e->input.key == KEY_SPACE && !selftest) {
            play_tone();
            break;
        }
        look_edit_key(&app.field, &e->input);
        draw();
        break;
    case WM_EVENT_POINTER:
        if ((e->input.changed & BUTTON_LEFT) && (e->input.buttons & BUTTON_LEFT) &&
            e->input.x >= 0 && e->input.y >= 0 && e->input.x < app.width &&
            e->input.y < app.height) {
            app.clicked = true;
            app.click_x = e->input.x;
            app.click_y = e->input.y;
            draw();
        }
        break;
    case WM_EVENT_FRAME:
        app.frames++;
        break;
    default:
        break;
    }
    return true;
}

static int run_window(bool selftest)
{
    look_edit_init(&app.field, app.text, sizeof app.text, 0, "");
    app.width = 420;
    app.height = 300;
    int err = 0;
    app.window = wm_window_open("musl window", app.width, app.height, WM_FLAG_RESIZABLE,
                                NULL, &err);
    if (app.window == NULL) {
        fprintf(stderr, "muslwindow: no window: %s\n", error_name(-err));
        return FAILED_START;
    }
    struct gfx_surface *s = wm_window_surface(app.window);
    app.width = s->width;
    app.height = s->height;
    draw();
    wm_window_request_frame(app.window);
    if (selftest)
        write_file(READY_FILE, "ready\n");

    /* The self-test gives up after a minute, so a broken desktop can't
     * hang the kernel's test. */
    uint64_t deadline = uptime_ms() + 60000;
    bool closed = false;
    while (!closed) {
        uint64_t now = uptime_ms();
        if (selftest && now >= deadline)
            break;
        struct wm_event e;
        int got = wm_wait_event(&e, selftest ? deadline - now : TIMEOUT_FOREVER);
        if (got < 0)
            break;
        if (got > 0 && !handle(&e, selftest))
            closed = true;
    }

    int missed = 0;
    if (selftest) {
        if (!closed)
            missed |= MISSED_TIME;
        if (strcmp(app.text, "kv") != 0)
            missed |= MISSED_TEXT;
        if (!app.resized)
            missed |= MISSED_RESIZE;
        if (!app.clicked)
            missed |= MISSED_CLICK;
        if (!tone_heard())
            missed |= MISSED_SOUND;
        printf("muslwindow: text \"%s\", %dx%d, click at %d,%d, %u keys, %u frames: %s (%d)\n",
               app.text, (int)app.width, (int)app.height, (int)app.click_x, (int)app.click_y,
               app.keys, app.frames, missed == 0 ? "all checks passed" : "FAILED", missed);
    } else if (app.tone_stream >= 0) {
        audio_stream_drain(app.tone_stream, 2000);
    }
    if (app.tone_stream >= 0)
        handle_close(app.tone_stream);
    wm_window_close(app.window);
    return missed;
}

/* --------------------------------------------------------------- the clock -- */

static int clock_failures;

#define CLOCK_CHECK(condition)                                                \
    do {                                                                      \
        if (!(condition)) {                                                   \
            printf("muslwindow --clock: FAILED %s (line %d)\n", #condition, __LINE__); \
            clock_failures++;                                                 \
        }                                                                     \
    } while (0)

/* Keep the stream about half full: write what fits of `piece`. */
static void top_up(int stream, const int16_t *piece, size_t frames)
{
    struct audio_stream_status st;
    if (audio_stream_status(stream, &st) < 0)
        return;
    size_t want = st.buffer_frames / 2 > st.queued_frames ? st.buffer_frames / 2 - st.queued_frames
                                                          : 0;
    while (want > 0) {
        size_t n = want < frames ? want : frames;
        if (audio_stream_write(stream, piece, n * 4, 0) <= 0)
            break;
        want -= n;
    }
}

static void wait_ms_feeding(int stream, const int16_t *piece, size_t frames, unsigned ms)
{
    uint64_t end = uptime_ms() + ms;
    while (uptime_ms() < end) {
        top_up(stream, piece, frames);
        sleep_ms(10);
    }
}

static int run_clock(void)
{
    enum { RATE = 44100, PIECE = 2205 };            /* 50 ms pieces */
    struct audio_stream_config config = {
        .format = AUDIO_FORMAT_S16, .channels = 2, .rate = RATE, .buffer_ms = 400,
        .volume = 5,                                /* quiet: it is a test */
    };
    int stream = audio_stream_open(&config);
    if (stream < 0) {
        printf("muslwindow --clock: no stream: %s\n", error_name(-stream));
        return 1;
    }
    int16_t *piece = calloc(PIECE, 4);
    if (piece == NULL)
        return 1;
    for (int i = 0; i < PIECE; i++)                 /* a quiet 441 Hz square */
        piece[2 * i] = piece[2 * i + 1] = (int16_t)((i / 50) % 2 ? 300 : -300);

    /* 1. It advances at the stream's rate (within 5 %; QEMU's DMA
     *    position moves in steps, and both clocks are read late at times). */
    wait_ms_feeding(stream, piece, PIECE, 300);     /* settle */
    uint64_t p0, t0, p1, t1;
    struct audio_stream_status st;
    CLOCK_CHECK(audio_stream_position(stream, &p0, &t0, &st) == 0);
    bool no_device = (st.flags & AUDIO_STREAM_FLAG_NO_DEVICE) != 0;
    /* ...and how far each reading strays from a straight line: sample
     * every 5 ms for 1.5 s; the deviation from the rate's line through the
     * first sample, at the worst. */
    int64_t worst_ahead = 0, worst_behind = 0;
    uint64_t samples = 0;
    uint64_t end = t0 + 1500000000ull;
    for (;;) {
        top_up(stream, piece, PIECE);
        sleep_ms(5);
        uint64_t p, t;
        if (audio_stream_position(stream, &p, &t, NULL) < 0)
            break;
        int64_t expect = (int64_t)p0 + (int64_t)((t - t0) * RATE / 1000000000ull);
        int64_t off = (int64_t)p - expect;
        if (off > worst_ahead) worst_ahead = off;
        if (off < worst_behind) worst_behind = off;
        samples++;
        if (t >= end)
            break;
    }
    CLOCK_CHECK(audio_stream_position(stream, &p1, &t1, &st) == 0);
    uint64_t rate = t1 > t0 ? (p1 - p0) * 1000000000ull / (t1 - t0) : 0;
    printf("muslwindow --clock: %s; %llu frames/s against %u; %llu readings, from %.2f ms "
           "behind to %.2f ms ahead of the line; latency %.1f ms; underruns %u\n",
           no_device ? "no sound device (the null output)" : "the sound device",
           (unsigned long long)rate, RATE, (unsigned long long)samples,
           -worst_behind * 1000.0 / RATE, worst_ahead * 1000.0 / RATE,
           st.latency_ns / 1e6, st.underruns);
    CLOCK_CHECK(rate > RATE * 95 / 100 && rate < RATE * 105 / 100);
    CLOCK_CHECK(st.flags & AUDIO_STREAM_FLAG_PLAYING);
    CLOCK_CHECK(st.latency_ns > 0 && st.latency_ns < 1000000000ull);

    /* 2. Pause: the clock stands still (after the 5 ms fade and what the
     *    device already had), and goes on from there. */
    CLOCK_CHECK(audio_stream_pause(stream, true) == 0);
    sleep_ms(120);
    uint64_t a, b;
    CLOCK_CHECK(audio_stream_position(stream, &a, NULL, &st) == 0);
    CLOCK_CHECK(st.flags & AUDIO_STREAM_FLAG_PAUSED);
    sleep_ms(200);
    CLOCK_CHECK(audio_stream_position(stream, &b, NULL, NULL) == 0);
    CLOCK_CHECK(a == b);
    CLOCK_CHECK(audio_stream_pause(stream, false) == 0);
    wait_ms_feeding(stream, piece, PIECE, 150);
    CLOCK_CHECK(audio_stream_position(stream, &b, NULL, NULL) == 0);
    CLOCK_CHECK(b > a);

    /* 3. Flush, as a seek does: what was queued is thrown away at once;
     *    the position of the new sound starts at the frames written at the
     *    flush (W) and stays at or below 0 until the new sound is heard. */
    long dropped = audio_stream_flush(stream, 0);
    CLOCK_CHECK(dropped > 0);
    CLOCK_CHECK(audio_stream_status(stream, &st) == 0);
    uint64_t w = st.written_frames;
    CLOCK_CHECK(st.queued_frames < RATE / 10);      /* only the fade and the lead */
    uint64_t at_flush;
    CLOCK_CHECK(audio_stream_position(stream, &at_flush, NULL, NULL) == 0);
    CLOCK_CHECK(at_flush <= w);
    /* The new sound: 0.5 s, then drained. Every frame of it is heard, so
     * the position ends exactly at W + 0.5 s. */
    for (int i = 0; i < 10; i++)
        CLOCK_CHECK(audio_stream_write(stream, piece, PIECE * 4, AUDIO_WRITE_WAIT) == PIECE * 4);
    CLOCK_CHECK(audio_stream_drain(stream, 5000) == 0);
    uint64_t done;
    CLOCK_CHECK(audio_stream_position(stream, &done, NULL, &st) == 0);
    CLOCK_CHECK(done == w + 10 * PIECE);
    CLOCK_CHECK(st.played_frames + st.dropped_frames == st.written_frames);
    CLOCK_CHECK(st.queued_frames == 0 && (st.flags & AUDIO_STREAM_FLAG_DRAINED));
    /* Drained: the position holds. */
    sleep_ms(50);
    CLOCK_CHECK(audio_stream_position(stream, &b, NULL, NULL) == 0);
    CLOCK_CHECK(b == done);

    handle_close(stream);
    free(piece);
    printf("muslwindow --clock: %s\n", clock_failures == 0 ? "all checks passed" : "FAILED");
    return clock_failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--clock") == 0)
        return run_clock();
    bool selftest = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    if (argc > 1 && !selftest) {
        fprintf(stderr, "usage: muslwindow [--selftest | --clock]\n");
        return 2;
    }
    return run_window(selftest);
}
