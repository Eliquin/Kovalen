/*
 * selftest.c - video --selftest and video --bench.
 *
 * --selftest [AVDIR [BADDIR]] (default /disk/Kovalen/av and
 * /disk/Kovalen/avbad, the test disk's clips: tests/make-video-clips.py,
 * tests/run-tests.sh) checks the player's engine without a window: the
 * same threads, queues, clock and sound stream as when it plays (the
 * stream muted: no sound card is needed - without one the kernel's null
 * output keeps the clock), only nobody looks at the pictures.
 *   1. subtitles without files: SRT (UTF-8, a byte-order mark, Latin-1,
 *      tags), ASS lines' styling, the .srt beside a file, overlaps;
 *   2. every clip of AVDIR/list.txt: opens (or, for the subtitle-only
 *      files, is refused with a sentence), plays a second on the sound
 *      clock - pictures come in order, scaled to BGRX by libswscale (8-
 *      and 10-bit) and not all one colour; the clock reaches a second -
 *      seeks to 0.5 s and back to the start (the first picture after
 *      each is where it should be), and plays out its end;
 *   3. the subtitle tracks (mov_text, SRT and ASS in MKV, WebVTT): each
 *      chosen in turn shows "Hello from Kovalen." at 0.5 s; S goes
 *      through the tracks and off;
 *   4. an .srt beside a copy of a clip (in /tmp), UTF-8 and then Latin-1:
 *      found, chosen, its text shown;
 *   5. every damaged clip in BADDIR, played as fast as it decodes: it
 *      opens or is refused, and ends by itself.
 * Prints "video selftest: all checks passed", exit 0; else what failed,
 * exit 1. Without clips (no ffmpeg on the build machine) only 1 runs.
 *
 * --bench FILE [SECONDS] [--scaler NAME] [--window]: see main.c.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <libavutil/cpu.h>
#include <libavutil/pixdesc.h>

/* video.h (pthread, FFmpeg) before kovalen.h: its lib/string.h makes
 * memcpy a macro, which would break the C library headers that follow. */
#include "video.h"
#include "kovalen.h"
#include "wm/wm.h"

#define AV_DIR_DEFAULT  "/disk/Kovalen/av"
#define BAD_DIR_DEFAULT "/disk/Kovalen/avbad"
#define TMP_DIR         "/tmp/video-selftest"
#define HELLO           "Hello from Kovalen."
#define WAIT_LIMIT_MS   30000           /* any one step, at most (QEMU is slow) */
#define BAD_LIMIT_MS    60000

static int failures;

