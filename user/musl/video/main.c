/*
 * video - the Video Player: plays films and series (simple and basic; a
 * full player comes later, on the new toolkit, docs/TOOLKIT.md).
 *
 *   video                  the window with an "Open..." button
 *   video FILE             play FILE (Files opens videos this way)
 *   video --selftest       check the player without a window or a sound
 *                          card: every clip of the test disk
 *                          (/disk/Kovalen/av) played for a second, its
 *                          pictures in order, seeking, subtitles (the
 *                          file's tracks and an .srt beside it), the
 *                          damaged clips (/disk/Kovalen/avbad) ending by
 *                          themselves; exit code 0 when all pass (the
 *                          kernel tests run it)
 *   video --selftest window FILE
 *                          the window test (src/proc/video_test.c): plays
 *                          FILE in full screen, pauses after a second and
 *                          says which pixel it drew where
 *   video --bench FILE [SECONDS] [--scaler NAME] [--window]
 *                          as fast as it goes, no clock and no sound: the
 *                          pictures decoded per second, then decoded,
 *                          scaled into the window (full screen unless
 *                          --window) and presented; prints each stage's
 *                          speed. NAME: bilinear (the default), fast,
 *                          bicubic, point
 *   video --help           this
 *
 * WHAT IT PLAYS: what FFmpeg's build here has (docs/MUSL.md 8.5): MKV,
 * WebM, MP4/MOV, AVI, MPEG-TS, MPEG-PS, Ogg, FLV, ASF; H.264, HEVC, VP8,
 * VP9, AV1 (dav1d), MPEG-1/2/4, Theora, MJPEG; AAC, AC-3, E-AC-3, DTS,
 * TrueHD, MP3, MP2, Opus, Vorbis, FLAC, ALAC, WMA v2, PCM. 8- and 10-bit
 * pictures. Surround sound is mixed down to stereo. Subtitles: the file's
 * text tracks (SRT, ASS/SSA without their styling, WebVTT, mov_text) and
 * FILE.srt beside FILE (UTF-8 or Latin-1), shown at the bottom, outlined;
 * picture subtitles (PGS, DVD) are not shown yet.
 *
 * THE WINDOW: the picture, as large as fits with its shape kept (black
 * bars). Moving the mouse shows the controls at the bottom - play/pause,
 * the seek bar (click or drag), the time, mute and volume, full screen -
 * and they hide after 2 s while playing. Double-click the picture for
 * full screen.
 *
 * KEYS
 *   Space play/pause           Left/Right 5 s back/on   Shift+Left/Right 60 s
 *   Up/Down volume (or the wheel)                      M mute
 *   F, F11 or double-click full screen                 Esc leaves it
 *   A next sound track         S next subtitles (the file's, the .srt, off)
 *   Home from the start        Ctrl+O open             Q or Ctrl+Q quit
 *
 * SETTINGS (res/defaults/video.conf, yours in /config/video.conf): the
 * window's size, the volume and mute (the player's own stream: the
 * system's volume is the panel's), the scaler, and where the last few
 * files were stopped - opening one again goes on from there (Home starts
 * it over).
 *
 * HOW: a musl program (docs/MUSL.md 3.1: Kovalen's window, drawing and
 * sound through libkovalen-musl.a) linked with FFmpeg's libraries.
 * engine.c has the threads and the clock, view.c the picture, subs.c
 * the subtitles, selftest.c the checks and the benchmark.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* video.h (pthread, FFmpeg) before kovalen.h: its lib/string.h makes
 * memcpy a macro, which would break the C library headers that follow. */
#include "video.h"
#include "kovalen.h"
#include "settings.h"
#include "wm/wm.h"
#include "gfx/font.h"
#include "look/look.h"
#include "look/edit.h"

int video_selftest(int argc, char **argv);
int video_bench(int argc, char **argv);

#define TITLE            "Video Player"
#define WINDOW_W_DEFAULT 960
#define WINDOW_H_DEFAULT 600
#define WINDOW_W_MIN     360
#define WINDOW_H_MIN     240
#define CONTROLS_MS      2000       /* the controls hide after this while playing */
#define OSD_MS           2500       /* a message at the top left                  */
#define DOUBLE_CLICK_MS  450
#define SEEK_STEP        5.0
#define SEEK_BIG_STEP    60.0
#define DRAG_SEEK_MS     150        /* dragging the seek bar seeks this often     */
#define RESUME_MAX       8          /* files whose place is remembered            */
#define RESUME_MIN_S     10.0       /* closer than this to either end: start over */
#define BAR_H            76
#define WINDOW_TEST_FILE "/tmp/video.shown"

enum hit { HIT_NONE, HIT_PICTURE, HIT_BAR, HIT_SEEK, HIT_PLAY, HIT_MUTE, HIT_VOLUME,
           HIT_FULLSCREEN, HIT_OPEN, HIT_DIALOG_OPEN, HIT_DIALOG_CANCEL, HIT_DIALOG_FIELD };

struct layout {
    struct gfx_rect bar, seek, play, time, mute, volume, fullscreen;
    struct gfx_rect open;                           /* the empty window's button */
    struct gfx_rect dialog, field, dialog_open, dialog_cancel;
};

