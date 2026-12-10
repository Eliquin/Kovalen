/*
 * video.h - the Video Player's parts (user/musl/video; main.c has the
 * program's description: usage, keys, settings).
 *
 *   engine.c    the file, its threads and the clock: a reader thread
 *               (demuxing; text subtitles are decoded there too), a
 *               video decoder thread (FFmpeg's own frame threads inside)
 *               and a sound thread that decodes, mixes down to stereo,
 *               resamples to 48 kHz and writes to a Kovalen sound stream.
 *               Bounded queues between them; the pictures are handed to
 *               the window's thread, which picks the one due on the clock
 *   subs.c      subtitles: text out of SRT/ASS/WebVTT/mov_text, an
 *               external .srt beside the file (UTF-8, or Latin-1)
 *   view.c      drawing: the picture scaled into the window's frame by
 *               libswscale, black bars, subtitles, the controls
 *   main.c      the window, the keys and the mouse, settings, resume
 *   selftest.c  video --selftest (headless) and video --bench FILE
 *
 * THREADS AND LOCKS
 * One mutex (engine.lock) guards everything the threads share: the packet
 * queues, the picture queue, the seek request, the subtitle list and the
 * clock's base. The window and the wm library belong to the main thread
 * only (they take no locks); the sound stream is written and flushed by
 * the sound thread only, while the main thread reads its clock and sets
 * its volume and pause (separate system calls, no shared state).
 *
 * SERIALS
 * Every seek starts a new "serial": the reader empties the queues and
 * sends each decoder a FLUSH carrying the new serial and the seek's
 * target. Anything older - a packet in flight, a picture being decoded
 * when the seek came - carries the old serial and is thrown away where it
 * is found, so no lock is ever held across decoding.
 */
#ifndef VIDEO_VIDEO_H
#define VIDEO_VIDEO_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include "gfx/gfx.h"

#define VIDEO_PICTURES_MAX  12          /* decoded pictures waiting (bounded memory) */
#define VIDEO_TRACKS_MAX    32          /* sound and subtitle tracks listed         */
#define VIDEO_SUBS_MAX      512         /* subtitles kept from the file at once     */
#define VIDEO_TEXT_MAX      1024        /* one subtitle's text                      */
#define VIDEO_RATE          48000       /* the sound we write: 48 kHz stereo s16    */
#define VIDEO_STREAM_MS     300         /* the sound stream's buffer                */

/* ------------------------------------------------------------------ subs.c */

struct subtitle {
    double start, end;                  /* seconds, the file's own times            */
    char  *text;                        /* UTF-8, lines split by '\n'; malloc'd     */
};

struct sub_list {
    struct subtitle *items;
    size_t count, capacity;
};

void sub_list_clear(struct sub_list *l);
bool sub_list_add(struct sub_list *l, double start, double end, const char *text);
/* The text shown at time t (all subtitles on at t, one per line) into
 * out; its length (0: none). */
size_t sub_list_text_at(const struct sub_list *l, double t, char *out, size_t size);
/* An SRT file's subtitles (UTF-8, or Latin-1 when it isn't valid UTF-8;
 * a byte-order mark skipped; <i>, {\an8} and the like removed). The
 * number read, or -1 when the file can't be read. *latin1 says which
 * encoding it was. */
long sub_load_srt(struct sub_list *l, const char *path, bool *latin1);
/* The same from memory (the self-test). */
long sub_parse_srt(struct sub_list *l, const char *data, size_t size, bool *latin1);
/* "FILE.srt" beside "FILE.mkv": into out; false when the name has no
 * room. */
bool sub_sidecar_path(const char *video, char *out, size_t size);
/* FFmpeg's text of a decoded subtitle: an ASS "Dialogue" line
 * ("ReadOrder,Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text") or
 * plain text, with the styling ({\i1}, \N ...) taken out. */
void sub_plain_text(const char *ass, bool is_ass, char *out, size_t size);
/* Valid UTF-8? */
bool sub_utf8_valid(const char *s, size_t n);

