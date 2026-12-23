/*
 * core.h - the part of Music that has no window: reading files, the
 * decoders, tags, the resampler, the player engine, the library, the
 * queue and the playlists file (playlist.c). `music --selftest` checks
 * all of it (selftest.c), and none of it draws anything - music.h adds
 * the user interface on top.
 *
 * THE PATH OF A SAMPLE
 *
 *   file --mreader--> decoder --> int32 frames, native rate and channels
 *        (io.c)       (wav.c, flac.c, mp3.c)
 *                                  |
 *                     resampler: stereo, 48 kHz, 16-bit (resample.c)
 *                                  |
 *                     the engine's ring, seconds ahead (player.c)
 *                                  |
 *                     SYS_AUDIO: the driver's 0.7 s buffer
 *
 * SAMPLES between the decoders and the resampler are int32 with full
 * scale at 2^23 (SAMPLE_ONE): a 16-bit sample s is s << 8, a 24-bit one
 * is itself. That leaves room above full scale for what a lossy decoder
 * overshoots; the resampler clips once, at the very end.
 *
 * NO FLOATING POINT IN THE HOT PATHS. Kovalen often runs in QEMU without
 * hardware acceleration, where every floating point instruction is
 * emulated in software and costs ten or more times an integer one. So
 * the MP3 decoder and the resampler compute in fixed point: integers that
 * stand for fractions (a "Q24" number x means x / 2^24), multiplied in 64
 * bits. Floating point is only used once, to compute tables.
 *
 * TRUST NOTHING IN A FILE. Every decoder treats its input as hostile:
 * every length is checked against what is left, every table index is
 * bounded, every loop makes progress or stops, and absurd sizes are
 * refused before anything is allocated. The self-test feeds them damaged
 * files by the thousand.
 *
 * Errors follow the Kovalen convention: 0 or a negative -E... code.
 */
#ifndef MUSIC_CORE_H
#define MUSIC_CORE_H

#include "kovalen.h"
#include "abi/audio.h"

#define SAMPLE_ONE          (1 << 23)       /* full scale in decoder output  */
#define DEC_MAX_CHANNELS    8
#define MUSIC_PATH_MAX      FILE_PATH_MAX

/* ======================================================= reading files == */

/*
 * A buffered reader over a file - or over memory, for the self-test and
 * for parsing a tag already read. Decoders read through it and never see
 * the difference. Reading past the end gives fewer bytes, never an error;
 * a failing disk sets `error` and also looks like the end.
 */
#define MR_BUFFER   (64 * 1024)

struct mreader {
    int            handle;          /* -1 for memory                         */
    const uint8_t *data;            /* the buffer: ours, or the memory       */
    uint8_t       *own;             /* our buffer (NULL for memory)          */
    uint64_t       size;            /* of the whole file                     */
    uint64_t       base;            /* file offset of data[0]                */
    size_t         len;             /* valid bytes in data                   */
    size_t         at;              /* the next byte is data[at]             */
    int            error;           /* the first read error, or 0            */
};

int      mr_open_file(struct mreader *r, const char *path);
void     mr_open_memory(struct mreader *r, const void *data, size_t size);
void     mr_close(struct mreader *r);
static inline uint64_t mr_tell(const struct mreader *r) { return r->base + r->at; }
static inline uint64_t mr_left(const struct mreader *r)
{
    return r->size > mr_tell(r) ? r->size - mr_tell(r) : 0;
}
/* Go to `pos` (clamped to the size). False if it was beyond the end. */
bool     mr_seek(struct mreader *r, uint64_t pos);
bool     mr_skip(struct mreader *r, uint64_t bytes);
size_t   mr_read(struct mreader *r, void *out, size_t bytes);
/* The next byte, or -1 at the end. */
int      mr_byte(struct mreader *r);
/*
 * Up to `want` (<= MR_BUFFER) bytes from the current position, contiguous
 * in memory, without moving. *got says how many there are (less only at
 * the end of the file). The pointer is valid until the next call.
 */
const uint8_t *mr_peek(struct mreader *r, size_t want, size_t *got);