static struct {
    struct wm_window *window;
    int32_t           width, height;
    bool              fullscreen;
    struct settings  *prefs;
    bool              quit;

    bool              loaded;                       /* a file is open            */
    struct engine     engine;
    char              path[1024];
    char              error[320];                   /* shown instead of a picture */
    struct picture    cur;
    struct scaler     scaler;
    bool              paused, ended;
    unsigned          volume;
    bool              muted;

    uint64_t          motion_ms;                    /* the pointer last moved     */
    bool              controls;                     /* shown now                  */
    int32_t           mouse_x, mouse_y;
    enum hit          hot, pressed;
    bool              seek_dragging, volume_dragging;
    double            seek_preview;
    uint64_t          seek_sent_ms;
    uint64_t          click_ms;
    int32_t           click_x, click_y;
    long              shown_second;

    char              osd[200];
    uint64_t          osd_until;

    bool              dialog;
    char              field_text[1024];
    struct look_edit  field;
    char              problem[200];

    bool              dirty, frame_wanted, animating;
    bool              warned_bitmap;

    /* video --selftest window */
    bool              test;
    int               test_stage;                   /* 0 playing, 1 pausing, 2 done */
    long              test_presented;
    double            test_last_pts;
    bool              test_order_broken;
} app;

static uint64_t now_ms(void)
{
    return uptime_ms();
}

static void invalidate(void)
{
    app.dirty = true;
}

static void osd(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.osd, sizeof app.osd, format, args);
    va_end(args);
    app.osd_until = now_ms() + OSD_MS;
    invalidate();
}