#define CHECK(condition, ...)                                                    \
    do {                                                                         \
        if (!(condition)) {                                                      \
            printf("video selftest: FAILED at selftest.c:%d: %s: ", __LINE__,    \
                   #condition);                                                  \
            printf(__VA_ARGS__);                                                 \
            printf("\n");                                                        \
            failures++;                                                          \
        }                                                                        \
    } while (0)

static void nap_ms(unsigned ms)
{
    struct timespec ts = { 0, (long)ms * 1000000L };
    nanosleep(&ts, NULL);
}

static double seconds_now(void)
{
    return uptime_ns() / 1e9;
}

/* --------------------------------------------------------- 1. subtitles */

static void check_subtitle_parsing(void)
{
    struct sub_list l = { 0 };
    bool latin1 = true;
    static const char utf8[] =
        "\xEF\xBB\xBF" "1\r\n00:00:00,200 --> 00:00:00,900\r\n" HELLO "\r\n\r\n"
        "2\n00:00:01,000 --> 00:00:01,800\n<i>Second</i> line, with \xC3\xBCn\xC3\xAF.\n"
        "{\\an8}And a second row\n\n"
        "3\n00:00:01.500 --> 00:00:02.500\nOverlapping\n";
    CHECK(sub_parse_srt(&l, utf8, sizeof utf8 - 1, &latin1) == 3, "three cues");
    CHECK(!latin1, "UTF-8 seen as UTF-8");
    char text[256];
    CHECK(sub_list_text_at(&l, 0.5, text, sizeof text) > 0 && strcmp(text, HELLO) == 0,
          "at 0.5 s: \"%s\"", text);
    CHECK(sub_list_text_at(&l, 0.95, text, sizeof text) == 0, "nothing at 0.95 s");
    sub_list_text_at(&l, 1.2, text, sizeof text);
    CHECK(strcmp(text, "Second line, with \xC3\xBCn\xC3\xAF.\nAnd a second row") == 0,
          "tags out: \"%s\"", text);
    sub_list_text_at(&l, 1.6, text, sizeof text);
    CHECK(strstr(text, "Overlapping") != NULL && strstr(text, "Second") != NULL,
          "two at once: \"%s\"", text);
    sub_list_clear(&l);

    static const char west[] = "1\n00:00:01,000 --> 00:00:02,000\nGr\xFC\xDF" "e, \xE9t\xE9\n";
    CHECK(sub_parse_srt(&l, west, sizeof west - 1, &latin1) == 1 && latin1, "Latin-1 seen");
    sub_list_text_at(&l, 1.5, text, sizeof text);
    CHECK(strcmp(text, "Gr\xC3\xBC\xC3\x9F" "e, \xC3\xA9t\xC3\xA9") == 0, "Latin-1: \"%s\"", text);
    sub_list_clear(&l);
    CHECK(sub_parse_srt(&l, "nonsense\n\n", 10, NULL) == 0, "no cues");
    sub_list_clear(&l);

    sub_plain_text("0,0,Default,,0,0,0,,{\\i1}Hello{\\i0}, you\\Nthere\\hnow", true, text,
                   sizeof text);
    CHECK(strcmp(text, "Hello, you\nthere now") == 0, "ASS: \"%s\"", text);
    sub_plain_text("Dialogue: 0,0:00:00.20,0:00:00.90,Default,,0,0,0,," HELLO, true, text,
                   sizeof text);
    CHECK(strcmp(text, HELLO) == 0, "old ASS: \"%s\"", text);
    sub_plain_text("<b>Bold</b> plain", false, text, sizeof text);
    CHECK(strcmp(text, "Bold plain") == 0, "plain: \"%s\"", text);
    CHECK(sub_sidecar_path("/disk/Films/A film.2024.mkv", text, sizeof text) &&
          strcmp(text, "/disk/Films/A film.2024.srt") == 0, "sidecar: %s", text);
    CHECK(sub_sidecar_path("/disk/.hidden/film", text, sizeof text) &&
          strcmp(text, "/disk/.hidden/film.srt") == 0, "sidecar without dot: %s", text);
    CHECK(!sub_sidecar_path("/disk/a.srt", text, sizeof text), "an .srt has none");
    CHECK(sub_utf8_valid("\xC3\xA9", 2) && !sub_utf8_valid("\xE9t", 2), "UTF-8 check");
    printf("ok   subtitle parsing: SRT (UTF-8, BOM, Latin-1, tags), ASS, sidecar names\n");
}

/* ------------------------------------------------------------- 2. clips */

/* A picture scaled to a small BGRX image: not all one colour? */
static bool picture_has_content(struct scaler *sc, const AVFrame *frame)
{
    enum { W = 96, H = 72 };
    static uint32_t pixels[W * H];
    memset(pixels, 0, sizeof pixels);
    if (scale_into(sc, frame, pixels, W, W, H) < 0)
        return false;
    for (int i = 1; i < W * H; i++)
        if ((pixels[i] & 0xFFFFFF) != (pixels[0] & 0xFFFFFF))
            return true;
    return false;
}

struct play_result {
    long   pictures;                   /* taken off the queue, in order */
    bool   in_order;
    bool   content;
    double first_pts, last_pts;
    double reached;                    /* the clock's last value - start */
};

/* Play on the clock until position `until` (or the end, or the limit),
 * the pictures picked as the window would. */
static void play_until(struct engine *e, struct scaler *sc, double until, struct play_result *r,
                       struct picture *cur)
{
    memset(r, 0, sizeof *r);
    r->in_order = true;
    r->first_pts = NAN;
    double prev = -INFINITY;
    double limit = seconds_now() + WAIT_LIMIT_MS / 1000.0;
    for (;;) {
        double clock = engine_clock(e, uptime_ns());
        if (engine_pick(e, clock, cur)) {
            if (cur->pts <= prev)
                r->in_order = false;
            if (isnan(r->first_pts))
                r->first_pts = cur->pts - e->start;
            prev = cur->pts;
            r->last_pts = cur->pts - e->start;
            if (r->pictures++ % 8 == 0 && !r->content)
                r->content = picture_has_content(sc, cur->frame);
            cur->shown = true;
        }
        r->reached = clock - e->start;
        if (r->reached >= until || engine_ended(e) || seconds_now() > limit)
            break;
        nap_ms(4);
    }
}

/* After a seek: the first picture of the new place, and the clock. */
static double first_picture_after_seek(struct engine *e, struct picture *cur)
{
    double limit = seconds_now() + WAIT_LIMIT_MS / 1000.0;
    while (seconds_now() < limit) {
        int serial;
        pthread_mutex_lock(&e->lock);
        serial = e->serial;
        bool pending = e->seek_pending;
        pthread_mutex_unlock(&e->lock);
        if (!pending && engine_pick(e, engine_clock(e, uptime_ns()), cur) && cur->serial == serial)
            return cur->pts - e->start;
        nap_ms(4);
    }
    return NAN;
}

static void check_clip(const char *dir, const char *name)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    struct engine e;
    struct engine_options opt = { .volume = 0, .muted = true };
    char why[256];
    const char *dot = strrchr(name, '.');
    bool subs_only = dot && (strcmp(dot, ".srt") == 0 || strcmp(dot, ".ass") == 0);
    int before = failures;
    int err = engine_open(&e, path, &opt, false, why, sizeof why);
    if (subs_only) {
        CHECK(err < 0 && why[0] != '\0', "%s: refused with a sentence", name);
        if (err >= 0)
            engine_close(&e);
        else
            printf("ok   %s: refused: %s\n", name, why);
        return;
    }
    CHECK(err == 0, "%s opens: %s", name, why);
    if (err < 0)
        return;
    struct scaler sc = { .flags = SWS_BILINEAR };
    struct picture cur = { 0 };
    bool video = e.video_index >= 0;
    CHECK(e.audio_index >= 0, "%s has its sound", name);
    CHECK(e.duration > 1.5 && e.duration < 2.5, "%s: duration %.2f", name, e.duration);
    if (video)
        CHECK(e.width == 320 && e.height == 240, "%s: %dx%d", name, e.width, e.height);

    /* A second, on the sound's clock. */
    double t0 = seconds_now();
    struct play_result r;
    play_until(&e, &sc, 1.0, &r, &cur);
    double took = seconds_now() - t0;
    CHECK(r.reached >= 1.0, "%s: the clock reached %.2f s", name, r.reached);
    if (video) {
        CHECK(r.pictures >= 3 && r.in_order, "%s: %ld pictures, %s", name, r.pictures,
              r.in_order ? "in order" : "OUT OF ORDER");
        CHECK(r.first_pts < 0.05, "%s: first picture at %.3f", name, r.first_pts);
        CHECK(r.content, "%s: the pictures have something in them", name);
    }

    /* Seek to 0.5 s, and back to the start. */
    double at_half = NAN, at_start = NAN, clock_half = NAN;
    engine_seek(&e, 0.5);
    if (video) {
        at_half = first_picture_after_seek(&e, &cur);
        CHECK(at_half > 0.4 && at_half < 0.62, "%s: after a seek to 0.5 s, picture at %.3f",
              name, at_half);
    }
    for (double limit = seconds_now() + 10; seconds_now() < limit && engine_waiting(&e);)
        nap_ms(4);
    clock_half = engine_position(&e);
    CHECK(clock_half >= 0.45 && clock_half < 0.9, "%s: the clock after the seek: %.3f", name,
          clock_half);
    engine_seek(&e, 0);
    if (video) {
        at_start = first_picture_after_seek(&e, &cur);
        CHECK(at_start < 0.05, "%s: after a seek to 0, picture at %.3f", name, at_start);
    }

    /* The end: from 1.5 s it plays out and says so. */
    engine_seek(&e, 1.5);
    double end_limit = seconds_now() + WAIT_LIMIT_MS / 1000.0;
    bool ended = false;
    while (!ended && seconds_now() < end_limit) {
        engine_pick(&e, engine_clock(&e, uptime_ns()), &cur);
        ended = engine_ended(&e);
        nap_ms(5);
    }
    CHECK(ended, "%s: it ends", name);

    printf("%s %s: %s%s%s; %ld pictures in order in 1 s of clock (%.2f s, %ld dropped), "
               "seek 0.5 -> %.3f (clock %.3f), seek 0 -> %.3f, %s\n",
           failures == before ? "ok  " : "FAIL", name,
               video ? e.video_codec : "no video", e.audio_index >= 0 ? " + " : "",
               e.audio_index >= 0 ? e.audio_codec : "", r.pictures, took, e.dropped, at_half,
               clock_half, at_start, ended ? "ended" : "NOT ENDED");
    picture_release(&cur);
    scaler_free(&sc);
    engine_close(&e);
}

