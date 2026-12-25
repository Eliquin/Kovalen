/*
 * recorder.h - the Recorder: record from the microphone, play it back,
 * keep the recordings (docs/AUDIO.md "The Recorder"; like Windows 11's
 * Sound Recorder, in Kovalen's look).
 *
 *   +-----------------------------+--------------------------------------+
 *   | Recordings          [Open]  |                                      |
 *   |-----------------------------|              00:12.4                 |
 *   | > Recording 3     00:12     |      ||||||||||||........  (level)   |
 *   |   Recording 2     01:40     |                                      |
 *   |   Interview       12:03     |        ( Pause )  ( (o) Stop )       |
 *   |                             |                                      |
 *   |                             |  Recording 2           01:40         |
 *   |                             |  ====O--------------   (position)    |
 *   |                             |  [>] Play   Rename  Save as  Delete  |
 *   +-----------------------------+--------------------------------------+
 *
 * THE PIECES
 *   lib/wav.c   the WAV reader, shared with Music (include/wav.h: the
 *               formats, the strict walk, the 96 kHz filter) and writer
 *   model.c     recording, playing, the list of recordings, saving; it
 *               knows nothing of windows - selftest.c drives it headless
 *               through a fake microphone and a fake speaker
 *   view.c      the window (kui): view and update
 *   selftest.c  `recorder --selftest`, with golden pictures
 *
 * RECORDING. 48 kHz, 16-bit, mono (what a voice needs; abi/audio.h's
 * capture stream converts), streamed to the disk as it comes (struct
 * rec_take, K665), at most RECORDER_MAX_FRAMES (12 hours: what a WAV
 * file's sizes can say). It goes into the recordings folder
 * (~/Recordings) as "Recording N.wav", made the safe save's way
 * (docs/SAFE_SAVING.md): a temporary name until Stop, sizes written and
 * synced every 10 s; a crash or power cut leaves a file the next start
 * finishes as a recording (rec_init), a full disk stops the take and
 * keeps what was written. Without a folder the take goes to /tmp and
 * waits for Save as. The level
 * meter is the stream's own peak (the kernel's); the time is the frames
 * read, not a clock. Pausing keeps the stream open (the indicator still
 * shows it: the person sees the microphone is held) but drops what comes.
 *
 * PLAYING. From the file, a block at a time (rec_sound_read): any WAV
 * that wav.h plays, 16-bit stereo or mono out, files above 48 kHz
 * filtered down to a half or a quarter of their rate. Save as copies the
 * file as it is (rec_copy_sound): nothing is lost to the 16-bit output.
 *
 * PERMISSION. The first time, the kernel refuses (-EACCES) and the app
 * asks (AUDIO_MIC_ASK): the system shows its own window, the person
 * answers there, and the app tries again when told it may (it checks
 * AUDIO_MIC_INFO each second while it waits). A refusal shows the rule
 * the kernel gave, word for word, with where to change it.
 *
 * AGENTS. Every control is named, and the state is honest in the meaning
 * tree (recording or not, the time, the file). An agent may play, pause,
 * list and open; starting a recording, deleting and renaming are the
 * person's alone (KUI_PERSON_ONLY) - and the kernel refuses an agent the
 * microphone in any case (no SYS_AUDIO in its lot).
 */
#ifndef RECORDER_H
#define RECORDER_H

#include "kovalen.h"
#include "kui/kui.h"
#include "wav.h"

#define RECORDER_RATE         48000u
/* The most a take holds: what a WAV file's 32-bit sizes can say, 12 h
 * 25 min at 48 kHz 16-bit mono. */
#define RECORDER_MAX_FRAMES   ((size_t)(WAV_WRITE_DATA_MAX / 2))
#define RECORDER_SYNC_FRAMES  (RECORDER_RATE * 10)  /* sizes written, synced: 10 s */
#define RECORDER_LIST_MAX     200
#define RECORDER_NAME_MAX     64                  /* a recording's name     */
#define RECORDER_READ_FRAMES  4800                /* 100 ms per read        */
#define RECORDER_TICK_MS      50

enum {
    MSG_RECORD = 1,         /* start, or go on after a pause              */
    MSG_PAUSE,
    MSG_STOP,
    MSG_PLAY,               /* play or pause the chosen recording          */
    MSG_SEEK,               /* the position slider                         */
    MSG_LIST,               /* the list: a recording chosen                */
    MSG_OPEN,               /* Open... (the system chooser)               */
    MSG_SAVE_AS,
    MSG_RENAME,             /* opens the rename dialog                     */
    MSG_RENAME_TEXT,
    MSG_RENAME_OK,
    MSG_RENAME_CANCEL,
    MSG_DELETE,             /* opens the delete question                   */
    MSG_DELETE_OK,
    MSG_DELETE_CANCEL,
    MSG_CHOOSER,            /* the chooser's answers                       */
    MSG_TICK,
    MSG_NOTICE_CLOSE,
    MSG_KEYS,
    MSG_CHOICES,
    MSG_CLOSE,
};

enum rec_state { REC_IDLE, REC_ASKING, REC_RECORDING, REC_PAUSED };

/* Where the sound comes from and goes to: the real microphone and
 * speaker, or the self-test's fakes. Each returns what the system call
 * it stands for returns. */