static void format_time(double seconds, bool hours, char *out, size_t size)
{
    /* Under 100 hours (a stream's nonsense duration stops there). */
    unsigned s = seconds <= 0 ? 0 : seconds >= 359999 ? 359999 : (unsigned)seconds;
    if (hours || s >= 3600)
        snprintf(out, size, "%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
    else
        snprintf(out, size, "%u:%02u", s / 60, s % 60);
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* ------------------------------------------------------------ settings */

static void save_volume(void)
{
    if (app.prefs == NULL)
        return;
    if (settings_get_int(app.prefs, "player", "volume", 100) != app.volume)
        settings_set_int(app.prefs, "player", "volume", app.volume);
    if (settings_get_bool(app.prefs, "player", "muted", false) != app.muted)
        settings_set_bool(app.prefs, "player", "muted", app.muted);
}

/* Where `path` was stopped (0: from the start). */
static double resume_position(const char *path)
{
    const char *files[RESUME_MAX], *positions[RESUME_MAX];
    size_t n = settings_get_list(app.prefs, "resume", "files", files, RESUME_MAX);
    size_t m = settings_get_list(app.prefs, "resume", "positions", positions, RESUME_MAX);
    for (size_t i = 0; i < n && i < m; i++)
        if (strcmp(files[i], path) == 0)
            return atof(positions[i]);
    return 0;
}

/* Remember where the open file is (or forget it, near either end). */
static void remember_position(void)
{
    if (!app.loaded || app.prefs == NULL || app.test)
        return;
    double at = engine_position(&app.engine), length = app.engine.duration;
    bool keep = !app.ended && at >= RESUME_MIN_S && (length <= 0 || at < length - RESUME_MIN_S);
    const char *files[RESUME_MAX], *positions[RESUME_MAX];
    size_t n = settings_get_list(app.prefs, "resume", "files", files, RESUME_MAX);
    size_t m = settings_get_list(app.prefs, "resume", "positions", positions, RESUME_MAX);
    if (m < n)
        n = m;
    /* Copies: the list's strings go when it is set. */
    static char keep_files[RESUME_MAX][1024], keep_pos[RESUME_MAX][24];
    const char *new_files[RESUME_MAX], *new_pos[RESUME_MAX];
    size_t count = 0;
    if (keep) {
        snprintf(keep_files[0], sizeof keep_files[0], "%s", app.path);
        snprintf(keep_pos[0], sizeof keep_pos[0], "%.1f", at);
        new_files[0] = keep_files[0];
        new_pos[0] = keep_pos[0];
        count = 1;
    }
    for (size_t i = 0; i < n && count < RESUME_MAX; i++) {
        if (strcmp(files[i], app.path) == 0)
            continue;
        snprintf(keep_files[count], sizeof keep_files[count], "%s", files[i]);
        snprintf(keep_pos[count], sizeof keep_pos[count], "%s", positions[i]);
        new_files[count] = keep_files[count];
        new_pos[count] = keep_pos[count];
        count++;
    }
    settings_set_list(app.prefs, "resume", "files", new_files, count);
    settings_set_list(app.prefs, "resume", "positions", new_pos, count);
}

static void save_settings(void)
{
    save_volume();
    remember_position();
    if (app.prefs != NULL && settings_dirty(app.prefs) && !app.test)
        settings_save(app.prefs);
}

/* ------------------------------------------------------------- the file */

static void set_title(void)
{
    char title[WM_TITLE_MAX];
    if (app.loaded || app.error[0])
        snprintf(title, sizeof title, "%.40s - " TITLE, base_name(app.path));
    else
        snprintf(title, sizeof title, TITLE);
    wm_window_set_title(app.window, title);
}

static void close_file(void)
{
    if (!app.loaded)
        return;
    save_settings();
    picture_release(&app.cur);
    engine_close(&app.engine);
    app.loaded = false;
}

static void open_file(const char *path)
{
    close_file();
    snprintf(app.path, sizeof app.path, "%s", path);
    app.error[0] = '\0';
    app.ended = false;
    app.paused = false;
    app.warned_bitmap = false;
    struct engine_options opt = { .volume = app.volume, .muted = app.muted };
    char why[256];
    if (engine_open(&app.engine, path, &opt, false, why, sizeof why) < 0) {
        snprintf(app.error, sizeof app.error, "%s can't be played. %s", base_name(path), why);
    } else {
        app.loaded = true;
        struct engine *e = &app.engine;
        if (e->video_missing)
            osd("The video (%s) can't be decoded here: only the sound plays.", e->video_codec);
        else if (e->audio_index < 0 && e->audio_codec[0])
            osd("The sound (%s) can't be decoded here: only the picture plays.", e->audio_codec);
        else if (e->sub_choice == SUB_EXTERNAL)
            osd("Subtitles: %s%s", base_name(path), e->external_latin1 ? " (.srt, Latin-1)"
                                                                       : " (.srt)");
        double at = app.test ? 0 : resume_position(path);
        if (at >= RESUME_MIN_S && (e->duration <= 0 || at < e->duration - RESUME_MIN_S)) {
            engine_seek(e, at);
            char t[24];
            format_time(at, false, t, sizeof t);
            osd("Going on from %s (Home: from the start)", t);
        }
    }
    app.motion_ms = now_ms();
    set_title();
    invalidate();
}

static void toggle_pause(void)
{
    if (!app.loaded)
        return;
    if (app.ended) {
        app.ended = false;
        engine_seek(&app.engine, 0);
        app.paused = false;
    } else {
        app.paused = !app.paused;
    }
    engine_pause(&app.engine, app.paused);
    invalidate();
}

static void seek_by(double delta)
{
    if (!app.loaded)
        return;
    double to = engine_position(&app.engine) + delta;
    if (app.engine.duration > 0 && to > app.engine.duration - 1)
        to = app.engine.duration - 1;
    if (to < 0)
        to = 0;
    app.ended = false;
    engine_seek(&app.engine, to);
    char t[24];
    format_time(to, app.engine.duration >= 3600, t, sizeof t);
    osd("%s %s", delta < 0 ? "Back to" : "On to", t);
}

static void set_volume(int volume, bool muted)
{
    app.volume = (unsigned)(volume < 0 ? 0 : volume > 100 ? 100 : volume);
    app.muted = muted;
    if (app.loaded)
        engine_volume(&app.engine, app.volume, app.muted);
    osd(app.muted ? "Muted" : "Volume %u%%", app.volume);
}

static void set_fullscreen(bool on)
{
    if (wm_window_set_fullscreen(app.window, on) == 0)
        app.fullscreen = on;
}

/* --------------------------------------------------------------- layout */

static void layout(struct layout *l)
{
    int32_t w = app.width, h = app.height;
    memset(l, 0, sizeof *l);
    l->bar = gfx_rect_make(0, h - BAR_H, w, BAR_H);
    l->seek = gfx_rect_make(16, l->bar.y + 8, w - 32, 24);
    l->play = gfx_rect_make(16, l->bar.y + 36, 36, 36);
    l->time = gfx_rect_make(l->play.x + l->play.w + 14, l->bar.y + 40, 190, 28);
    l->fullscreen = gfx_rect_make(w - 16 - 32, l->bar.y + 38, 32, 32);
    l->volume = gfx_rect_make(l->fullscreen.x - 14 - 100, l->bar.y + 40, 100, 28);
    l->mute = gfx_rect_make(l->volume.x - 38, l->bar.y + 38, 32, 32);
    if (l->mute.x < l->time.x + 120)                /* narrow: no volume slider */
        l->mute = l->volume = gfx_rect_make(0, 0, 0, 0);
    l->open = gfx_rect_make((w - 120) / 2, h / 2 + 30, 120, LOOK_BUTTON_H);
    int32_t dw = w - 40 < 520 ? w - 40 : 520;
    l->dialog = gfx_rect_make((w - dw) / 2, (h - 200) / 2, dw, 200);
    l->field = gfx_rect_make(l->dialog.x + 22, l->dialog.y + 92, dw - 44, LOOK_FIELD_H);
    l->dialog_open = gfx_rect_make(l->dialog.x + dw - 22 - 90, l->dialog.y + 200 - 22 - LOOK_BUTTON_H,
                                   90, LOOK_BUTTON_H);
    l->dialog_cancel = gfx_rect_make(l->dialog_open.x - 10 - 90, l->dialog_open.y, 90,
                                     LOOK_BUTTON_H);
}

static bool controls_wanted(void)
{
    if (!app.loaded || app.test)    /* the window test reads a bare picture */
        return false;
    if (app.paused || app.ended || app.seek_dragging || app.volume_dragging || app.dialog)
        return true;
    struct layout l;
    layout(&l);
    if (gfx_rect_contains(l.bar, app.mouse_x, app.mouse_y) && now_ms() - app.motion_ms < 60000)
        return true;
    return now_ms() - app.motion_ms < CONTROLS_MS;
}

static enum hit hit_test(int32_t x, int32_t y)
{
    struct layout l;
    layout(&l);
    if (app.dialog) {
        if (gfx_rect_contains(l.dialog_open, x, y))
            return HIT_DIALOG_OPEN;
        if (gfx_rect_contains(l.dialog_cancel, x, y))
            return HIT_DIALOG_CANCEL;
        if (gfx_rect_contains(l.field, x, y))
            return HIT_DIALOG_FIELD;
        return HIT_NONE;
    }
    if (!app.loaded)
        return gfx_rect_contains(l.open, x, y) ? HIT_OPEN : HIT_NONE;
    if (app.controls && gfx_rect_contains(l.bar, x, y)) {
        if (gfx_rect_contains(l.seek, x, y))
            return HIT_SEEK;
        if (gfx_rect_contains(l.play, x, y))
            return HIT_PLAY;
        if (gfx_rect_contains(l.mute, x, y))
            return HIT_MUTE;
        if (gfx_rect_contains(gfx_rect_make(l.volume.x - 4, l.volume.y, l.volume.w + 8,
                                            l.volume.h), x, y) && l.volume.w > 0)
            return HIT_VOLUME;
        if (gfx_rect_contains(l.fullscreen, x, y))
            return HIT_FULLSCREEN;
        return HIT_BAR;
    }
    return HIT_PICTURE;
}

/* -------------------------------------------------------------- drawing */

static uint32_t flags_of(enum hit h)
{
    return (app.hot == h ? LOOK_HOT : 0) | (app.pressed == h ? LOOK_DOWN : 0);
}

static void draw_controls(struct gfx_surface *s, const struct layout *l, double position)
{
    struct engine *e = &app.engine;
    /* A dark band, fading in from above so the picture shows through. */
    gfx_fill_gradient(s, gfx_rect_make(0, l->bar.y - 24, l->bar.w, 24), gfx_rgba(0, 0, 0, 0),
                      gfx_rgba(0x10, 0x10, 0x10, 0xB0), GFX_VERTICAL);
    gfx_fill_rect(s, l->bar, gfx_rgba(0x10, 0x10, 0x10, 0xD0));

    double length = e->duration;
    if (app.seek_dragging)
        position = app.seek_preview;
    uint32_t permille = length > 0 ? (uint32_t)(position * 1000 / length) : 0;
    if (permille > 1000)
        permille = 1000;
    look_slider(s, l->seek, permille, flags_of(HIT_SEEK) | (length > 0 ? 0 : LOOK_OFF) |
                (app.seek_dragging ? LOOK_DOWN : 0));

    struct gfx_rect p = l->play;
    uint32_t face = app.pressed == HIT_PLAY ? gfx_rgb(0xD0, 0xD0, 0xD0)
                  : app.hot == HIT_PLAY ? gfx_rgb(0xFF, 0xFF, 0xFF) : gfx_rgb(0xEE, 0xEE, 0xEE);
    gfx_fill_circle(s, p.x + p.w / 2.0f, p.y + p.h / 2.0f, p.w / 2.0f, face);
    bool playing = !app.paused && !app.ended;
    draw_icon(s, playing ? VIDEO_ICON_PAUSE : VIDEO_ICON_PLAY, p.x + 9 + (playing ? 0 : 1),
              p.y + 9, 18, gfx_rgb(0x18, 0x18, 0x18));

    char now[24], total[24], text[64];
    bool hours = length >= 3600;
    format_time(position, hours, now, sizeof now);
    if (length > 0) {
        format_time(length, hours, total, sizeof total);
        snprintf(text, sizeof text, "%s / %s", now, total);
    } else {
        snprintf(text, sizeof text, "%s", now);
    }
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), l->time, text, GFX_ALIGN_LEFT, LOOK_TEXT);

    if (l->mute.w > 0) {
        look_hover(s, l->mute, 8, flags_of(HIT_MUTE));
        draw_icon(s, VIDEO_ICON_SPEAKER, l->mute.x + 4, l->mute.y + 4, 24, LOOK_TEXT);
        draw_waves(s, gfx_rect_make(l->mute.x + 4, l->mute.y + 4, 24, 24), LOOK_TEXT, app.muted,
                   app.volume);
        look_slider(s, l->volume, app.muted ? 0 : app.volume * 10,
                    flags_of(HIT_VOLUME) | (app.volume_dragging ? LOOK_DOWN : 0) |
                    (e->audio_index < 0 ? LOOK_OFF : 0));
    }
    look_hover(s, l->fullscreen, 8, flags_of(HIT_FULLSCREEN));
    draw_icon(s, app.fullscreen ? VIDEO_ICON_WINDOWED : VIDEO_ICON_FULLSCREEN, l->fullscreen.x + 4,
              l->fullscreen.y + 4, 24, LOOK_TEXT);
}