/* ----------------------------------------------------- 3. subtitle tracks */

/* The text shown at 0.5 s with subtitle choice `choice`. */
static void subtitle_at_half(struct engine *e, struct picture *cur, char *text, size_t size)
{
    text[0] = '\0';
    engine_seek(e, 0.3);
    double limit = seconds_now() + WAIT_LIMIT_MS / 1000.0;
    while (seconds_now() < limit) {
        double clock = engine_clock(e, uptime_ns());
        engine_pick(e, clock, cur);
        if (!engine_waiting(e) && clock - e->start >= 0.5) {
            engine_subtitle(e, clock, text, size);
            if (text[0] != '\0' || clock - e->start > 0.85)
                break;
        }
        nap_ms(4);
    }
}

static void check_subtitle_tracks(const char *dir, const char *name, int expect)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    struct engine e;
    struct engine_options opt = { .volume = 0, .muted = true };
    char why[256];
    if (engine_open(&e, path, &opt, false, why, sizeof why) < 0) {
        CHECK(false, "%s opens: %s", name, why);
        return;
    }
    struct picture cur = { 0 };
    CHECK(e.sub_count == expect, "%s: %d subtitle tracks", name, e.sub_count);
    for (int i = 0; i < e.sub_count; i++) {
        engine_choose_subtitle(&e, e.sub_tracks[i].index);
        char text[VIDEO_TEXT_MAX];
        subtitle_at_half(&e, &cur, text, sizeof text);
        CHECK(strcmp(text, HELLO) == 0, "%s, track %s: \"%s\"", name, e.sub_tracks[i].label,
              text);
        printf("%s %s: subtitles %s: \"%s\"\n", strcmp(text, HELLO) == 0 ? "ok  " : "FAIL", name, e.sub_tracks[i].label, text);
    }
    /* S: the tracks, then off, then the first again. */
    char said[160];
    int seen = 0;
    for (int i = 0; i <= e.sub_count; i++) {
        engine_next_subtitle(&e, said, sizeof said);
        seen += strstr(said, "off") != NULL;
    }
    CHECK(seen == 1, "%s: S comes to \"off\" once in a round", name);
    picture_release(&cur);
    engine_close(&e);
}

