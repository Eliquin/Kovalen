/*
 * model.c - the Recorder's work without a window: recording, playing,
 * the list of recordings and their files (recorder.h says what and why).
 * Every sound goes through struct rec_io, so selftest.c runs all of it
 * with a fake microphone and speaker.
 */
#include "recorder.h"
#include <stdarg.h>

#define GROW_FRAMES      (RECORDER_RATE * 10)        /* the take grows 10 s at a time */
#define PLAY_AHEAD       (RECORDER_RATE / 4)         /* frames queued ahead (250 ms)  */
#define ASK_LOOK_MS      1000

void rec_notice(struct recorder *r, bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(r->notice, sizeof r->notice, format, args);
    va_end(args);
    r->notice_error = error;
}

void rec_time_text(uint64_t frames, uint32_t rate, bool tenths, char *out, size_t size)
{
    uint64_t tenth = rate > 0 ? frames * 10 / rate : 0;
    uint64_t s = tenth / 10, m = s / 60, h = m / 60;
    if (h > 0)
        snprintf(out, size, "%lu:%02lu:%02lu", (unsigned long)h, (unsigned long)(m % 60),
                 (unsigned long)(s % 60));
    else if (tenths)
        snprintf(out, size, "%02lu:%02lu.%lu", (unsigned long)m, (unsigned long)(s % 60),
                 (unsigned long)(tenth % 10));
    else
        snprintf(out, size, "%02lu:%02lu", (unsigned long)m, (unsigned long)(s % 60));
}

/* A name the person may give: 1..63 bytes, printable, no '/', not "." or
 * "..", no leading or trailing blank (the file is NAME.wav). */
bool rec_name_ok(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n >= RECORDER_NAME_MAX || name[0] == ' ' || name[n - 1] == ' ')
        return false;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\')
            return false;
    }
    return true;
}

static void sound_free(struct rec_sound *s)
{
    free(s->samples);
    memset(s, 0, sizeof *s);
}

void rec_init(struct recorder *r, const struct rec_io *io, const char *folder)
{
    memset(r, 0, sizeof *r);
    r->io = *io;
    r->capture = -1;
    r->play = -1;
    r->chosen = -1;
    if (folder != NULL)
        strlcpy(r->folder, folder, sizeof r->folder);
    if (r->folder[0] != '\0') {
        struct file_info info;
        int err = file_stat(r->folder, &info);
        if (err == -ENOENT)
            err = dir_create(r->folder);
        else if (err == 0 && info.type != FILE_TYPE_DIR)
            err = -ENOTDIR;
        if (err < 0) {
            snprintf(r->folder_problem, sizeof r->folder_problem,
                     "The recordings folder %s can't be used: %s", r->folder, error_name(err));
            r->folder[0] = '\0';
        }
    }
    rec_refresh_list(r);
}

static void stop_playing(struct recorder *r)
{
    if (r->play >= 0)
        r->io.play_close(r->io.user, r->play);
    r->play = -1;
    r->playing = false;
}

static void close_capture(struct recorder *r)
{
    if (r->capture >= 0)
        r->io.capture_close(r->io.user, r->capture);
    r->capture = -1;
    r->peak = 0;
}

void rec_free(struct recorder *r)
{
    stop_playing(r);
    close_capture(r);
    sound_free(&r->take);
    sound_free(&r->sound);
}

/* ------------------------------------------------------------- record -- */

static int open_capture(struct recorder *r, uint64_t now_ms)
{
    int h = r->io.capture_open(r->io.user);
    if (h >= 0) {
        r->capture = h;
        return 0;
    }
    if (h != -EACCES)
        return h;
    /* Not allowed (yet): what the kernel says, and ask if it may. */
    struct audio_mic_info info;
    if (r->io.mic_info(r->io.user, &info) == 0) {
        info.rule[sizeof info.rule - 1] = '\0';
        strlcpy(r->rule, info.rule, sizeof r->rule);
        if (info.access == AUDIO_MIC_ACCESS_NOT_ASKED || info.access == AUDIO_MIC_ACCESS_ASKING) {
            int asked = r->io.mic_ask(r->io.user);
            if (asked == 0 || asked == -EALREADY) {
                r->state = REC_ASKING;
                r->ask_next_ms = now_ms + ASK_LOOK_MS;
                return 0;
            }
        }
    }
    return -EACCES;
}