/* Black around the picture's rectangle. */
static void black_bars(struct gfx_surface *s, int32_t x, int32_t y, int32_t pw, int32_t ph)
{
    uint32_t black = gfx_rgb(0, 0, 0);
    gfx_fill_rect(s, gfx_rect_make(0, 0, s->width, y), black);
    gfx_fill_rect(s, gfx_rect_make(0, y + ph, s->width, s->height - y - ph), black);
    gfx_fill_rect(s, gfx_rect_make(0, y, x, ph), black);
    gfx_fill_rect(s, gfx_rect_make(x + pw, y, s->width - x - pw, ph), black);
}

static void draw_centered_message(struct gfx_surface *s, const char *title, const char *text,
                                  bool error)
{
    int32_t w = s->width, h = s->height;
    int32_t y = h / 2 - 70;
    if (error)
        look_badge(s, w / 2 - 20, y - 24, 40, LOOK_BADGE_ERROR);
    gfx_draw_text_in(s, look_font(LOOK_FONT_TITLE), gfx_rect_make(20, y + 26, w - 40, 30), title,
                     GFX_ALIGN_CENTER, LOOK_TEXT);
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    int32_t tw = w - 80 < 560 ? w - 80 : 560;
    int32_t th = gfx_text_wrapped_height(f, text, tw);
    gfx_draw_text_wrapped(s, f, gfx_rect_make((w - tw) / 2, y + 62, tw, th), text,
                          GFX_ALIGN_CENTER, LOOK_TEXT_2);
}

