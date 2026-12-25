/*
 * model.c - the Recorder's work without a window: recording, playing,
 * the list of recordings and their files (recorder.h says what and why).
 * Every sound goes through struct rec_io, so selftest.c runs all of it
 * with a fake microphone and speaker.
 */
#include "recorder.h"
#include <stdarg.h>

/* Self-test: the disk holds only this many more bytes of the take
 * (then -ENOSPC, the last write cut short as a full disk cuts it); -1:
 * no limit. */
long rec_test_disk_room = -1;
#define PLAY_AHEAD       (RECORDER_RATE / 4)         /* frames queued ahead (250 ms)  */
#define ASK_LOOK_MS      1000

/* The frames of the last block read for the speaker (pump_playing), kept
 * while the stream is full; forgotten when the sound is let go. */
static size_t staged_first, staged_count;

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

/* Give up the take: its temporary file goes, if it still has one (Stop
 * with nothing recorded; a take that couldn't begin). The window's
 * close stops - and so saves - a recording before rec_free. */
static void take_free(struct rec_take *t)
{
    if (t->save.handle >= 0)
        file_save_abort(&t->save);
    memset(t, 0, sizeof *t);
    t->save.handle = -1;
}

/* Let the chosen sound go: its file closed (and deleted, if it was our
 * own in /tmp). */
static void sound_free(struct rec_sound *s)
{
    staged_count = 0;
    if (s->handle >= 0)
        handle_close(s->handle);
    if (s->temporary && s->path[0] != '\0')
        (void)file_delete(s->path);
    memset(s, 0, sizeof *s);
    s->handle = -1;
}

/* ------------------------------------------------------------ recovery -- */

/* Is `name` a take's file left by a Recorder that is gone: "BASE.wav.
 * kvsave-PID-N" (file_save's temporary name), PID no longer running?
 * BASE into `base`. */
static bool orphan_take(const char *name, char *base, size_t size)
{
    const char *mark = strstr(name, ".wav.kvsave-");
    if (mark == NULL || (size_t)(mark - name) >= size || mark == name)
        return false;
    const char *p = mark + 12;
    int64_t pid = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9' && digits < 12) {
        pid = pid * 10 + (*p++ - '0');
        digits++;
    }
    if (digits == 0 || *p++ != '-' || *p < '0' || *p > '9')
        return false;
    while (*p >= '0' && *p <= '9')
        p++;
    if (*p != '\0' || pid == getpid())
        return false;
    struct process_details details;
    if (process_details(pid, &details) != -ESRCH)
        return false;                   /* still running (or can't tell) */
    memcpy(base, name, (size_t)(mark - name));
    base[mark - name] = '\0';
    return true;
}

/* Finish one left take: if its head is the Recorder's own (48 kHz 16-bit
 * mono PCM, data at 44), cut to whole frames, the sizes written, synced,
 * and named BASE.wav - or "BASE (recovered).wav", "(recovered 2)"... if
 * that is taken. Shorter than a head: nothing was recorded, deleted.
 * Anything else is left as it is (it is not ours to judge). 1 recovered,
 * 0 not, or an error. */