struct rec_io {
    int  (*capture_open)(void *user);                    /* a handle      */
    long (*capture_read)(void *user, int h, int16_t *out, size_t frames);
    int  (*capture_peak)(void *user, int h);             /* 0..32767      */
    void (*capture_close)(void *user, int h);
    int  (*mic_info)(void *user, struct audio_mic_info *out);
    int  (*mic_ask)(void *user);
    int  (*play_open)(void *user, uint32_t channels, uint32_t rate);
    long (*play_write)(void *user, int h, const int16_t *samples, size_t frames,
                       uint32_t channels);
    int  (*play_position)(void *user, int h, uint64_t *frames);
    void (*play_close)(void *user, int h);
    void *user;
};

struct rec_item {
    char     name[RECORDER_NAME_MAX];       /* without ".wav"             */
    uint64_t seconds;                       /* its length                 */
    int64_t  modified;
};

/* What is being recorded: streamed into its file as it comes (K665).
 * The file is the safe save's temporary one, "NAME.wav.kvsave-PID-N"
 * next to where it goes; every RECORDER_SYNC_FRAMES its header gets the
 * sizes so far and it is synced, so a crash or power cut leaves a WAV
 * that plays up to the last sync - and the next start finishes it
 * (rec_init: "recovered"). Stop writes the final sizes, syncs and gives
 * it its name. */
struct rec_take {
    struct file_save save;                  /* save.handle: -1 when none  */
    size_t   frames;                        /* written whole              */
    size_t   synced;                        /* in the header, synced      */
    char     name[RECORDER_NAME_MAX];       /* what it will be called     */
    bool     temporary;                     /* /tmp: no recordings folder */
    int      write_error;                   /* the disk failed: stop      */
};

/* The sound chosen for playing: a WAV file, kept open and read as it
 * plays (a long or 96 kHz file is never held whole in memory). */
struct rec_sound {
    int      handle;                        /* the file; -1 none          */
    struct wav_info wav;                    /* its format (wav_parse)     */
    size_t   frames;                        /* as played: rate / factor   */
    uint32_t channels, rate;                /* as played                  */
    bool     temporary;                     /* ours in /tmp: deleted when let go */
    char     name[RECORDER_NAME_MAX];       /* "" none                    */
    char     path[FILE_PATH_MAX];           /* where it is                */
};

struct recorder {
    struct rec_io io;
    char     folder[FILE_PATH_MAX];         /* the recordings ("" none)   */
    char     folder_problem[128];
    enum rec_state state;
    int      capture;                       /* handle, or -1              */
    int      peak;                          /* the meter, 0..32767        */
    struct rec_take take;                   /* recording now              */
    struct rec_sound sound;                 /* chosen, for playing        */
    /* Playing */
    int      play;                          /* handle, or -1              */
    bool     playing;
    size_t   play_from;                     /* frame the stream started at */
    size_t   play_written;                  /* frames given to the stream  */
    size_t   position;                      /* frame heard now            */
    /* The list */
    struct rec_item items[RECORDER_LIST_MAX];
    int      count;
    int      chosen;                        /* -1 none                    */
    /* Dialogs and notices */
    bool     renaming, deleting;
    char     rename_text[RECORDER_NAME_MAX];
    char     notice[240];
    bool     notice_error;
    char     rule[96];                      /* the kernel's words, asking */
    uint32_t choose_request, choose_mode;
    uint64_t ask_next_ms;                   /* when to look at the answer */
    kui_app *app;
    int      timer;
};

/* model.c */
void rec_init(struct recorder *r, const struct rec_io *io, const char *folder);
void rec_free(struct recorder *r);
int  rec_record(struct recorder *r, uint64_t now_ms);   /* start or resume */
void rec_pause(struct recorder *r);
int  rec_stop(struct recorder *r);                      /* and save        */
void rec_tick(struct recorder *r, uint64_t now_ms);
void rec_refresh_list(struct recorder *r);
int  rec_choose(struct recorder *r, int index);         /* load for playing */
/* Choose the WAV file open as `handle` (at `path`) for playing; on
 * success the Recorder keeps the handle (closed when the sound is let
 * go), on failure the caller still has it. */
int  rec_load_file(struct recorder *r, int handle, const char *path);
int  rec_play(struct recorder *r);                      /* play / pause    */
void rec_seek(struct recorder *r, size_t frame);
int  rec_rename(struct recorder *r, int index, const char *name);
int  rec_delete(struct recorder *r, int index);
/* `count` frames from `first` of the sound as played (16-bit, its
 * channels, at s->rate): how many (fewer at the end), or an error. */
long rec_sound_read(struct rec_sound *s, size_t first, size_t count, int16_t *out);
/* Save as: the chosen file, byte for byte, into `handle`. */
int  rec_copy_sound(const struct rec_sound *s, int handle);
bool rec_name_ok(const char *name);
void rec_time_text(uint64_t frames, uint32_t rate, bool tenths, char *out, size_t size);
void rec_notice(struct recorder *r, bool error, const char *format, ...) PRINTF_FORMAT(3, 4);
/* The real microphone and speaker. */
extern const struct rec_io rec_real_io;

/* view.c */
void rec_view(kui_ui *ui, const void *state, void *user);
void rec_update(kui_app *app, void *state, const struct kui_msg *m, void *user);

/* selftest.c */
int  rec_selftest(void);

#endif