/* ------------------------------------------------------- 4. the .srt file */

static bool copy_file(const char *from, const char *to)
{
    FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
    bool ok = in != NULL && out != NULL;
    char buffer[16384];
    size_t n;
    while (ok && (n = fread(buffer, 1, sizeof buffer, in)) > 0)
        ok = fwrite(buffer, 1, n, out) == n;
    if (in)
        fclose(in);
    if (out && fclose(out) != 0)
        ok = false;
    return ok;
}

static bool write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL)
        return false;
    bool ok = fputs(text, f) >= 0;
    return fclose(f) == 0 && ok;
}

static void check_external_srt(const char *dir)
{
    char from[1024];
    snprintf(from, sizeof from, "%s/h264-aac.flv", dir);
    mkdir(TMP_DIR, 0755);
    bool ok = copy_file(from, TMP_DIR "/clip.flv");
    CHECK(ok, "copied h264-aac.flv to " TMP_DIR);
    if (!ok)
        return;
    static const char *const files[2] = {
        "1\n00:00:00,200 --> 00:00:00,900\nBeside the clip: \xC3\xBC\n",
        "1\n00:00:00,200 --> 00:00:00,900\nBeside the clip: \xFC\n",
    };
    for (int pass = 0; pass < 2; pass++) {
        CHECK(write_text(TMP_DIR "/clip.srt", files[pass]), "wrote clip.srt");
        struct engine e;
        struct engine_options opt = { .volume = 0, .muted = true };
        char why[256];
        if (engine_open(&e, TMP_DIR "/clip.flv", &opt, false, why, sizeof why) < 0) {
            CHECK(false, "clip.flv opens: %s", why);
            break;
        }
        struct picture cur = { 0 };
        CHECK(e.sub_choice == SUB_EXTERNAL, "the .srt is chosen by itself");
        CHECK(e.external_latin1 == (pass == 1), "its encoding: %s",
              e.external_latin1 ? "Latin-1" : "UTF-8");
        char text[VIDEO_TEXT_MAX];
        subtitle_at_half(&e, &cur, text, sizeof text);
        CHECK(strcmp(text, "Beside the clip: \xC3\xBC") == 0, "the .srt's text: \"%s\"", text);
        printf("ok   clip.flv with clip.srt (%s): \"%s\"\n", pass ? "Latin-1" : "UTF-8", text);
        picture_release(&cur);
        engine_close(&e);
    }
    remove(TMP_DIR "/clip.srt");
    remove(TMP_DIR "/clip.flv");
    rmdir(TMP_DIR);
}