static int recover_one(struct recorder *r, const char *name, const char *base, char *named,
                       size_t named_size)
{
    char path[FILE_PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", r->folder, name) >= (int)sizeof path)
        return -ENAMETOOLONG;
    int h = file_open(path, FILE_READ | FILE_WRITE);
    if (h < 0)
        return h;
    struct file_info info;
    int err = file_fstat(h, &info);
    uint8_t head[WAV_HEADER_BYTES], ours[WAV_HEADER_BYTES];
    if (err == 0 && info.size < WAV_HEADER_BYTES) {
        handle_close(h);
        return file_delete(path) < 0 ? -EIO : 0;
    }
    long got = err == 0 ? file_read(h, head, sizeof head) : err;
    wav_header(ours, 1, RECORDER_RATE, 0);
    /* Ours: the whole head but the two sizes (bytes 4-7 and 40-43). */
    if (got != (long)sizeof head || memcmp(head, ours, 4) != 0 ||
        memcmp(head + 8, ours + 8, 32) != 0) {
        handle_close(h);
        return got < 0 ? (int)got : 0;
    }
    uint64_t bytes = (info.size - WAV_HEADER_BYTES) & ~(uint64_t)1;
    if (bytes > WAV_WRITE_DATA_MAX)
        bytes = WAV_WRITE_DATA_MAX & ~(uint64_t)1;
    wav_header(ours, 1, RECORDER_RATE, (uint32_t)bytes);
    err = file_truncate(h, WAV_HEADER_BYTES + bytes);
    if (err == 0 && file_seek(h, 0, SEEK_SET) != 0)
        err = -EIO;
    if (err == 0 && file_write(h, ours, sizeof ours) != (long)sizeof ours)
        err = -EIO;
    if (err == 0)
        err = file_sync(h);
    handle_close(h);
    if (err < 0)
        return err;
    for (int i = 0; i < 100; i++) {
        char want[RECORDER_NAME_MAX + 24], to[FILE_PATH_MAX];
        if (i == 0)
            snprintf(want, sizeof want, "%s", base);
        else if (i == 1)
            snprintf(want, sizeof want, "%s (recovered)", base);
        else
            snprintf(want, sizeof want, "%s (recovered %d)", base, i);
        if (!rec_name_ok(want) ||
            snprintf(to, sizeof to, "%s/%s.wav", r->folder, want) >= (int)sizeof to)
            continue;
        if (file_stat(to, &info) == 0)
            continue;
        err = file_rename(path, to);
        if (err == 0)
            strlcpy(named, want, named_size);
        return err == 0 ? 1 : err;
    }
    return -EEXIST;
}

/* At the start: takes a crash or a power cut left in the folder are
 * finished as recordings, and the notice says so. */
static void recover_takes(struct recorder *r)
{
    int dir = file_open(r->folder, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return;
    /* Names first, then the work: renaming while reading the folder
     * could show an entry twice or not at all. */
    static char names[16][FILE_NAME_MAX];
    int count = 0;
    struct file_entry e;
    char base[RECORDER_NAME_MAX];
    while (count < 16 && dir_read(dir, &e) == 1) {
        e.name[sizeof e.name - 1] = '\0';
        if (e.type == FILE_TYPE_FILE && orphan_take(e.name, base, sizeof base))
            strlcpy(names[count++], e.name, sizeof names[0]);
    }
    handle_close(dir);
    int recovered = 0, failed = 0, failure = 0;
    char last[RECORDER_NAME_MAX] = "";
    for (int i = 0; i < count; i++) {
        if (!orphan_take(names[i], base, sizeof base))
            continue;
        int got = recover_one(r, names[i], base, last, sizeof last);
        if (got > 0)
            recovered++;
        else if (got < 0) {
            failed++;
            failure = got;
        }
    }
    if (failed > 0)
        rec_notice(r, true, "A recording cut short by a crash couldn't be finished: %s. Its "
                   "file is still in %s.", error_name(failure), r->folder);
    else if (recovered == 1)
        rec_notice(r, false, "A recording cut short by a crash or power cut was recovered as "
                   "\"%s\".", last);
    else if (recovered > 1)
        rec_notice(r, false, "%d recordings cut short by a crash or power cut were recovered.",
                   recovered);
}

void rec_init(struct recorder *r, const struct rec_io *io, const char *folder)
{
    memset(r, 0, sizeof *r);
    r->io = *io;
    r->capture = -1;
    r->play = -1;
    r->chosen = -1;
    r->sound.handle = -1;
    r->take.save.handle = -1;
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
    if (r->folder[0] != '\0')
        recover_takes(r);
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
    take_free(&r->take);
    sound_free(&r->sound);
}

/* ------------------------------------------------------------- record -- */

static int start_take(struct recorder *r);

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
    take_free(&r->take);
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
    if (r->state == REC_ASKING)
        return 0;                       /* the take starts with the answer */
    err = start_take(r);
    if (err < 0) {
        close_capture(r);
        rec_notice(r, true, "The recording can't be written: %s. Nothing was recorded.",
                   error_name(err));
        return err;
    }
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

/* Write the take's header with the sizes of `frames` at the start of its
 * file, then go back to its end. */
static int write_take_header(struct rec_take *t, size_t frames)
{
    uint8_t header[WAV_HEADER_BYTES];
    wav_header(header, 1, RECORDER_RATE, (uint32_t)(frames * 2));
    int h = t->save.handle;
    if (file_seek(h, 0, SEEK_SET) != 0 ||
        file_write(h, header, sizeof header) != (long)sizeof header ||
        file_seek(h, (int64_t)(WAV_HEADER_BYTES + (uint64_t)frames * 2), SEEK_SET) < 0)
        return -EIO;
    return 0;
}

/* Begin the take's file: in the recordings folder as the next
 * "Recording N" (its temporary name until Stop), else - no folder, or it
 * can't be written - in /tmp, where it waits for Save as. The header
 * goes first, with no sound yet. */
static int start_take(struct recorder *r)
{
    struct rec_take *t = &r->take;
    take_free(t);
    char path[FILE_PATH_MAX];
    int err = -ENOENT;
    next_name(r, t->name, sizeof t->name);
    if (r->folder[0] != '\0')
        err = snprintf(path, sizeof path, "%s/%s.wav", r->folder, t->name) >= (int)sizeof path
                  ? -ENAMETOOLONG : file_save_begin(&t->save, path);
    if (err < 0) {
        t->temporary = true;
        snprintf(path, sizeof path, "/tmp/recorder-%ld-take.wav", (long)getpid());
        err = file_save_begin(&t->save, path);
    }
    if (err == 0) {
        uint8_t header[WAV_HEADER_BYTES];
        wav_header(header, 1, RECORDER_RATE, 0);
        err = file_save_write(&t->save, header, sizeof header);
    }
    if (err < 0) {
        take_free(t);
        return err;
    }
    return 0;
}

/* The take's sound so far, `frames` of it, to the end of its file. A
 * write the disk cuts short leaves t->frames at the frames written
 * whole (Stop cuts the rest off). */
static int write_take(struct rec_take *t, const int16_t *samples, size_t frames)
{
    size_t bytes = frames * sizeof *samples;
    int err = 0;
    if (rec_test_disk_room >= 0 && (long)bytes > rec_test_disk_room) {
        /* The self-test's full disk: part of it goes, as on a real one. */
        size_t part = (size_t)rec_test_disk_room;
        if (part > 0)
            (void)file_save_write(&t->save, samples, part);
        rec_test_disk_room = 0;
        return -ENOSPC;
    }
    err = file_save_write(&t->save, samples, bytes);
    if (err < 0)
        return err;
    if (rec_test_disk_room >= 0)
        rec_test_disk_room -= (long)bytes;
    t->frames += frames;
    /* Every 10 s: the sizes so far in the header, and the file synced -
     * a crash or power cut from here on leaves at least this much. */
    if (t->frames - t->synced >= RECORDER_SYNC_FRAMES) {
        err = write_take_header(t, t->frames);
        if (err == 0)
            err = file_sync(t->save.handle);
        if (err == 0)
            t->synced = t->frames;
    }
    return err;
}

/* Finish the take: cut to its whole frames, the final sizes, synced,
 * then given its name (a free one: the name chosen at Record could have
 * been taken meanwhile). Unlike file_save_commit, a failure keeps the
 * file: an hour of sound is not deleted because a rename failed. The
 * name it ended under goes to `path`; 0, or the error with `path` the
 * temporary file that still holds everything. */
static int finish_take(struct recorder *r, char *path, size_t size)
{
    struct rec_take *t = &r->take;
    int h = t->save.handle;
    int err = file_truncate(h, WAV_HEADER_BYTES + (uint64_t)t->frames * 2);
    if (err == 0)
        err = write_take_header(t, t->frames);
    if (err == 0)
        err = file_sync(h);
    int closed = handle_close(h);
    t->save.handle = -1;
    if (err == 0)
        err = closed;
    strlcpy(path, t->save.temp, size);
    if (err < 0)
        return err;
    char target[FILE_PATH_MAX];
    strlcpy(target, t->save.path, sizeof target);
    struct file_info info;
    for (int i = 0; i < 20 && !t->temporary && file_stat(target, &info) == 0; i++) {
        rec_refresh_list(r);
        next_name(r, t->name, sizeof t->name);
        snprintf(target, sizeof target, "%s/%s.wav", r->folder, t->name);
    }
    err = t->temporary ? file_replace(t->save.temp, target) : file_rename(t->save.temp, target);
    if (err < 0)
        return err;
    t->save.temp[0] = '\0';
    strlcpy(path, target, size);
    return 0;
}

/* Open the file just written and choose it for playing. */
static int choose_written(struct recorder *r, const char *path, bool temporary)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return h;
    int err = rec_load_file(r, h, path);
    if (err < 0) {
        handle_close(h);
        return err;
    }
    r->sound.temporary = temporary;
    return 0;
}

int rec_stop(struct recorder *r)
{
    if (r->state == REC_IDLE) {
        if (r->playing)
            stop_playing(r);
        r->position = 0;
        return 0;
    }
    close_capture(r);
    r->state = REC_IDLE;
    if (r->take.save.handle < 0 || r->take.frames == 0) {
        take_free(&r->take);            /* nothing recorded: no file */
        return 0;
    }
    char path[FILE_PATH_MAX], name[RECORDER_NAME_MAX];
    bool temporary = r->take.temporary;
    /* The sound chosen before goes first: an unsaved take of ours in
     * /tmp has the very path this one is about to take. */
    stop_playing(r);
    sound_free(&r->sound);
    int err = finish_take(r, path, sizeof path);
    strlcpy(name, r->take.name, sizeof name);
    r->take.save.temp[0] = '\0';       /* the file is the sound's now: kept */
    take_free(&r->take);
    if (err < 0) {
        /* Not finished, but nothing is lost: the file under its
         * temporary name holds it all, chosen for playing and Save as;
         * the next start recovers it in the folder. */
        int chosen = choose_written(r, path, false);
        rec_notice(r, true, "The recording couldn't be finished: %s. Nothing is lost: %s "
                   "holds it%s.", error_name(err), path,
                   temporary ? " (use Save as)" : ", and the next start makes it a recording");
        if (chosen == 0)
            strlcpy(r->sound.name, name, sizeof r->sound.name);
        return err;
    }
    err = choose_written(r, path, temporary);
    if (err < 0)
        rec_notice(r, true, "The recording was saved as %s but can't be opened: %s.", path,
                   error_name(err));
    else
        strlcpy(r->sound.name, name, sizeof r->sound.name);
    r->position = 0;
    rec_refresh_list(r);
    r->chosen = -1;
    for (int i = 0; i < r->count && !temporary; i++)
        if (strcmp(r->items[i].name, name) == 0)
            r->chosen = i;
    if (err == 0 && temporary)
        rec_notice(r, false, "Not saved yet (%s). Use Save as to keep it.",
                   r->folder_problem[0] != '\0' ? "no recordings folder" : "no folder");
    return err;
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
            int stopped = rec_stop(r);
            if (stopped < 0)
                return;                 /* rec_stop said what matters more */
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
        bool full = r->take.frames + frames > RECORDER_MAX_FRAMES;
        if (full)
            frames = RECORDER_MAX_FRAMES - r->take.frames;
        int err = frames > 0 ? write_take(&r->take, block, frames) : 0;
        if (err < 0 || full) {
            char kept[16];
            rec_time_text(r->take.frames, RECORDER_RATE, false, kept, sizeof kept);
            if (rec_stop(r) < 0)
                return;
            if (err == -ENOSPC)
                rec_notice(r, true, "The disk is full: the recording was stopped and the %s "
                           "recorded until then saved.", kept);
            else if (err < 0)
                rec_notice(r, true, "The recording couldn't be written (%s): it was stopped "
                           "and the %s recorded until then saved.", error_name(err), kept);
            else
                rec_notice(r, false, "The recording reached 12 hours, the most a WAV file "
                           "holds, and was stopped and saved.");
            return;
        }
    }
    r->peak = r->state == REC_RECORDING ? r->io.capture_peak(r->io.user, r->capture) : 0;
}