int rec_record(struct recorder *r, uint64_t now_ms)
{
    if (r->state == REC_RECORDING || r->state == REC_ASKING)
        return 0;
    if (r->state == REC_PAUSED) {
        r->state = REC_RECORDING;       /* the stream stayed open */
        return 0;
    }
    stop_playing(r);
    r->notice[0] = '\0';
    sound_free(&r->take);
    r->take.channels = 1;
    r->take.rate = RECORDER_RATE;
    int err = open_capture(r, now_ms);
    if (err < 0) {
        if (err == -EACCES)
            rec_notice(r, true, "The Recorder may not use the microphone: %s. Settings > "
                       "Privacy & Security > Microphone has the apps that asked.",
                       r->rule[0] != '\0' ? r->rule : "refused");
        else if (err == -ENODEV)
            rec_notice(r, true, "There is no microphone to record from.");
        else if (err == -EIO)
            rec_notice(r, true, "The microphone failed; it works again after a restart.");
        else
            rec_notice(r, true, "The microphone can't be used: %s.", error_name(err));
        return err;
    }
    if (r->state != REC_ASKING)
        r->state = REC_RECORDING;
    return 0;
}

void rec_pause(struct recorder *r)
{
    if (r->state == REC_RECORDING)
        r->state = REC_PAUSED;
    else if (r->playing)
        (void)rec_play(r);              /* Pause pauses what plays, too */
}

/* "Recording N": one past the highest N in the list. */
static void next_name(const struct recorder *r, char *out, size_t size)
{
    unsigned high = 0;
    for (int i = 0; i < r->count; i++) {
        const char *n = r->items[i].name;
        if (strncmp(n, "Recording ", 10) != 0)
            continue;
        unsigned v = 0;
        const char *d = n + 10;
        while (*d >= '0' && *d <= '9' && v < 100000)
            v = v * 10 + (unsigned)(*d++ - '0');
        if (*d == '\0' && v > high)
            high = v;
    }
    snprintf(out, size, "Recording %u", high + 1);
}

int rec_write_wav(const struct rec_sound *s, int handle)
{
    uint64_t bytes = (uint64_t)s->frames * s->channels * 2;
    if (bytes > WAV_DATA_MAX)
        return -EFBIG;
    uint8_t header[WAV_HEADER_BYTES];
    wav_header(header, (uint16_t)s->channels, s->rate, (uint32_t)bytes);
    long n = file_write(handle, header, sizeof header);
    if (n != (long)sizeof header)
        return n < 0 ? (int)n : -EIO;
    const uint8_t *p = (const uint8_t *)s->samples;   /* little-endian, as WAV */
    while (bytes > 0) {
        size_t chunk = bytes < (1u << 20) ? (size_t)bytes : (1u << 20);
        n = file_write(handle, p, chunk);
        if (n <= 0)
            return n < 0 ? (int)n : -EIO;
        p += n;
        bytes -= (uint64_t)n;
    }
    return 0;
}