/* ---------------------------------------------------------------- engine.c */

enum packet_kind { PKT_DATA, PKT_FLUSH, PKT_EOF };

struct pkt_node {
    AVPacket        *pkt;               /* PKT_DATA                                 */
    enum packet_kind kind;
    int              serial;
    double           target;            /* PKT_FLUSH: where the seek went (s)       */
    int              stream;            /* PKT_FLUSH: the sound stream now          */
    struct pkt_node *next;
};

struct packet_queue {
    struct pkt_node *first, *last;
    int              count;
    size_t           bytes;
    pthread_cond_t   cond;              /* a packet came, or abort                  */
};

struct picture {
    AVFrame *frame;                     /* NULL: none                               */
    double   pts, duration;             /* seconds                                  */
    int      serial;
    bool     shown;                     /* presented at least once                  */
};

struct track {
    int  index;                         /* the file's stream                        */
    char label[96];                     /* "2: English, AC-3 5.1"                   */
};

/* Subtitle choice: an index into the file's streams, or these. */
#define SUB_OFF       (-1)
#define SUB_EXTERNAL  (-2)

struct engine_options {
    bool     fast;                      /* no clock and no sound: every picture as
                                           soon as it is decoded (bench, tests)    */
    bool     no_audio;                  /* leave the sound out (bench)              */
    bool     bitexact;                  /* the decoders' bit-exact mode (tests)     */
    unsigned volume;                    /* 0..100                                   */
    bool     muted;
};

struct engine {
    /* Fixed after engine_open. */
    char             path[1024];
    AVFormatContext *fmt;
    int              video_index;       /* -1: none                                 */
    AVCodecContext  *vdec;
    double           start;             /* the file's first time (s)                */
    double           duration;          /* 0: unknown                               */
    double           frame_duration;    /* 1 / frame rate (a guess when unknown)    */
    int              width, height;     /* the picture's size                       */
    AVRational       sar;               /* its pixels' shape                        */
    struct track     audio_tracks[VIDEO_TRACKS_MAX];
    int              audio_count;
    struct track     sub_tracks[VIDEO_TRACKS_MAX];
    int              sub_count;
    struct sub_list  external;          /* the .srt beside the file                 */
    bool             external_latin1;
    struct engine_options opt;
    char             video_codec[32], audio_codec[32];
    bool             video_missing;     /* a video stream we have no decoder for    */

    pthread_t        reader, video_thread, audio_thread;
    bool             started_reader, started_video, started_audio;

    /* Shared, under `lock`. */
    pthread_mutex_t  lock;
    pthread_cond_t   reader_cond;       /* room in the queues, a seek, abort        */
    pthread_cond_t   picture_cond;      /* room in the picture queue                */
    bool             abort;
    int              serial;
    struct packet_queue vq, aq;
    struct picture   pictures[VIDEO_PICTURES_MAX];
    int              picture_first, picture_count;
    bool             seek_pending;      /* until the reader has done it (all of it)  */
    unsigned         seek_requests;     /* counts requests: a newer one stays pending */
    double           seek_target;       /* absolute seconds                         */
    int              seek_audio, seek_sub;
    double           target;            /* the last seek's target                   */
    int              audio_index;       /* the sound track playing (-1: none)       */
    int              sub_choice;        /* stream, SUB_OFF or SUB_EXTERNAL          */
    struct sub_list  subs;              /* decoded from the file's track            */
    bool             bitmap_subs;       /* the chosen track is pictures (not shown) */
    bool             read_eof, video_eof, audio_eof;
    bool             seek_failed;       /* the last seek didn't work                */
    long             decoded, dropped, decode_errors;
    /* The sound clock's base: media time base_pts is the stream's frame
     * base_frames (the frames written when the seek flushed). */
    bool             base_valid;
    double           base_pts;
    uint64_t         base_frames;