/* ------------------------------------------------------------ playing -- */

/* Reading the chosen file as it plays: a block of frames at a time,
 * converted to 16 bits and, for a 96 kHz-like file, halved or quartered
 * in rate (wav_decimate, with the input frames its filter reaches on
 * each side). One window, one thread: the buffers are static. */
#define SOUND_BLOCK  RECORDER_READ_FRAMES
#define RAW_FRAMES   (SOUND_BLOCK * 4 + 2 * WAV_DECIMATE_REACH + 1)
static uint8_t raw[RAW_FRAMES * 2 * 8];             /* stereo, 64-bit float */
static int16_t wide[RAW_FRAMES * 2];
static int16_t staged[SOUND_BLOCK * 2];

/* Read `bytes` at `offset` of the file whole; a file that got shorter
 * meanwhile is an error, not silence. */
static int read_at(int handle, uint64_t offset, uint8_t *out, size_t bytes)
{
    int64_t at = file_seek(handle, (int64_t)offset, SEEK_SET);
    if (at < 0)
        return (int)at;
    size_t got = 0;
    while (got < bytes) {
        long n = file_read(handle, out + got, bytes - got);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;
        got += (size_t)n;
    }
    return 0;
}

long rec_sound_read(struct rec_sound *s, size_t first, size_t count, int16_t *out)
{
    if (s->handle < 0)
        return -EBADF;
    if (first >= s->frames)
        return 0;
    if (count > s->frames - first)
        count = s->frames - first;
    if (count > SOUND_BLOCK)
        count = SOUND_BLOCK;
    if (count == 0)
        return 0;
    uint64_t factor = s->wav.factor, from = first, to = first + count;   /* file frames */
    if (factor > 1) {
        from = (uint64_t)first * factor > WAV_DECIMATE_REACH
                   ? (uint64_t)first * factor - WAV_DECIMATE_REACH : 0;
        to = (uint64_t)(first + count - 1) * factor + WAV_DECIMATE_REACH + 1;
        if (to > s->wav.frames)
            to = s->wav.frames;
    }
    size_t n = (size_t)(to - from);
    int err = read_at(s->handle, s->wav.data_offset + from * s->wav.block_align, raw,
                      n * s->wav.block_align);
    if (err < 0)
        return err;
    if (factor == 1) {
        wav_to_s16(&s->wav, raw, n, out);
    } else {
        wav_to_s16(&s->wav, raw, n, wide);
        wav_decimate(wide, from, n, s->channels, (unsigned)factor, first, count, out);
    }
    return (long)count;
}