static int save_take(struct recorder *r, const char *name)
{
    char path[FILE_PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s.wav", r->folder, name) >= sizeof path)
        return -ENAMETOOLONG;
    struct file_save fs;
    int err = file_save_begin(&fs, path);
    if (err < 0)
        return err;
    uint8_t header[WAV_HEADER_BYTES];
    uint64_t bytes = (uint64_t)r->take.frames * 2;
    wav_header(header, 1, r->take.rate, (uint32_t)bytes);
    err = file_save_write(&fs, header, sizeof header);
    if (err == 0 && bytes > 0)
        err = file_save_write(&fs, r->take.samples, (size_t)bytes);
    if (err == 0)
        err = file_save_commit(&fs);
    else
        file_save_abort(&fs);
    if (err == 0) {
        strlcpy(r->take.path, path, sizeof r->take.path);
        strlcpy(r->take.name, name, sizeof r->take.name);
    }
    return err;
}

int rec_stop(struct recorder *r)
{
    if (r->state == REC_IDLE) {
        if (r->playing)
            stop_playing(r);
        r->position = 0;
        return 0;
    }
    bool had = r->state != REC_ASKING;
    close_capture(r);
    r->state = REC_IDLE;
    if (!had || r->take.frames == 0) {
        sound_free(&r->take);
        return 0;
    }
    /* The take becomes the chosen sound; saved into the folder if there
     * is one (else it waits for Save as). */
    char name[RECORDER_NAME_MAX];
    next_name(r, name, sizeof name);
    int err = r->folder[0] != '\0' ? save_take(r, name) : 0;
    sound_free(&r->sound);
    r->sound = r->take;
    memset(&r->take, 0, sizeof r->take);
    if (r->sound.name[0] == '\0')
        strlcpy(r->sound.name, name, sizeof r->sound.name);
    r->position = 0;
    rec_refresh_list(r);
    r->chosen = -1;
    for (int i = 0; i < r->count; i++)
        if (strcmp(r->items[i].name, r->sound.name) == 0 && r->sound.path[0] != '\0')
            r->chosen = i;
    if (err < 0)
        rec_notice(r, true, "The recording couldn't be saved in %s: %s. It is still here: use "
                   "Save as.", r->folder, error_name(err));
    else if (r->folder[0] == '\0')
        rec_notice(r, false, "Not saved yet (%s). Use Save as to keep it.",
                   r->folder_problem[0] != '\0' ? "no recordings folder" : "no folder");
    return err;
}

/* Room for `more` frames in the take (grown 10 s at a time). */
static bool take_room(struct recorder *r, size_t more)
{
    if (r->take.frames + more <= r->take.capacity)
        return true;
    size_t want = r->take.capacity + GROW_FRAMES;
    if (want > (size_t)RECORDER_MAX_SECONDS * RECORDER_RATE)
        want = (size_t)RECORDER_MAX_SECONDS * RECORDER_RATE;
    if (want < r->take.frames + more)
        return false;
    int16_t *p = realloc(r->take.samples, want * sizeof *p);
    if (p == NULL)
        return false;
    r->take.samples = p;
    r->take.capacity = want;
    return true;
}

static void pump_capture(struct recorder *r)
{
    int16_t block[RECORDER_READ_FRAMES];
    for (int rounds = 0; rounds < 20; rounds++) {
        long n = r->io.capture_read(r->io.user, r->capture, block, RECORDER_READ_FRAMES);
        if (n == 0)
            break;
        if (n < 0) {
            int err = (int)n;
            rec_stop(r);
            if (err == -ECANCELED)
                rec_notice(r, false, "The recording was stopped from the microphone indicator "
                           "or Settings; what was recorded until then is kept.");
            else
                rec_notice(r, true, "The microphone stopped: %s. What was recorded until then "
                           "is kept.", error_name(err));
            return;
        }
        if (r->state != REC_RECORDING)
            continue;                   /* paused: read and let it go */
        size_t frames = (size_t)n;
        if (!take_room(r, frames)) {
            rec_stop(r);
            rec_notice(r, false, "The recording reached %u minutes, the most the Recorder "
                       "keeps, and was stopped and saved.", RECORDER_MAX_SECONDS / 60);
            return;
        }
        memcpy(r->take.samples + r->take.frames, block, frames * sizeof block[0]);
        r->take.frames += frames;
    }
    r->peak = r->state == REC_RECORDING ? r->io.capture_peak(r->io.user, r->capture) : 0;
}

/* ------------------------------------------------------------ playing -- */

static void pump_playing(struct recorder *r)
{
    uint64_t heard = 0;
    if (r->io.play_position(r->io.user, r->play, &heard) == 0) {
        size_t at = r->play_from + (size_t)heard;
        r->position = at < r->sound.frames ? at : r->sound.frames;
    }
    size_t next = r->play_from + r->play_written;
    while (next < r->sound.frames && r->play_written - (r->position - r->play_from) < PLAY_AHEAD) {
        size_t n = r->sound.frames - next < 4800 ? r->sound.frames - next : 4800;
        long took = r->io.play_write(r->io.user, r->play,
                                     r->sound.samples + next * r->sound.channels, n,
                                     r->sound.channels);
        if (took < 0) {
            stop_playing(r);
            rec_notice(r, true, "The sound can't be played: %s.", error_name((int)took));
            return;
        }
        if (took == 0)
            break;                      /* the stream is full */
        r->play_written += (size_t)took;
        next += (size_t)took;
    }
    if (r->position >= r->sound.frames) {
        stop_playing(r);                /* the end */
        r->position = 0;
    }
}

int rec_play(struct recorder *r)
{
    if (r->playing) {
        stop_playing(r);                /* a pause: the position stays */
        return 0;
    }
    if (r->state != REC_IDLE || r->sound.frames == 0)
        return -EINVAL;
    if (r->position >= r->sound.frames)
        r->position = 0;
    int h = r->io.play_open(r->io.user, r->sound.channels, r->sound.rate);
    if (h < 0) {
        rec_notice(r, true, "The sound can't be played: %s.", error_name(h));
        return h;
    }
    r->play = h;
    r->playing = true;
    r->play_from = r->position;
    r->play_written = 0;
    pump_playing(r);
    return 0;
}

void rec_seek(struct recorder *r, size_t frame)
{
    if (frame > r->sound.frames)
        frame = r->sound.frames;
    bool was = r->playing;
    stop_playing(r);
    if (frame >= r->sound.frames) {
        r->position = 0;                /* to the end: it has finished */
        return;
    }
    r->position = frame;
    if (was)
        (void)rec_play(r);
}

void rec_tick(struct recorder *r, uint64_t now_ms)
{
    if (r->state == REC_ASKING && now_ms >= r->ask_next_ms) {
        r->ask_next_ms = now_ms + ASK_LOOK_MS;
        struct audio_mic_info info;
        if (r->io.mic_info(r->io.user, &info) == 0) {
            info.rule[sizeof info.rule - 1] = '\0';
            strlcpy(r->rule, info.rule, sizeof r->rule);
            if (info.access == AUDIO_MIC_ACCESS_ALLOWED) {
                r->state = REC_IDLE;
                (void)rec_record(r, now_ms);    /* the person said yes: go */
            } else if (info.access != AUDIO_MIC_ACCESS_ASKING) {
                r->state = REC_IDLE;
                rec_notice(r, true, "The Recorder may not use the microphone: %s. Settings > "
                           "Privacy & Security > Microphone has the apps that asked.", r->rule);
            }
        }
    }
    if (r->capture >= 0)
        pump_capture(r);
    if (r->playing)
        pump_playing(r);
}

/* ------------------------------------------------------------ the list -- */

/* Newest first; the same time: by name. */
static bool newer(const struct rec_item *x, const struct rec_item *y)
{
    if (x->modified != y->modified)
        return x->modified > y->modified;
    return strcmp(x->name, y->name) < 0;
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

/* A listed file's length from its first 44 bytes: the byte rate of a
 * plain header ("RIFF", "WAVE", "fmt " first, as this app and most
 * writers make them). Anything else shows 0 until chosen, when the strict
 * reader measures it. */
static uint64_t list_seconds(const char *folder, const char *name, uint64_t size)
{
    char path[FILE_PATH_MAX];
    if (size <= WAV_HEADER_BYTES ||
        snprintf(path, sizeof path, "%s/%s", folder, name) >= sizeof path)
        return 0;
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return 0;
    uint8_t head[WAV_HEADER_BYTES];
    long got = file_read(h, head, sizeof head);
    handle_close(h);
    if (got != (long)sizeof head || memcmp(head, "RIFF", 4) != 0 ||
        memcmp(head + 8, "WAVEfmt ", 8) != 0)
        return 0;
    uint32_t byte_rate = (uint32_t)head[28] | (uint32_t)head[29] << 8 |
                         (uint32_t)head[30] << 16 | (uint32_t)head[31] << 24;
    return byte_rate != 0 ? (size - WAV_HEADER_BYTES) / byte_rate : 0;
}

void rec_refresh_list(struct recorder *r)
{
    r->count = 0;
    if (r->folder[0] == '\0')
        return;
    int dir = file_open(r->folder, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return;
    struct file_entry e;
    while (r->count < RECORDER_LIST_MAX && dir_read(dir, &e) == 1) {
        e.name[sizeof e.name - 1] = '\0';
        size_t n = strlen(e.name);
        if (e.type != FILE_TYPE_FILE || n < 5 || n - 4 >= RECORDER_NAME_MAX ||
            strcmp(e.name + n - 4, ".wav") != 0)
            continue;
        struct rec_item *it = &r->items[r->count];
        memcpy(it->name, e.name, n - 4);
        it->name[n - 4] = '\0';
        if (!rec_name_ok(it->name))
            continue;
        it->modified = e.modified;
        it->seconds = list_seconds(r->folder, e.name, e.size);
        r->count++;
    }
    handle_close(dir);
    /* An insertion sort: at most RECORDER_LIST_MAX, read once a change. */
    for (int i = 1; i < r->count; i++) {
        struct rec_item it = r->items[i];
        int j = i;
        for (; j > 0 && newer(&it, &r->items[j - 1]); j--)
            r->items[j] = r->items[j - 1];
        r->items[j] = it;
    }
}

/* Read a whole WAV file from `handle` into r->sound (strictly). */
int rec_load_file(struct recorder *r, int handle, const char *path)
{
    struct file_info info;
    int err = file_fstat(handle, &info);
    if (err < 0)
        return err;
    if (info.size > (uint64_t)WAV_DATA_MAX + 4096)
        return -EFBIG;
    size_t size = (size_t)info.size;
    uint8_t *file = malloc(size > 0 ? size : 1);
    if (file == NULL)
        return -ENOMEM;
    size_t got = 0;
    while (got < size) {
        long n = file_read(handle, file + got, size - got);
        if (n < 0) {
            free(file);
            return (int)n;
        }
        if (n == 0)
            break;                      /* shorter than it said: what is there */
        got += (size_t)n;
    }
    struct wav_info w;
    enum wav_error e = wav_parse(file, got, &w);
    if (e != WAV_OK) {
        free(file);
        rec_notice(r, true, "%s can't be played: %s.", base_name(path), wav_error_text(e));
        return -EINVAL;
    }
    int16_t *samples = malloc(w.frames * w.channels * sizeof *samples + 1);
    if (samples == NULL) {
        free(file);
        return -ENOMEM;
    }
    wav_to_s16(&w, file, 0, w.frames, samples);
    free(file);
    stop_playing(r);
    sound_free(&r->sound);
    r->sound.samples = samples;
    r->sound.frames = w.frames;
    r->sound.capacity = w.frames;
    r->sound.channels = w.channels;
    r->sound.rate = w.rate;
    strlcpy(r->sound.path, path, sizeof r->sound.path);
    const char *base = base_name(path);
    size_t n = strlen(base);
    if (n > 4 && strcmp(base + n - 4, ".wav") == 0)
        n -= 4;
    if (n >= sizeof r->sound.name)
        n = sizeof r->sound.name - 1;
    memcpy(r->sound.name, base, n);
    r->sound.name[n] = '\0';
    r->position = 0;
    r->notice[0] = '\0';
    return 0;
}

int rec_choose(struct recorder *r, int index)
{
    if (index < 0 || index >= r->count || r->state != REC_IDLE)
        return -EINVAL;
    char path[FILE_PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s.wav", r->folder, r->items[index].name) >=
        sizeof path)
        return -ENAMETOOLONG;
    int h = file_open(path, FILE_READ);
    if (h < 0) {
        rec_notice(r, true, "%s can't be opened: %s.", r->items[index].name, error_name(h));
        return h;
    }
    int err = rec_load_file(r, h, path);
    handle_close(h);
    if (err == 0)
        r->chosen = index;
    else if (err != -EINVAL)
        rec_notice(r, true, "%s can't be opened: %s.", r->items[index].name, error_name(err));
    return err;
}

int rec_rename(struct recorder *r, int index, const char *name)
{
    if (index < 0 || index >= r->count)
        return -EINVAL;
    if (!rec_name_ok(name)) {
        rec_notice(r, true, "\"%s\" can't be a recording's name (1-63 characters, no '/').",
                   name);
        return -EINVAL;
    }
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    if (snprintf(from, sizeof from, "%s/%s.wav", r->folder, r->items[index].name) >=
            sizeof from ||
        snprintf(to, sizeof to, "%s/%s.wav", r->folder, name) >= sizeof to)
        return -ENAMETOOLONG;
    struct file_info info;
    if (strcmp(from, to) != 0 && file_stat(to, &info) == 0) {
        rec_notice(r, true, "There is a recording called \"%s\" already.", name);
        return -EEXIST;
    }
    int err = file_rename(from, to);
    if (err < 0) {
        rec_notice(r, true, "%s couldn't be renamed: %s.", r->items[index].name, error_name(err));
        return err;
    }
    if (strcmp(r->sound.path, from) == 0) {
        strlcpy(r->sound.path, to, sizeof r->sound.path);
        strlcpy(r->sound.name, name, sizeof r->sound.name);
    }
    rec_refresh_list(r);
    r->chosen = -1;
    for (int i = 0; i < r->count; i++)
        if (strcmp(r->items[i].name, name) == 0)
            r->chosen = i;
    return 0;
}

int rec_delete(struct recorder *r, int index)
{
    if (index < 0 || index >= r->count)
        return -EINVAL;
    char path[FILE_PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s.wav", r->folder, r->items[index].name) >=
        sizeof path)
        return -ENAMETOOLONG;
    int err = file_delete(path);
    if (err < 0) {
        rec_notice(r, true, "%s couldn't be deleted: %s.", r->items[index].name, error_name(err));
        return err;
    }
    if (strcmp(r->sound.path, path) == 0) {
        stop_playing(r);
        sound_free(&r->sound);
        r->position = 0;
    }
    rec_refresh_list(r);
    r->chosen = -1;
    return 0;
}

/* ------------------------------------------- the real microphone, speaker -- */

static int real_capture_open(void *user)
{
    (void)user;
    struct audio_capture_config c;
    memset(&c, 0, sizeof c);
    c.channels = 1;
    return audio_capture_open(&c);
}

static long real_capture_read(void *user, int h, int16_t *out, size_t frames)
{
    (void)user;
    long n = audio_capture_read(h, out, frames * 2, 0);
    return n < 0 ? n : n / 2;
}

static int real_capture_peak(void *user, int h)
{
    (void)user;
    struct audio_capture_status st;
    return audio_capture_status(h, &st) == 0 ? (int)st.peak : 0;
}

static void real_close(void *user, int h)
{
    (void)user;
    handle_close(h);
}

static int real_mic_info(void *user, struct audio_mic_info *out)
{
    (void)user;
    return audio_mic_info(out);
}

static int real_mic_ask(void *user)
{
    (void)user;
    return audio_mic_ask();
}

static int real_play_open(void *user, uint32_t channels, uint32_t rate)
{
    (void)user;
    return audio_stream_open_simple(channels, rate);
}

static long real_play_write(void *user, int h, const int16_t *samples, size_t frames,
                            uint32_t channels)
{
    (void)user;
    long n = audio_stream_write(h, samples, frames * channels * 2, 0);
    return n < 0 ? n : n / (long)(channels * 2);
}

static int real_play_position(void *user, int h, uint64_t *frames)
{
    (void)user;
    uint64_t now;
    return audio_stream_position(h, frames, &now, NULL);
}

const struct rec_io rec_real_io = {
    .capture_open = real_capture_open,
    .capture_read = real_capture_read,
    .capture_peak = real_capture_peak,
    .capture_close = real_close,
    .mic_info = real_mic_info,
    .mic_ask = real_mic_ask,
    .play_open = real_play_open,
    .play_write = real_play_write,
    .play_position = real_play_position,
    .play_close = real_close,
};