/* --------------------------------------------------------- 5. damaged clips */

static void check_damaged(const char *dir)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        printf("video selftest: no %s: the damaged clips skipped\n", dir);
        return;
    }
    int files = 0, refused = 0;
    long pictures = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.')
            continue;
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, ent->d_name);
        files++;
        struct engine e;
        struct engine_options opt = { .fast = true };
        char why[256];
        if (engine_open(&e, path, &opt, false, why, sizeof why) < 0) {
            refused++;
            CHECK(why[0] != '\0', "%s: refused without a word", ent->d_name);
            continue;
        }
        struct scaler sc = { .flags = SWS_BILINEAR };
        struct picture cur = { 0 };
        double limit = seconds_now() + BAD_LIMIT_MS / 1000.0;
        long n = 0;
        bool ended = false;
        while (seconds_now() < limit) {
            if (engine_take(&e, &cur)) {
                if (n++ % 4 == 0)
                    picture_has_content(&sc, cur.frame);    /* the scaler survives it */
                continue;
            }
            if ((ended = engine_ended(&e)))
                break;
            nap_ms(2);
        }
        CHECK(ended, "%s: ends by itself", ent->d_name);
        pictures += n;
        picture_release(&cur);
        scaler_free(&sc);
        engine_close(&e);
    }
    closedir(d);
    CHECK(files > 0, "damaged clips in %s", dir);
    printf("ok   %d damaged clips each ended by itself (%d refused, %ld pictures decoded)\n",
           files, refused, pictures);
}

/* -------------------------------------------------------------- the run */