int rec_copy_sound(const struct rec_sound *s, int handle)
{
    if (s->handle < 0)
        return -EBADF;
    int64_t at = file_seek(s->handle, 0, SEEK_SET);
    if (at < 0)
        return (int)at;
    for (;;) {
        long n = file_read(s->handle, raw, sizeof raw);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return 0;
        const uint8_t *p = raw;
        while (n > 0) {
            long w = file_write(handle, p, (size_t)n);
            if (w < 0)
                return (int)w;
            if (w == 0)
                return -EIO;
            p += w;
            n -= w;
        }
    }
}

static void pump_playing(struct recorder *r)
{
    uint64_t heard = 0;
    if (r->io.play_position(r->io.user, r->play, &heard) == 0) {
        size_t at = r->play_from + (size_t)heard;
        r->position = at < r->sound.frames ? at : r->sound.frames;
    }
    size_t next = r->play_from + r->play_written;
    while (next < r->sound.frames && r->play_written - (r->position - r->play_from) < PLAY_AHEAD) {
        if (next < staged_first || next >= staged_first + staged_count) {
            long got = rec_sound_read(&r->sound, next, SOUND_BLOCK, staged);
            if (got <= 0) {
                staged_count = 0;
                stop_playing(r);
                rec_notice(r, true, "%s can't be read: %s.", r->sound.name,
                           error_name(got < 0 ? (int)got : -EIO));
                return;
            }
            staged_first = next;
            staged_count = (size_t)got;
        }
        size_t skip = next - staged_first;
        long took = r->io.play_write(r->io.user, r->play,
                                     staged + skip * r->sound.channels, staged_count - skip,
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

/* Choose the WAV file open as `handle`: its head read strictly
 * (wav_parse), the samples left in the file until they play. */
int rec_load_file(struct recorder *r, int handle, const char *path)
{
    struct file_info info;
    int err = file_fstat(handle, &info);
    if (err < 0)
        return err;
    size_t head = info.size < WAV_HEAD_MAX ? (size_t)info.size : WAV_HEAD_MAX;
    uint8_t *bytes = malloc(head > 0 ? head : 1);
    if (bytes == NULL)
        return -ENOMEM;
    err = read_at(handle, 0, bytes, head);
    if (err < 0) {
        free(bytes);
        return err;
    }
    struct wav_info w;
    enum wav_error e = wav_parse(bytes, head, info.size, &w);
    free(bytes);
    if (e != WAV_OK) {
        rec_notice(r, true, "%s can't be played: %s.", base_name(path), wav_error_text(e));
        return -EINVAL;
    }
    stop_playing(r);
    sound_free(&r->sound);
    r->sound.handle = handle;
    r->sound.wav = w;
    r->sound.frames = (size_t)(w.frames / w.factor);
    r->sound.channels = w.channels;
    r->sound.rate = w.rate / w.factor;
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
    if (err < 0)
        handle_close(h);                /* on success the sound keeps it */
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
    if (r->take.save.handle >= 0 && !r->take.temporary && strcmp(r->take.name, name) == 0) {
        rec_notice(r, true, "\"%s\" is the name of the recording being made.", name);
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
    /* The chosen sound is read from its file as it plays: let it go
     * first (a file system may refuse to delete an open file). */
    bool was_chosen = strcmp(r->sound.path, path) == 0;
    if (was_chosen) {
        stop_playing(r);
        sound_free(&r->sound);
        r->position = 0;
    }
    int err = file_delete(path);
    if (err < 0) {
        rec_notice(r, true, "%s couldn't be deleted: %s.", r->items[index].name, error_name(err));
        if (was_chosen)
            (void)rec_choose(r, index);     /* still there: chosen again */
        return err;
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