static void draw_dialog(struct gfx_surface *s, const struct layout *l)
{
    look_dim(s, gfx_surface_rect(s));
    int32_t y = look_dialog(s, l->dialog, "Open a video");
    gfx_draw_text(s, look_font(LOOK_FONT_NORMAL), l->dialog.x + 22, y + 4,
                  "The file's whole path, e.g. /disk/Films/film.mkv:", LOOK_TEXT_2);
    look_edit_draw(s, l->field, &app.field, "/disk/...", LOOK_FOCUS);
    if (app.problem[0])
        gfx_draw_text_fit(s, look_font(LOOK_FONT_SMALL), l->field.x, l->field.y + l->field.h + 6,
                          app.problem, l->field.w, LOOK_DANGER);
    look_button(s, l->dialog_cancel, "Cancel", LOOK_BUTTON_NORMAL, flags_of(HIT_DIALOG_CANCEL));
    look_button(s, l->dialog_open, "Open", LOOK_BUTTON_PRIMARY, flags_of(HIT_DIALOG_OPEN));
}

static void draw_osd(struct gfx_surface *s)
{
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    int32_t tw = gfx_text_width(f, app.osd);
    if (tw > s->width - 56)
        tw = s->width - 56;
    struct gfx_rect r = gfx_rect_make(16, 16, tw + 24, 34);
    gfx_fill_round_rect(s, r, 8, gfx_rgba(0x10, 0x10, 0x10, 0xD0));
    gfx_draw_text_fit(s, f, r.x + 12, r.y + (r.h - f->line_height) / 2, app.osd, tw, LOOK_TEXT);
}

/* Everything, into the frame not shown (all of it: after a present the
 * surface is the frame before last). `at_ns`: when it reaches the screen. */
static void draw(uint64_t at_ns)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    app.width = s->width;
    app.height = s->height;
    struct layout l;
    layout(&l);
    app.controls = controls_wanted();
    struct engine *e = &app.engine;

    if (app.loaded && app.cur.frame != NULL) {
        int32_t x, y, pw, ph;
        picture_fit(app.cur.frame, e->sar, s->width, s->height, &x, &y, &pw, &ph);
        if (scale_into(&app.scaler, app.cur.frame, s->pixels + (size_t)y * s->stride + x,
                       s->stride, pw, ph) < 0)
            gfx_fill_rect(s, gfx_rect_make(x, y, pw, ph), gfx_rgb(0, 0, 0));
        black_bars(s, x, y, pw, ph);
    } else if (app.loaded) {
        gfx_clear(s, gfx_rgb(0x12, 0x12, 0x12));
        if (e->video_index < 0) {
            draw_icon(s, VIDEO_ICON_SPEAKER, s->width / 2 - 24, s->height / 2 - 80, 48,
                      LOOK_TEXT_3);
            gfx_draw_text_in(s, look_font(LOOK_FONT_MEDIUM),
                             gfx_rect_make(20, s->height / 2 - 20, s->width - 40, 24),
                             base_name(app.path), GFX_ALIGN_CENTER, LOOK_TEXT_2);
        }
    } else if (app.error[0]) {
        gfx_clear(s, LOOK_WINDOW);
        draw_centered_message(s, "It can't be played", app.error, true);
        look_button(s, l.open, "Open...", LOOK_BUTTON_PRIMARY, flags_of(HIT_OPEN));
    } else {
        gfx_clear(s, LOOK_WINDOW);
        draw_centered_message(s, TITLE, "Open a film or an episode: Ctrl+O, or double-click a "
                              "video in Files.", false);
        look_button(s, l.open, "Open...", LOOK_BUTTON_PRIMARY, flags_of(HIT_OPEN));
    }

    if (app.loaded) {
        double clock = engine_clock(e, at_ns);
        char text[VIDEO_TEXT_MAX];
        if (engine_subtitle(e, clock, text, sizeof text) > 0)
            draw_subtitle(s, gfx_surface_rect(s),
                          app.controls ? l.bar.y - 28 : s->height - s->height / 14, text);
        if (app.controls)
            draw_controls(s, &l, clock - e->start < 0 ? 0 : clock - e->start);
    }
    if (app.osd_until > now_ms())
        draw_osd(s);
    if (app.dialog)
        draw_dialog(s, &l);
}