int video_selftest(int argc, char **argv)
{
    const char *av = argc >= 3 ? argv[2] : AV_DIR_DEFAULT;
    const char *bad = argc >= 4 ? argv[3] : BAD_DIR_DEFAULT;
    if (argc > 4) {
        fprintf(stderr, "usage: video --selftest [AVDIR [BADDIR]]\n");
        return 2;
    }
    printf("video selftest: %d processors\n", av_cpu_count());
    check_subtitle_parsing();

    char list_path[1024];
    snprintf(list_path, sizeof list_path, "%s/list.txt", av);
    FILE *list = fopen(list_path, "r");
    if (list == NULL) {
        printf("video selftest: no clips in %s (no ffmpeg on the build machine?): skipped\n",
               av);
    } else {
        char name[256];
        while (fgets(name, sizeof name, list) != NULL) {
            name[strcspn(name, "\r\n")] = '\0';
            if (name[0] == '\0' || name[0] == '#')
                continue;
            check_clip(av, name);
            fflush(stdout);
        }
        fclose(list);
        check_subtitle_tracks(av, "h264-aac-movtext.mp4", 1);
        check_subtitle_tracks(av, "h264-ac3-srt-ass.mkv", 2);
        check_subtitle_tracks(av, "vp8-vorbis-webvtt.webm", 1);
        check_external_srt(av);
        check_damaged(bad);
    }
    if (failures != 0) {
        printf("video selftest: %d checks FAILED\n", failures);
        return 1;
    }
    printf("video selftest: all checks passed\n");
    return 0;
}

/* ---------------------------------------------------------------- bench */