/* Little and big endian numbers from bytes. */
static inline uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t le32(const uint8_t *p)
{ return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static inline uint32_t be24(const uint8_t *p)
{ return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }
static inline uint32_t be32(const uint8_t *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* ============================================================ formats == */

enum audio_format {
    FMT_UNKNOWN,                    /* not a sound file we know              */
    FMT_WAV, FMT_FLAC, FMT_MP3,     /* the ones we play                      */
    /* Recognised, so they can be listed and explained, but not played: */
    FMT_AAC, FMT_M4A, FMT_OGG, FMT_OPUS, FMT_WMA, FMT_AIFF, FMT_MP2, FMT_APE,
    FMT_WAVPACK, FMT_WAV_OTHER,
    FMT_COUNT
};

static inline bool format_playable(enum audio_format f)
{
    return f == FMT_WAV || f == FMT_FLAC || f == FMT_MP3;
}
/* "MP3", "FLAC", "AAC"... */
const char *format_name(enum audio_format f);
/* Does the name end like a sound file (.mp3, .flac, .m4a, ...)? */
bool        format_audio_name(const char *name);
/* What the file is, from its first bytes (and its name as a hint). */
enum audio_format format_detect(struct mreader *r, const char *name);

/* What a decoder reports about the stream. */
struct stream_info {
    enum audio_format format;
    uint32_t rate;                  /* Hz                                    */
    uint16_t channels;              /* 1..8                                  */
    uint16_t bits;                  /* per sample in the file (0: lossy)     */
    uint64_t frames;                /* total, 0 = unknown                    */
    uint32_t bitrate;               /* average, bits per second              */
    bool     vbr;                   /* variable bitrate (MP3)                */
    char     detail[48];            /* "MPEG-1 Layer III, joint stereo"      */
};

/* ============================================================ decoders == */

/*
 * One interface for every format. A decoder reads from a reader it does
 * not own, and hands out frames: `channels` int32 samples each,
 * interleaved, full scale SAMPLE_ONE.
 *
 *   read   up to max_frames frames; 0 at the end, < 0 for an error the
 *          stream can't recover from (a damaged part is skipped, not an
 *          error: the decoder finds the next good block).
 *   seek   to frame `frame` (exact for WAV and FLAC, near for MP3); the
 *          next read starts there. Returns the frame it got to, or < 0.
 */
struct decoder;
struct decoder_ops {
    int  (*open)(struct decoder **out, struct mreader *r, struct stream_info *info);
    long (*read)(struct decoder *d, int32_t *out, size_t max_frames);
    int64_t (*seek)(struct decoder *d, uint64_t frame);
    void (*close)(struct decoder *d);
};
extern const struct decoder_ops wav_decoder, flac_decoder, mp3_decoder;

/* Errors of our own (beside the -E... codes). */
#define DEC_ERR_FORMAT      (-200)  /* not this format, or damaged headers  */
#define DEC_ERR_UNSUPPORTED (-201)  /* a valid file of a kind we can't play */
#define DEC_ERR_TOO_BIG     (-202)  /* absurd sizes                         */
const char *decoder_error_name(int err);

/*
 * A track being played: the reader, the right decoder and its info.
 * track_open() detects the format; it fails with DEC_ERR_UNSUPPORTED (and
 * `info.format` set) for a file it recognises but can't play.
 */
struct track {
    struct mreader     reader;
    const struct decoder_ops *ops;
    struct decoder    *dec;
    struct stream_info info;
};
int  track_open(struct track *t, const char *path, struct stream_info *info_out);
int  track_open_memory(struct track *t, const void *data, size_t size, const char *name);
long track_read(struct track *t, int32_t *out, size_t max_frames);
int64_t track_seek(struct track *t, uint64_t frame);
void track_close(struct track *t);

/* FLAC's MD5 of all decoded samples, for checking a decode (md5.c). */
struct md5 {
    uint32_t state[4];
    uint64_t length;
    uint8_t  block[64];
    size_t   used;
};
void md5_init(struct md5 *m);
void md5_update(struct md5 *m, const void *data, size_t size);
void md5_final(struct md5 *m, uint8_t out[16]);
/* The STREAMINFO MD5 of a FLAC decoder (all zero if none was stored). */
bool flac_stream_md5(const struct decoder *d, uint8_t out[16]);

/* ================================================================ tags == */

#define TAG_TEXT_MAX 128

struct tags {
    char     title[TAG_TEXT_MAX];
    char     artist[TAG_TEXT_MAX];
    char     album[TAG_TEXT_MAX];
    char     album_artist[TAG_TEXT_MAX];
    char     genre[64];
    uint16_t track, track_total, disc;
    uint16_t year;
    /* An embedded picture we can show (BMP only): where it is in the file. */
    uint64_t cover_offset;
    uint32_t cover_size;
};

/* Everything the library keeps about a file. */
struct track_meta {
    struct stream_info info;
    struct tags        tags;
    uint64_t           file_size;
    int64_t            modified;
    uint32_t           duration_ms;
    int                error;       /* 0, or why it can't be played          */
};

/*
 * Read a file's tags and stream facts cheaply (a few small reads: the
 * library calls it for every file it finds). Always fills `out`, even
 * for a file it can't play (error then says why).
 */
int  probe_file(const char *path, struct track_meta *out);
int  probe_reader(struct mreader *r, const char *name, struct track_meta *out);

/* The parsers, for the self-test and the probe. Each fills only the
 * fields it finds (empty ones stay as they were). */
bool tags_parse_id3v2(struct mreader *r, struct tags *t);  /* at an "ID3" */
bool tags_parse_id3v1(const uint8_t block[128], struct tags *t);
void tags_parse_vorbis(const uint8_t *data, size_t size, struct tags *t);
void tags_parse_riff_info(const uint8_t *data, size_t size, struct tags *t);
/* Size of an ID3v2 tag that starts at the reader's position (0: none). */
uint64_t id3v2_size(struct mreader *r);
/* Latin-1 / UTF-16 / UTF-8 to UTF-8, trimmed, into out[size]. */
void text_to_utf8(int encoding, const uint8_t *p, size_t n, char *out, size_t size);
/* "Bohemian Rhapsody" -> "BR"; "abba" -> "A": the initials for a cover. */
void tags_initials(const char *text, char out[8]);

/* ========================================================== resampling == */

/*
 * Any rate and 1..8 channels in, 48 kHz 16-bit stereo out (resample.c).
 *
 * Channels: mono is copied to both sides; more than two are folded down
 * the usual way (centre and surrounds at -3 dB into both sides, the LFE
 * left out), scaled so it can't clip.
 *
 * Rate: a polyphase windowed-sinc filter (Kaiser window, 64 taps going
 * up, more going down so the cut-off follows the lower rate). For a rate
 * whose ratio to 48000 is a small fraction (44100 = 147/160) there is one
 * filter row per output position and it is exact; other rates blend the
 * two nearest of 1024 rows.
 */
#define RS_MAX_TAPS     192
#define RS_HISTORY      (RS_MAX_TAPS + 64)

struct resampler {
    uint32_t in_rate;
    uint16_t channels;
    bool     bypass;                /* 48 kHz in: no filter                  */
    bool     exact;                 /* a row per output position             */
    uint32_t taps;
    uint32_t phases;                /* rows of coef                          */
    uint32_t step;                  /* exact: M input samples ...            */
    uint32_t out_per_in;            /* ... per L outputs                     */
    uint32_t phase;                 /* exact: 0..L-1, the position's fraction */
    uint32_t ipos;                  /* exact: first tap's index in hist      */
    uint64_t step_frac;             /* !exact: input per output, 32.32       */
    uint64_t pos_frac;              /* !exact: first tap's position, 32.32   */
    int32_t *coef;                  /* rows x taps, Q28                      */
    /* Input folded to stereo, Q23, waiting to be used. */
    int32_t  hist[2][RS_HISTORY * 2];
    uint32_t hist_len;
    int32_t  mix_left[DEC_MAX_CHANNELS], mix_right[DEC_MAX_CHANNELS];   /* Q14 */
};

/* (Re)initialise; keeps the filter table when the rate is the same. A
 * zeroed struct is a valid empty one. */
int  resampler_init(struct resampler *rs, uint32_t in_rate, uint16_t channels);
void resampler_free(struct resampler *rs);
void resampler_reset(struct resampler *rs);         /* forget the history */
/*
 * Convert `frames` input frames into out (stereo frames); returns how many
 * were made. out_max must be at least resampler_out_max(frames): input
 * the filter can't use yet (it needs future samples) is kept inside.
 */
size_t resampler_process(struct resampler *rs, const int32_t *in, size_t frames,
                         int16_t *out, size_t out_max);
/* At the end of a stream: let the samples still inside out. */
size_t resampler_flush(struct resampler *rs, int16_t *out, size_t out_max);
size_t resampler_out_max(const struct resampler *rs, size_t in_frames);
/* How far the output lags behind the input, in output frames. */
uint32_t resampler_delay(const struct resampler *rs);

/* sin and cos in double precision, for tables (no libm in Kovalen). */
double music_sin(double x);
double music_cos(double x);

/* ============================================================== engine == */

/*
 * The player engine (player.c): decodes ahead into a ring of ready 48 kHz
 * frames and feeds the driver from it, from the program's event loop -
 * Kovalen programs have one thread, so nothing here ever waits.
 *
 *   player_pump()   call it often (every ~20 ms is plenty). It tops up
 *                   the driver, then decodes for at most `budget_ms` to
 *                   refill the ring. The ring holds RING_SECONDS: the
 *                   decoder may stall far longer than the driver may.
 *
 * GAPLESS: when the decoder reaches the end of a track, the engine asks
 * `next` (the queue, normally) for the following one and decodes it into
 * the ring right behind - there is no gap between them. When both have
 * the same rate the resampler simply runs on, as if it were one stream.
 * The ring knows where each track starts ("segments"); the track the
 * listener HEARS changes only when the driver has played up to there.
 *
 * POSITION: what has been heard = frames given to the driver minus what
 * the driver still holds (audio_info.queued_bytes).
 *
 * NO CLICKS: pausing, seeking and skipping use AUDIO_FADE_OUT, which
 * fades what the driver holds over a few milliseconds and says how much
 * it threw away; the engine rewinds by exactly that, so a resume
 * continues where the sound stopped. New sound fades in.
 *
 * The output is an interface (struct audio_out), so the self-test runs
 * the engine against a pretend sound card with a pretend clock.
 */
#define RING_SECONDS    4
#define RING_FRAMES     (AUDIO_SAMPLE_RATE * RING_SECONDS)
#define SEGMENTS_MAX    8
#define FADE_MS         12
#define FADE_FRAMES     (AUDIO_SAMPLE_RATE / 1000 * FADE_MS)
#define DECODE_CHUNK    4096        /* input frames per decoder call         */

struct audio_out {
    void    *context;
    /* 0 or -ENODEV; the bytes the driver holds and can hold at most. */
    int     (*info)(void *context, uint32_t *queued, uint32_t *capacity);
    long    (*play)(void *context, const void *samples, size_t bytes);
    /* Fade over `ms`, drop the rest; returns the bytes dropped. */
    long    (*fade)(void *context, uint32_t ms);
};
extern const struct audio_out system_audio_out;

/* What the engine needs from its owner: the track after the one it has
 * just finished decoding. Fill path and id; false: nothing follows. */
struct player_next {
    void *context;
    bool (*next)(void *context, char *path, size_t size, uint32_t *id);
};

enum player_state { PLAYER_STOPPED, PLAYER_PLAYING, PLAYER_PAUSED };

struct segment {
    uint32_t id;                    /* the caller's id for the track         */
    uint64_t start;                 /* ring frame where it starts            */
    uint64_t offset;                /* its own 48 kHz frame there (a seek)   */
    uint64_t length;                /* 48 kHz frames of the track (0: ?)     */
    uint32_t serial;                /* tells two plays of one song apart     */
    char    *path;
};

struct player {
    enum player_state state;
    struct audio_out  out;
    struct player_next next;
    /* Decoding: the track being read into the ring (NULL: none). It is
     * in memory of its own: the decoder points at the reader inside. */
    struct track     *track;
    char              track_path[MUSIC_PATH_MAX];
    uint32_t          track_id;
    uint64_t          track_in;         /* its frames decoded (since its segment) */
    struct resampler  rs;
    bool              rs_flushed;       /* the last track was let out: reset  */
    /* The resampler as it was where the last track ended and the next one
     * began (same rate): taking the next track back restores it. */
    struct resampler  rs_boundary;
    bool              boundary_valid;
    uint64_t          boundary_written; /* `written` at that moment          */
    bool              decode_done;      /* asked for more: nothing follows   */
    int32_t          *decode_buf;       /* decoder output                    */
    int16_t          *resample_buf;
    size_t            resample_max;     /* frames resample_buf holds         */
    /* The ring: absolute frame numbers; it holds [heard, written). */
    int16_t          *ring;
    uint64_t          written;          /* decoded up to here                */
    uint64_t          fed;              /* given to the driver up to here    */
    uint64_t          heard;            /* fed - what the driver still holds */
    uint32_t          ramp;             /* frames to fade in, when fed       */
    struct segment    seg[SEGMENTS_MAX];
    int               seg_count;
    uint32_t          heard_id;         /* id of the segment heard now       */
    uint32_t          heard_serial;
    uint32_t          next_serial;
    uint32_t          queued_bytes;     /* the driver's, when last asked     */
    int               last_error;       /* of the last track that failed    */
    char              error_path[MUSIC_PATH_MAX];
    bool              no_device;        /* the computer has no sound         */
    /* Statistics, for the self-test and Properties. */
    uint64_t          underruns;        /* the driver ran dry while playing */
    uint64_t          decode_us;
    uint64_t          decoded_frames;   /* 48 kHz frames made                */
};

/* Events from player_pump() and the calls below (flags). */
#define PLAYER_EV_TRACK_CHANGED  (1u << 0)  /* heard_id changed              */
#define PLAYER_EV_ENDED          (1u << 1)  /* everything was played         */
#define PLAYER_EV_ERROR          (1u << 2)  /* a track failed (last_error)   */
#define PLAYER_EV_POSITION       (1u << 3)  /* the position moved            */

int      player_init(struct player *p, const struct audio_out *out,
                     const struct player_next *next);
void     player_free(struct player *p);
/* Start playing `path` (as track `id`) at `start_ms`, cutting off what
 * plays now (faded out). < 0: the file can't be played (nothing changes). */
int      player_play(struct player *p, const char *path, uint32_t id, uint64_t start_ms);
void     player_pause(struct player *p);
void     player_resume(struct player *p);
void     player_stop(struct player *p);
/* Seek in the track being heard. */
int      player_seek(struct player *p, uint64_t ms);
/* The queue changed: take back a next track decoded ahead (if the driver
 * hasn't been given any of it), so the new next one is asked for. True
 * if the engine now asks again for what follows the track heard. */
bool     player_requeue(struct player *p);
unsigned player_pump(struct player *p, uint32_t budget_ms);
/* What is heard now: its id (0: nothing), position and length (0: ?). */
uint32_t player_heard_id(const struct player *p);
uint64_t player_position_ms(const struct player *p);
uint64_t player_length_ms(const struct player *p);
/* Frames ready ahead of the driver (for the self-test, and a buffer meter). */
uint64_t player_buffered(const struct player *p);
/* Copy up to `frames` of what is being heard now (for the visualiser). */
size_t   player_peek_heard(const struct player *p, int16_t *out, size_t frames);

/* =============================================================== queue == */

/*
 * The play queue: song ids in the order they will play, and which one is
 * current. Shuffle reorders what comes AFTER the current song (and puts
 * the original order back when switched off), so the queue on screen is
 * always the real order. Repeat: off, all (wrap around), one.
 */
enum repeat_mode { REPEAT_OFF, REPEAT_ALL, REPEAT_ONE };

struct play_queue {
    uint32_t *items;
    size_t    count, capacity;
    long      current;              /* index, -1 = none                      */
    bool      shuffle;
    enum repeat_mode repeat;
    uint32_t *original;             /* the order before shuffling            */
    size_t    original_count, original_capacity;
    uint64_t  seed;
    uint32_t  version;              /* bumped on every change                */
};

void   queue_init(struct play_queue *q, uint64_t seed);
void   queue_free(struct play_queue *q);
/* Replace everything with `ids`, starting at `start`. */
int    queue_set(struct play_queue *q, const uint32_t *ids, size_t count, size_t start);
int    queue_play_next(struct play_queue *q, uint32_t id);     /* after current */
int    queue_append(struct play_queue *q, uint32_t id);
bool   queue_remove(struct play_queue *q, size_t index);
bool   queue_move(struct play_queue *q, size_t from, size_t to);
void   queue_clear(struct play_queue *q);
/* A deep copy of `from` into `to` (overwritten, not freed): 0 or -ENOMEM
 * (then `to` is untouched). Clear queue keeps one for its undo. */
int    queue_copy(struct play_queue *to, const struct play_queue *from);
void   queue_set_shuffle(struct play_queue *q, bool on);
/* The index that follows `index` (repeat applied); -1 at the end. The
 * user's Next button skips a repeat-one; the automatic advance doesn't. */
long   queue_after(const struct play_queue *q, long index, bool user);
long   queue_before(const struct play_queue *q, long index);
bool   queue_current_id(const struct play_queue *q, uint32_t *id);
/* Remove every entry with this id (a song that disappeared). */
void   queue_forget(struct play_queue *q, uint32_t id);
/* A small pseudo-random generator (xorshift), seeded from the clock. */
uint32_t rng_next(uint64_t *state);

/* ============================================================= library == */

/*
 * The songs Music knows: what scanning the library folders found, plus
 * files opened directly (`music FILE`, Files' "Open with"), which are
 * not saved. Each song has an id that stays the same while the program
 * runs (the queue refers to songs by id).
 *
 * Views are lists of song indexes, made by filtering (search, an album,
 * an artist, a folder) and sorting by a column; albums, artists and
 * folders are groups made from the songs.
 */
struct song {
    uint32_t id;
    char    *path;
    char    *title, *artist, *album, *album_artist, *genre;
    uint16_t track, disc, year;
    uint32_t duration_ms;
    uint32_t rate, bitrate;
    uint16_t channels, bits;
    uint8_t  format;                /* enum audio_format                     */
    bool     transient;             /* opened directly, not in a library folder */
    bool     seen;                  /* found by the scan in progress         */
    int16_t  error;                 /* why it can't be played (0: it can)    */
    uint64_t file_size;
    int64_t  modified;
    uint64_t cover_offset;
    uint32_t cover_size;
};

enum sort_column { SORT_TRACK, SORT_TITLE, SORT_ARTIST, SORT_ALBUM, SORT_YEAR,
                   SORT_TIME, SORT_FORMAT, SORT_COUNT };

struct group {                      /* an album, an artist or a folder       */
    char    *name;                  /* (owned, like sub)                     */
    char    *sub;                   /* album: its artist; folder: full path  */
    uint32_t first_song;            /* index of a song in it (for its cover) */
    uint32_t songs;
    uint32_t duration_ms;
    uint16_t year;
};

#define LIBRARY_MAX_SONGS   20000
#define LIBRARY_MAX_FOLDERS 16
#define SCAN_MAX_DEPTH      12

struct scan_dir {
    int  handle;
    char path[MUSIC_PATH_MAX];
};

struct library {
    struct song *songs;
    size_t       count, capacity;
    uint32_t     next_id;
    char        *folders[LIBRARY_MAX_FOLDERS];
    size_t       folder_count;
    uint32_t     version;           /* bumped when songs change              */
    bool         dirty;             /* differs from the cache file           */
    /* Path -> song index, open addressing (rebuilt when songs go). */
    uint32_t    *hash;
    size_t       hash_cap;
    /* The scan in progress. */
    bool         scanning;
    struct scan_dir stack[SCAN_MAX_DEPTH];
    int          depth;
    size_t       scan_folder;       /* which library folder                  */
    uint32_t     scan_found, scan_probed, scan_removed;
    char         scan_now[MUSIC_PATH_MAX];  /* the folder being read        */
};

void   library_init(struct library *lib);
void   library_free(struct library *lib);
int    library_add_folder(struct library *lib, const char *path);
bool   library_remove_folder(struct library *lib, size_t index);
/* Is `path` inside one of the library folders? */
bool   library_in_folders(const struct library *lib, const char *path);
/* Add (or find) a song from a file; probes it if it is new. */
long   library_add_file(struct library *lib, const char *path, bool transient);
long   library_find_path(const struct library *lib, const char *path);
long   library_find_id(const struct library *lib, uint32_t id);
void   library_song_from_meta(struct song *s, const char *path, const struct track_meta *m);
/* Scanning, a little at a time: start, then step until it returns false. */
void   library_scan_start(struct library *lib);
bool   library_scan_step(struct library *lib, uint32_t budget_ms);
void   library_scan_cancel(struct library *lib);
/* The cache in /config (atomic save). */
#define LIBRARY_CACHE_PATH  "/config/music-library.txt"
int    library_load(struct library *lib, const char *path);
int    library_save(struct library *lib, const char *path);

/* A copy of s in new memory; NULL for NULL, "" or no memory. */
char  *text_dup(const char *s);
/* Comparing and finding text, ignoring case (ASCII letters). */
int    text_compare(const char *a, const char *b);
bool   text_contains(const char *haystack, const char *needle);
/* The song's display strings: title (or the file name), artist, album. */
const char *song_title(const struct song *s);
const char *song_artist(const struct song *s);
const char *song_album(const struct song *s);
/* "3:07", "1:02:03" */
void   format_duration(uint32_t ms, char *out, size_t size);

/* Sort `idx` (song indexes) by a column; stable, so a sort by artist
 * keeps an earlier sort by album inside each artist. */
void   library_sort(const struct library *lib, uint32_t *idx, size_t count,
                    enum sort_column column, bool descending);
/* Songs matching a search (title, artist, album, file name). */
bool   song_matches(const struct song *s, const char *search);

enum group_kind { GROUP_ALBUM, GROUP_ARTIST, GROUP_FOLDER };
/* Make the groups of a kind (playable songs only), sorted by name;
 * returns how many. Free them with library_groups_free(). */
size_t library_groups(const struct library *lib, enum group_kind kind, struct group **out);
void   library_groups_free(struct group *groups, size_t count);
bool   song_in_group(const struct song *s, enum group_kind kind, const struct group *g);

/* ============================================================ playlists == */
/* playlist.c: named lists of song paths, and the queue kept between
 * runs, in one text file read with every size bounded. */

#define PLAYLISTS_MAX        100
#define PLAYLIST_NAME_MAX    64          /* bytes with the NUL               */
#define PLAYLIST_SONGS_MAX   5000
#define PLAYLIST_LINE_MAX    (MUSIC_PATH_MAX * 2 + 16)
#define PLAYLISTS_FILE_MAX   (8u << 20)

struct playlist {
    char    name[PLAYLIST_NAME_MAX];
    char  **paths;                  /* owned                                 */
    size_t  count, capacity;
};

struct playlists {
    struct playlist *lists;
    size_t   count, capacity;
    struct playlist queue;          /* the queue as it was saved (paths)     */
    bool     has_queue;
    long     queue_current;         /* -1: none                              */
    uint32_t version;               /* bumped on every change of the lists   */
};

/* A name as kept: spaces at the ends trimmed, 1..63 bytes, no control
 * characters. 0, -EINVAL or -ENAMETOOLONG. */
int  playlist_name_check(const char *name, char *out, size_t size);
long playlist_find(const struct playlists *pl, const char *name);
/* The new list's index, or -EINVAL/-ENAMETOOLONG (the name), -EEXIST,
 * -ENOSPC (PLAYLISTS_MAX), -ENOMEM. */
long playlist_create(struct playlists *pl, const char *name);
int  playlist_rename(struct playlists *pl, size_t index, const char *name);
int  playlist_delete(struct playlists *pl, size_t index);
/* An absolute path without control characters: 0, -EINVAL, -ENAMETOOLONG,
 * -ENOSPC (PLAYLIST_SONGS_MAX), -ENOMEM. */
int  playlist_add_path(struct playlist *p, const char *path);
bool playlist_remove_at(struct playlist *p, size_t at);
bool playlist_move(struct playlist *p, size_t from, size_t to);
void playlists_free(struct playlists *pl);
/* Read the file's text (changed in place; text[size] must be '\0'). Lines
 * that break a rule are skipped and counted. 0, -EINVAL (not this
 * format), -EFBIG. */
int  playlists_parse(struct playlists *pl, char *text, size_t size, size_t *skipped);
int  playlists_load(struct playlists *pl, const char *path, size_t *skipped);
/* The file's text (malloc'd), or -ENOMEM. */
int  playlists_text(const struct playlists *pl, char **text, size_t *size);
int  playlists_save(const struct playlists *pl, const char *path);

/* ============================================================ self-test == */

/* The files the self-test decodes (testdata.c): a FLAC, or an MP3 and
 * ffmpeg's decode of it (see tools/make_music_tests.py). */
struct test_file {
    const char    *name;
    const uint8_t *data, *end;
    const uint8_t *ref, *ref_end;
};
extern const struct test_file music_test_files[];
extern const size_t music_test_file_count;

/* `music --selftest [fast]`: 0 if every check passed (selftest.c). */
int music_selftest(int argc, char **argv);
/* `music --selftest save PATH N`: a library made from N saved to PATH as
 * the library cache is (library_save; the power-cut test). 0 or 1. */
int music_save_only(const char *path, const char *number);

#endif