/* Draw and show it (only on a frame callback, or when the window is
 * ready for a frame). */
static void present(uint64_t at_ns)
{
    draw(at_ns);
    if (app.cur.frame != NULL)
        app.cur.shown = true;
    if (app.test && app.cur.frame != NULL) {
        if (app.cur.pts < app.test_last_pts)
            app.test_order_broken = true;
        if (app.cur.pts != app.test_last_pts)
            app.test_presented++;
        app.test_last_pts = app.cur.pts;
    }
    if (app.test && app.test_stage == 1 && app.paused && app.cur.frame != NULL) {
        /* What the window test looks for on the screen: a pixel of the
         * picture, not black, near the middle (full screen: the window's
         * pixels are the screen's). */
        struct gfx_surface *s = wm_window_surface(app.window);
        int32_t y = s->height / 2;
        for (int32_t x = s->width / 2; x < s->width; x++) {
            uint32_t px = s->pixels[(size_t)y * s->stride + x] & 0xFFFFFF;
            if (px != 0) {
                FILE *f = fopen(WINDOW_TEST_FILE, "w");
                if (f != NULL) {
                    fprintf(f, "%d %d %06x\n", (int)x, (int)y, (unsigned)px);
                    fclose(f);
                }
                break;
            }
        }
        app.test_stage = 2;
    }
    wm_window_present(app.window, NULL, 0);
    app.dirty = false;
}

/* --------------------------------------------------------------- events */

static void open_dialog(void)
{
    char start[1024] = "/disk/";
    if (app.path[0]) {
        snprintf(start, sizeof start, "%s", app.path);
        char *slash = strrchr(start, '/');
        if (slash != NULL)
            slash[1] = '\0';
    }
    look_edit_init(&app.field, app.field_text, sizeof app.field_text, 0, start);
    app.problem[0] = '\0';
    app.dialog = true;
    invalidate();
}

static void dialog_accept(void)
{
    struct file_info info;
    if (app.field_text[0] != '/') {
        snprintf(app.problem, sizeof app.problem, "Type the whole path, starting with /.");
    } else if (file_stat(app.field_text, &info) < 0 || info.type == FILE_TYPE_DIR) {
        snprintf(app.problem, sizeof app.problem, "There is no file there.");
    } else {
        app.dialog = false;
        char path[1024];
        snprintf(path, sizeof path, "%s", app.field_text);
        open_file(path);
    }
    invalidate();
}

static void seek_to_x(int32_t x, bool now)
{
    struct layout l;
    layout(&l);
    if (!app.loaded || app.engine.duration <= 0)
        return;
    uint32_t permille = look_slider_value_at(l.seek, x);
    app.seek_preview = app.engine.duration * permille / 1000.0;
    if (now || now_ms() - app.seek_sent_ms >= DRAG_SEEK_MS) {
        app.ended = false;
        engine_seek(&app.engine, app.seek_preview);
        app.seek_sent_ms = now_ms();
    }
    invalidate();
}

static void volume_to_x(int32_t x)
{
    struct layout l;
    layout(&l);
    set_volume((int)(look_slider_value_at(l.volume, x) / 10), false);
}

static void on_pointer(const struct input_event *in)
{
    int32_t x = in->x, y = in->y;
    bool moved = x != app.mouse_x || y != app.mouse_y;
    app.mouse_x = x;
    app.mouse_y = y;
    if (moved || in->changed) {
        if (!app.controls && app.loaded)
            invalidate();
        app.motion_ms = now_ms();
    }
    if (in->wheel != 0 && app.loaded && !app.dialog) {
        set_volume((int)app.volume + in->wheel * 5, false);
        return;
    }
    enum hit h = hit_test(x, y);
    if (h != app.hot) {
        app.hot = h;
        invalidate();
    }
    bool down = (in->changed & BUTTON_LEFT) && (in->buttons & BUTTON_LEFT);
    bool up = (in->changed & BUTTON_LEFT) && !(in->buttons & BUTTON_LEFT);
    if (app.seek_dragging) {
        if (moved)
            seek_to_x(x, false);
        if (up) {
            seek_to_x(x, true);
            app.seek_dragging = false;
        }
        return;
    }
    if (app.volume_dragging) {
        if (moved)
            volume_to_x(x);
        if (up)
            app.volume_dragging = false;
        return;
    }
    if (down) {
        app.pressed = h;
        if (h == HIT_SEEK) {
            app.seek_dragging = true;
            seek_to_x(x, true);
        } else if (h == HIT_VOLUME) {
            app.volume_dragging = true;
            volume_to_x(x);
        } else if (h == HIT_DIALOG_FIELD) {
            struct layout l;
            layout(&l);
            look_edit_click(&app.field, l.field, x, false);
        } else if (h == HIT_PICTURE) {
            uint64_t t = now_ms();
            if (t - app.click_ms < DOUBLE_CLICK_MS && abs(x - app.click_x) < 6 &&
                abs(y - app.click_y) < 6) {
                set_fullscreen(!app.fullscreen);
                app.click_ms = 0;
            } else {
                app.click_ms = t;
                app.click_x = x;
                app.click_y = y;
            }
        }
        invalidate();
    } else if (up) {
        enum hit was = app.pressed;
        app.pressed = HIT_NONE;
        if (was == h) {
            switch (h) {
            case HIT_PLAY:          toggle_pause(); break;
            case HIT_MUTE:          set_volume((int)app.volume, !app.muted); break;
            case HIT_FULLSCREEN:    set_fullscreen(!app.fullscreen); break;
            case HIT_OPEN:          open_dialog(); break;
            case HIT_DIALOG_OPEN:   dialog_accept(); break;
            case HIT_DIALOG_CANCEL: app.dialog = false; break;
            default:                break;
            }
        }
        invalidate();
    }
}