int video_bench(int argc, char **argv)
{
    const char *path = NULL;
    double seconds = 10;
    int scaler = SWS_BILINEAR;
    const char *scaler_name = "bilinear";
    bool windowed = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--scaler") == 0 && i + 1 < argc) {
            scaler_name = argv[++i];
            scaler = scaler_flags_for(scaler_name);
            if (scaler < 0) {
                fprintf(stderr, "video: unknown scaler %s (bilinear, fast, bicubic, point)\n",
                        scaler_name);
                return 2;
            }
        } else if (strcmp(argv[i], "--window") == 0) {
            windowed = true;
        } else if (path == NULL && argv[i][0] != '-') {
            path = argv[i];
        } else if (argv[i][0] >= '0' && argv[i][0] <= '9') {
            seconds = atof(argv[i]);
        } else {
            fprintf(stderr, "usage: video --bench FILE [SECONDS] [--scaler NAME] [--window]\n");
            return 2;
        }
    }
    if (path == NULL) {
        fprintf(stderr, "usage: video --bench FILE [SECONDS] [--scaler NAME] [--window]\n");
        return 2;
    }
    struct engine e;
    struct engine_options opt = { .fast = true, .no_audio = true };
    char why[256];
    if (engine_open(&e, path, &opt, false, why, sizeof why) < 0) {
        fprintf(stderr, "video: %s: %s\n", path, why);
        return 1;
    }
    if (e.video_index < 0) {
        fprintf(stderr, "video: %s: no video to measure\n", path);
        engine_close(&e);
        return 1;
    }
    double fps_file = e.frame_duration > 0 ? 1 / e.frame_duration : 0;
    printf("video bench: %s\n  %s %dx%d %s, %.3f pictures/s; %d processors, decoder threads %d "
           "(%s); scaler %s\n", path, e.video_codec, e.width, e.height,
           av_get_pix_fmt_name(e.vdec->pix_fmt), fps_file, av_cpu_count(), e.vdec->thread_count,
           e.vdec->active_thread_type == FF_THREAD_FRAME ? "frame threads"
           : e.vdec->active_thread_type == FF_THREAD_SLICE ? "slice threads" : "one thread",
           scaler_name);

    /* The window: full screen (the size films are watched at) unless
     * --window; without a desktop or screen, scaling goes to memory. */
    int err = 0;
    struct wm_window *w = wm_window_open("Video Player - bench", 1280, 720,
                                         WM_FLAG_RESIZABLE | WM_FLAG_FLIP, "video", &err);
    if (w != NULL && !windowed) {
        wm_window_set_fullscreen(w, true);
        /* Wait for the resize to the screen. */
        for (double limit = seconds_now() + 3; seconds_now() < limit;) {
            struct wm_event ev;
            if (wm_wait_event(&ev, 50) > 0 && ev.type == WM_EVENT_RESIZE)
                break;
        }
    }
    int32_t out_w = 1920, out_h = 1080;
    uint32_t *memory = NULL;
    if (w != NULL) {
        struct gfx_surface *s = wm_window_surface(w);
        out_w = s->width;
        out_h = s->height;
    } else {
        printf("  (no window: %s; the pictures are scaled into memory, %dx%d)\n",
               error_name(-err), (int)out_w, (int)out_h);
    }

    struct scaler sc = { .flags = scaler };
    struct picture cur = { 0 };
    for (int pass = 0; pass < 2; pass++) {
        bool full = pass == 1;
        engine_seek(&e, 0);
        long pictures = 0, presented = 0, scaled = 0;
        double scale_time = 0, start = seconds_now();
        bool stop = false;
        while (!stop) {
            if (w != NULL) {
                struct wm_event ev;
                while (wm_wait_event(&ev, 0) > 0) {
                    if (ev.type == WM_EVENT_CLOSE || ev.type == WM_EVENT_GONE ||
                        (ev.type == WM_EVENT_KEY && ev.input.action != KEY_ACTION_RELEASE &&
                         (ev.input.key == KEY_ESCAPE || ev.input.key == KEY_Q)))
                        stop = true;
                }
            }
            double elapsed = seconds_now() - start;
            if (seconds > 0 && elapsed >= (full ? seconds : seconds / 2))
                break;
            if (!engine_take(&e, &cur)) {
                if (engine_ended(&e)) {
                    if (seconds <= 0)
                        break;
                    engine_seek(&e, 0);                 /* round again */
                }
                nap_ms(1);
                continue;
            }
            pictures++;
            if (!full)
                continue;
            /* Into the window's free frame when it has one, else into
             * memory of the same size: every picture is scaled. */
            struct gfx_surface *s = w != NULL ? wm_window_surface(w) : NULL;
            bool ready = w != NULL && wm_window_ready(w);
            int32_t sw = s ? s->width : out_w, sh = s ? s->height : out_h;
            if (!ready && (memory == NULL || sw != out_w || sh != out_h)) {
                free(memory);
                out_w = sw;
                out_h = sh;
                memory = malloc((size_t)out_w * out_h * 4);
                if (memory == NULL)
                    break;
            }
            int32_t x, y, pw, ph;
            picture_fit(cur.frame, e.sar, sw, sh, &x, &y, &pw, &ph);
            uint32_t *base = ready ? s->pixels : memory;
            int32_t stride = ready ? s->stride : out_w;
            double t0 = seconds_now();
            if (scale_into(&sc, cur.frame, base + (size_t)y * stride + x, stride, pw, ph) >= 0)
                scaled++;
            scale_time += seconds_now() - t0;
            if (ready && wm_window_present(w, NULL, 0) == 0)
                presented++;
        }
        double elapsed = seconds_now() - start;
        double fps = elapsed > 0 ? pictures / elapsed : 0;
        if (!full) {
            printf("  decode:                 %6ld pictures in %6.2f s = %8.2f pictures/s",
                   pictures, elapsed, fps);
        } else {
            printf("  decode + scale + present: %4ld pictures in %6.2f s = %8.2f pictures/s",
                   pictures, elapsed, fps);
        }
        if (fps_file > 0)
            printf(", %.2fx real time", fps / fps_file);
        printf("\n");
        if (full) {
            double ms = scaled > 0 ? scale_time * 1000 / scaled : 0;
            printf("    scale to %dx%d (%s): %.2f ms a picture (%.0f pictures/s alone)\n",
                   (int)out_w, (int)out_h, scaler_name, ms, ms > 0 ? 1000 / ms : 0);
            printf("    presented: %ld frames = %.2f frames/s (the desktop shows at most one a "
                   "refresh)\n", presented, elapsed > 0 ? presented / elapsed : 0);
        }
        fflush(stdout);
    }
    picture_release(&cur);
    scaler_free(&sc);
    free(memory);
    engine_close(&e);
    if (w != NULL)
        wm_window_close(w);
    return 0;
}