    /* The sound stream (handle) - written by the sound thread only. */
    int              stream;            /* -1: none (the clock is the monotonic one) */
    bool             paused;
    /* The monotonic clock, when there is no sound (or it has ended):
     * media time mono_media at mono_ns, moving unless paused. */
    bool             mono;              /* the clock is the monotonic one now       */
    bool             mono_started;      /* (for this serial)                        */
    double           mono_media;
    uint64_t         mono_ns;
};

/* Open `path` and start playing it (paused if `paused`). 0, or -1 with a
 * sentence for the person in `error`. On failure nothing is left open. */
int  engine_open(struct engine *e, const char *path, const struct engine_options *opt,
                 bool paused, char *error, size_t error_size);
void engine_close(struct engine *e);
/* The media time (s, the file's own times) heard - or due - at
 * monotonic time at_ns. */
double engine_clock(struct engine *e, uint64_t at_ns);
/* The position for the person: engine_clock(now) - start, in [0, duration]. */
double engine_position(struct engine *e);
/* Pick the picture due at `clock` into *cur (the one shown so far is let
 * go; pictures whose time passed unseen are dropped). True when *cur
 * changed. The first picture after a seek is taken at once. */
bool engine_pick(struct engine *e, double clock, struct picture *cur);
/* The next picture, whatever the clock (fast mode). False: none ready. */
bool engine_take(struct engine *e, struct picture *cur);
void picture_release(struct picture *p);
void engine_seek(struct engine *e, double position);       /* from the start, s */
void engine_pause(struct engine *e, bool paused);
void engine_volume(struct engine *e, unsigned volume, bool muted);
/* The next sound track / subtitle choice; its label into out. */
void engine_next_audio(struct engine *e, char *out, size_t size);
void engine_next_subtitle(struct engine *e, char *out, size_t size);
void engine_choose_subtitle(struct engine *e, int choice);
/* The subtitle text on at media time t (0: none). */
size_t engine_subtitle(struct engine *e, double t, char *out, size_t size);
/* Everything played: the last picture taken and the sound heard. */
bool engine_ended(struct engine *e);
/* Read the clock's state (seeking, waiting for the first sound). */
bool engine_waiting(struct engine *e);
const char *engine_sub_label(struct engine *e);

/* ------------------------------------------------------------------ view.c */

struct scaler {
    struct SwsContext *sws;
    AVFrame           *out;             /* the destination, described          */
    int                flags;           /* SWS_BILINEAR, SWS_FAST_BILINEAR...       */
};

/* SWS_* for a name: "fast", "bilinear", "bicubic", "point" (-1: unknown). */
int  scaler_flags_for(const char *name);
void scaler_free(struct scaler *sc);
/* The rectangle the picture fills in an area of w x h, its shape kept. */
void picture_fit(const AVFrame *f, AVRational stream_sar, int32_t w, int32_t h,
                 int32_t *x, int32_t *y, int32_t *pw, int32_t *ph);
/* Scale `src` into the BGRX pixels at `dst` (stride in pixels), a
 * pw x ph picture. 0 or an AVERROR. */
int  scale_into(struct scaler *sc, const AVFrame *src, uint32_t *dst, int32_t stride,
                int32_t pw, int32_t ph);

/* Subtitle text, outlined, centred in `area`, its last line ending at y
 * = bottom (long lines wrapped). */
void draw_subtitle(struct gfx_surface *s, struct gfx_rect area, int32_t bottom, const char *text);

enum video_icon { VIDEO_ICON_PLAY, VIDEO_ICON_PAUSE, VIDEO_ICON_SPEAKER, VIDEO_ICON_FULLSCREEN,
                  VIDEO_ICON_WINDOWED };
void draw_icon(struct gfx_surface *s, enum video_icon icon, int32_t x, int32_t y, int32_t size,
               uint32_t color);
void draw_waves(struct gfx_surface *s, struct gfx_rect r, uint32_t color, bool muted,
                unsigned volume);

#endif