static void on_key(const struct input_event *in)
{
    if (in->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (in->modifiers & MOD_CTRL) != 0, shift = (in->modifiers & MOD_SHIFT) != 0;
    bool repeat = in->action == KEY_ACTION_REPEAT;
    if (app.dialog) {
        if (in->key == KEY_ESCAPE)
            app.dialog = false;
        else if (in->key == KEY_ENTER || in->key == KEY_KP_ENTER)
            dialog_accept();
        else
            look_edit_key(&app.field, in);
        invalidate();
        return;
    }
    app.motion_ms = now_ms();                       /* a key shows the controls too */
    switch (in->key) {
    case KEY_SPACE:     if (!repeat) toggle_pause(); break;
    case KEY_LEFT:      seek_by(shift ? -SEEK_BIG_STEP : -SEEK_STEP); break;
    case KEY_RIGHT:     seek_by(shift ? SEEK_BIG_STEP : SEEK_STEP); break;
    case KEY_UP:        set_volume((int)app.volume + 5, false); break;
    case KEY_DOWN:      set_volume((int)app.volume - 5, false); break;
    case KEY_HOME:
        if (app.loaded) {
            app.ended = false;
            engine_seek(&app.engine, 0);
            osd("From the start");
        }
        break;
    case KEY_F:
    case KEY_F11:       if (!repeat && !ctrl) set_fullscreen(!app.fullscreen); break;
    case KEY_ESCAPE:    if (app.fullscreen) set_fullscreen(false); break;
    case KEY_M:         if (!repeat) set_volume((int)app.volume, !app.muted); break;
    case KEY_A:
        if (!repeat && app.loaded) {
            char text[160];
            engine_next_audio(&app.engine, text, sizeof text);
            osd("%s", text);
        }
        break;
    case KEY_S:
        if (!repeat && app.loaded) {
            char text[160];
            engine_next_subtitle(&app.engine, text, sizeof text);
            osd("%s", text);
        }
        break;
    case KEY_O:         if (ctrl && !repeat) open_dialog(); break;
    case KEY_Q:         if (!repeat) app.quit = true; break;
    default:            break;
    }
    invalidate();
}

static void on_resize(void)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    app.width = s->width;
    app.height = s->height;
    if (wm_window_ready(app.window))
        present(uptime_ns());
    else
        invalidate();
}

/* Pictures due now, the end, the controls' timer: every loop turn. */
static void tick(void)
{
    if (app.loaded) {
        struct engine *e = &app.engine;
        if (!app.paused && !app.ended) {
            if (engine_pick(e, engine_clock(e, uptime_ns()), &app.cur))
                invalidate();
            if (engine_ended(e)) {
                app.ended = true;
                engine_pause(e, true);
                remember_position();
                invalidate();
            }
        } else if (app.cur.frame == NULL || app.cur.serial != e->serial) {
            /* Paused after a seek: the picture there. */
            if (engine_pick(e, engine_clock(e, uptime_ns()), &app.cur))
                invalidate();
        }
        if (e->bitmap_subs && !app.warned_bitmap) {
            app.warned_bitmap = true;
            osd("Picture subtitles (PGS, DVD) are not shown yet.");
        }
        if (e->seek_failed) {
            e->seek_failed = false;
            osd("This file can't be searched; it plays on from where it was.");
        }
        long second = (long)engine_position(e);
        if (second != app.shown_second) {
            app.shown_second = second;
            if (app.controls)
                invalidate();
        }
    }
    if (controls_wanted() != app.controls)
        invalidate();
    if (app.osd_until != 0 && app.osd_until <= now_ms()) {
        app.osd_until = 0;
        invalidate();
    }
    /* Frames: every refresh while playing; one when something changed. */
    bool animate = app.loaded && !app.paused && !app.ended;
    if (animate != app.animating) {
        wm_window_animate(app.window, animate);
        app.animating = animate;
    }
    if (app.dirty && !app.frame_wanted && !app.animating) {
        wm_window_request_frame(app.window);
        app.frame_wanted = true;
    }
}

/* The window test's own steps (video --selftest window). */
static void test_step(void)
{
    if (!app.test || !app.loaded)
        return;
    int32_t sw, sh, work;
    wm_screen_size(&sw, &sh, &work);
    if (app.test_stage == 0 && app.width == sw && app.height == sh &&
        engine_position(&app.engine) >= 1.0 && app.test_presented >= 5) {
        app.paused = true;
        engine_pause(&app.engine, true);
        app.test_stage = 1;
        invalidate();
    }
}

static void on_sigterm(int sig)
{
    (void)sig;
    app.quit = true;
}

static int run_window(const char *file)
{
    app.prefs = settings_open("video");
    app.volume = (unsigned)settings_get_int_in(app.prefs, "player", "volume", 100, 0, 100);
    app.muted = settings_get_bool(app.prefs, "player", "muted", false);
    int flags = scaler_flags_for(settings_get_string(app.prefs, "video", "scaler", "bilinear"));
    app.scaler.flags = flags > 0 ? flags : SWS_BILINEAR;
    if (app.test) {
        app.volume = 0;                             /* the test plays silently */
        app.muted = true;
    }
    int32_t width = (int32_t)settings_get_int_in(app.prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 WINDOW_W_MIN, 4096);
    int32_t height = (int32_t)settings_get_int_in(app.prefs, "window", "height",
                                                  WINDOW_H_DEFAULT, WINDOW_H_MIN, 4096);
    int err = 0;
    app.window = wm_window_open(TITLE, width, height, WM_FLAG_RESIZABLE | WM_FLAG_FLIP, "video",
                                &err);
    if (app.window == NULL) {
        fprintf(stderr, "video: no window: %s\n", error_name(-err));
        settings_close(app.prefs);
        return 1;
    }
    struct sigaction sa = { 0 };
    sa.sa_handler = on_sigterm;
    sigaction(SIGTERM, &sa, NULL);
    app.shown_second = -1;
    app.hot = app.pressed = HIT_NONE;
    if (file != NULL)
        open_file(file);
    set_title();
    if (app.test) {
        remove(WINDOW_TEST_FILE);
        set_fullscreen(true);
    }
    present(uptime_ns());

    uint64_t deadline = now_ms() + 120000;          /* the window test gives up */
    while (!app.quit) {
        if (app.test && now_ms() > deadline)
            break;
        struct wm_event ev;
        uint64_t timeout = app.loaded && !app.paused && !app.ended ? 10 : 100;
        int got = wm_wait_event(&ev, timeout);
        if (got < 0)
            break;
        if (got > 0) {
            switch (ev.type) {
            case WM_EVENT_CLOSE:
            case WM_EVENT_GONE:
                app.quit = true;
                break;
            case WM_EVENT_RESIZE:
                on_resize();
                break;
            case WM_EVENT_KEY:
                on_key(&ev.input);
                break;
            case WM_EVENT_POINTER:
                on_pointer(&ev.input);
                break;
            case WM_EVENT_FRAME: {
                app.frame_wanted = false;
                bool changed = false;
                if (app.loaded && !app.paused && !app.ended)
                    changed = engine_pick(&app.engine,
                                          engine_clock(&app.engine, ev.frame.next_ns), &app.cur);
                if (changed || app.dirty)
                    present(ev.frame.next_ns);
                break;
            }
            default:
                break;
            }
        }
        tick();
        test_step();
    }

    int code = 0;
    if (app.test) {
        bool shown = app.test_stage == 2;
        printf("video --selftest window: %ld pictures presented%s, %ld dropped, %s\n",
               app.test_presented, app.test_order_broken ? " OUT OF ORDER" : " in order",
               app.loaded ? app.engine.dropped : 0, shown ? "a paused picture shown"
                                                          : "NO paused picture");
        code = shown && !app.test_order_broken && app.test_presented >= 5 ? 0 : 1;
    }
    close_file();
    save_settings();
    scaler_free(&app.scaler);
    wm_window_close(app.window);
    settings_close(app.prefs);
    return code;
}

static int usage(FILE *out)
{
    fprintf(out,
            "usage: video [FILE]                   play FILE (or open the window to choose one)\n"
            "       video --selftest               check the player on the test disk's clips\n"
            "       video --selftest window FILE   the kernel test's window check\n"
            "       video --bench FILE [SECONDS] [--scaler NAME] [--window]\n"
            "                                      decode, scale and present as fast as it goes\n"
            "                                      (no clock, no sound; default 10 s, full screen;\n"
            "                                      NAME: bilinear, fast, bicubic, point) and print\n"
            "                                      each stage's pictures per second\n"
            "keys: Space play/pause, Left/Right 5 s, Shift+Left/Right 60 s, Up/Down volume,\n"
            "      M mute, F/F11/double-click full screen, Esc leaves it, A sound track,\n"
            "      S subtitles, Home from the start, Ctrl+O open, Q quit\n");
    return out == stdout ? 0 : 2;
}

int main(int argc, char **argv)
{
    av_log_set_level(AV_LOG_QUIET);
    if (argc >= 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0))
        return usage(stdout);
    if (argc >= 2 && strcmp(argv[1], "--bench") == 0)
        return video_bench(argc, argv);
    if (argc == 4 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "window") == 0) {
        app.test = true;
        return run_window(argv[3]);
    }
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
        return video_selftest(argc, argv);
    if (argc > 2 || (argc == 2 && argv[1][0] == '-'))
        return usage(stderr);
    return run_window(argc == 2 ? argv[1] : NULL);
}
