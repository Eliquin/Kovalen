/*
 * io.c - reading sound files: a buffered reader, and telling formats apart.
 *
 * THE READER
 * Decoders want bytes one at a time, a few at a time, or a whole MP3
 * frame at once; the kernel wants big reads (each system call has a
 * cost, and a disk reads whole sectors anyway). So the reader keeps a
 * 64 KiB window of the file and serves small requests from it. mr_peek()
 * slides the window so that a run of bytes is contiguous - an MP3 frame
 * is parsed straight from the buffer, without copying.
 *
 * The same reader can stand on memory (the self-test's embedded files,
 * a tag read whole): then the "window" is all of it and nothing is read.
 *
 * TELLING FORMATS APART
 * By their first bytes, never by the name alone: a file called .mp3 may
 * hold anything. Most formats start with a signature ("RIFF....WAVE",
 * "fLaC", "OggS", "....ftyp"); MP3 has none, only frame headers - so we
 * skip an ID3v2 tag and look for two frame headers in a row that agree.
 */
#include "core.h"

/* ------------------------------------------------------------ reader -- */

int mr_open_file(struct mreader *r, const char *path)
{
    memset(r, 0, sizeof *r);
    r->handle = -1;
    int handle = file_open(path, FILE_READ);
    if (handle < 0)
        return handle;
    struct file_info info = { 0 };
    int err = file_fstat(handle, &info);
    if (err == 0 && info.type != FILE_TYPE_FILE)
        err = -EISDIR;
    if (err == 0 && (r->own = malloc(MR_BUFFER)) == NULL)
        err = -ENOMEM;
    if (err < 0) {
        handle_close(handle);
        return err;
    }
    r->handle = handle;
    r->size = info.size;
    r->data = r->own;
    return 0;
}

void mr_open_memory(struct mreader *r, const void *data, size_t size)
{
    memset(r, 0, sizeof *r);
    r->handle = -1;
    r->data = data;
    r->size = size;
    r->len = size;
}

void mr_close(struct mreader *r)
{
    if (r->handle >= 0)
        handle_close(r->handle);
    free(r->own);
    memset(r, 0, sizeof *r);
    r->handle = -1;
}

/* Read more of the file after what the window holds (keeping data[at..]).
 * Returns false at the end of the file. */
static bool fill(struct mreader *r)
{
    if (r->handle < 0 || r->error)
        return false;
    /* Move what is still unread to the front. */
    size_t keep = r->len - r->at;
    if (r->at > 0) {
        memmove(r->own, r->own + r->at, keep);
        r->base += r->at;
        r->at = 0;
        r->len = keep;
    }
    if (r->len >= MR_BUFFER || r->base + r->len >= r->size)
        return false;
    if (file_seek(r->handle, (int64_t)(r->base + r->len), SEEK_SET) < 0) {
        r->error = -EIO;
        return false;
    }
    long n = file_read(r->handle, r->own + r->len, MR_BUFFER - r->len);
    if (n <= 0) {
        if (n < 0)
            r->error = (int)n;
        return false;
    }
    r->len += (size_t)n;
    return true;
}

bool mr_seek(struct mreader *r, uint64_t pos)
{
    bool inside = pos <= r->size;
    if (!inside)
        pos = r->size;
    if (pos >= r->base && pos <= r->base + r->len) {
        r->at = (size_t)(pos - r->base);        /* still in the window */
    } else {
        r->base = pos;
        r->len = r->at = 0;
    }
    return inside;
}

bool mr_skip(struct mreader *r, uint64_t bytes)
{
    uint64_t now = mr_tell(r);
    if (bytes > r->size - (now < r->size ? now : r->size))
        return mr_seek(r, r->size) && false;
    return mr_seek(r, now + bytes);
}

size_t mr_read(struct mreader *r, void *out, size_t bytes)
{
    uint8_t *to = out;
    size_t done = 0;
    while (done < bytes) {
        if (r->at >= r->len) {
            /* A big read straight into the caller's memory. */
            if (r->handle >= 0 && bytes - done >= MR_BUFFER && !r->error) {
                uint64_t pos = mr_tell(r);
                if (pos >= r->size || file_seek(r->handle, (int64_t)pos, SEEK_SET) < 0)
                    break;
                long n = file_read(r->handle, to + done, bytes - done);
                if (n <= 0) {
                    if (n < 0)
                        r->error = (int)n;
                    break;
                }
                done += (size_t)n;
                r->base = pos + (uint64_t)n;
                r->len = r->at = 0;
                continue;
            }
            if (!fill(r))
                break;
        }
        size_t n = r->len - r->at < bytes - done ? r->len - r->at : bytes - done;
        memcpy(to + done, r->data + r->at, n);
        r->at += n;
        done += n;
    }
    return done;
}

int mr_byte(struct mreader *r)
{
    if (r->at >= r->len && !fill(r))
        return -1;
    return r->data[r->at++];
}

const uint8_t *mr_peek(struct mreader *r, size_t want, size_t *got)
{
    if (want > MR_BUFFER)
        want = MR_BUFFER;
    while (r->len - r->at < want && fill(r))
        ;
    size_t have = r->len - r->at;
    *got = have < want ? have : want;
    return r->data + r->at;
}

/* ----------------------------------------------------------- formats -- */

const char *format_name(enum audio_format f)
{
    static const char *const names[FMT_COUNT] = {
        [FMT_UNKNOWN] = "Unknown", [FMT_WAV] = "WAV", [FMT_FLAC] = "FLAC",
        [FMT_MP3] = "MP3", [FMT_AAC] = "AAC", [FMT_M4A] = "M4A (AAC/ALAC)",
        [FMT_OGG] = "Ogg Vorbis", [FMT_OPUS] = "Opus", [FMT_WMA] = "WMA",
        [FMT_AIFF] = "AIFF", [FMT_MP2] = "MPEG Layer I/II", [FMT_APE] = "Monkey's Audio",
        [FMT_WAVPACK] = "WavPack", [FMT_WAV_OTHER] = "WAV (compressed)",
    };
    return (unsigned)f < FMT_COUNT && names[f] != NULL ? names[f] : "Unknown";
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* The extension of a name, lower case, into out[8] ("" if none). */
static void extension(const char *name, char out[8])
{
    out[0] = '\0';
    const char *dot = strrchr(name, '.');
    if (dot == NULL || strchr(dot, '/') != NULL || strlen(dot + 1) >= 8)
        return;
    size_t i = 0;
    for (const char *p = dot + 1; *p; p++)
        out[i++] = lower(*p);
    out[i] = '\0';
}

static const struct { const char *ext; enum audio_format format; } known_extensions[] = {
    { "wav", FMT_WAV }, { "wave", FMT_WAV }, { "flac", FMT_FLAC }, { "mp3", FMT_MP3 },
    { "aac", FMT_AAC }, { "m4a", FMT_M4A }, { "m4b", FMT_M4A }, { "mp4", FMT_M4A },
    { "alac", FMT_M4A }, { "ogg", FMT_OGG }, { "oga", FMT_OGG }, { "opus", FMT_OPUS },
    { "wma", FMT_WMA }, { "aif", FMT_AIFF }, { "aiff", FMT_AIFF }, { "aifc", FMT_AIFF },
    { "mp2", FMT_MP2 }, { "mp1", FMT_MP2 }, { "mpa", FMT_MP2 }, { "ape", FMT_APE },
    { "wv", FMT_WAVPACK },
};

static enum audio_format format_from_name(const char *name)
{
    char ext[8];
    extension(name, ext);
    for (size_t i = 0; i < sizeof known_extensions / sizeof known_extensions[0]; i++)
        if (strcmp(ext, known_extensions[i].ext) == 0)
            return known_extensions[i].format;
    return FMT_UNKNOWN;
}

bool format_audio_name(const char *name)
{
    return format_from_name(name) != FMT_UNKNOWN;
}

uint64_t id3v2_size(struct mreader *r)
{
    size_t got;
    const uint8_t *p = mr_peek(r, 10, &got);
    if (got < 10 || memcmp(p, "ID3", 3) != 0 || p[3] == 0xFF || p[4] == 0xFF ||
        ((p[6] | p[7] | p[8] | p[9]) & 0x80))
        return 0;
    uint64_t size = (uint64_t)p[6] << 21 | (uint64_t)p[7] << 14 | (uint64_t)p[8] << 7 | p[9];
    return 10 + size + ((p[5] & 0x10) ? 10 : 0);           /* + a footer */
}

/* An MPEG audio frame header: 0 if not one; else its layer (1..3). */
static int mpeg_layer(const uint8_t *h)
{
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0)
        return 0;
    int version = (h[1] >> 3) & 3, layer = 4 - ((h[1] >> 1) & 3);
    /* (AAC in ADTS also starts with 0xFFF, with layer bits 00: "4".) */
    if (version == 1 || layer == 4 || (h[2] >> 4) == 15 || ((h[2] >> 2) & 3) == 3)
        return 0;
    return layer;
}

/* Is there an MPEG Layer III stream here: two headers in a row that agree?
 * Looks through the first `window` bytes. */
static enum audio_format detect_mpeg(struct mreader *r, size_t window)
{
    size_t got;
    const uint8_t *p = mr_peek(r, window, &got);
    for (size_t i = 0; i + 4 <= got; i++) {
        int layer = mpeg_layer(p + i);
        if (layer == 0)
            continue;
        int version = (p[i + 1] >> 3) & 3;        /* 3 = MPEG-1 */
        int bitrate_index = p[i + 2] >> 4, rate_index = (p[i + 2] >> 2) & 3;
        if (bitrate_index == 0)
            continue;                               /* free format: can't tell */
        static const uint16_t rates[3] = { 44100, 48000, 32000 };
        static const uint16_t br_l3[2][15] = {
            { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 },
            { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 },
        };
        static const uint16_t br_l2[15] = { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160,
                                            192, 224, 256, 320, 384 };
        uint32_t rate = rates[rate_index] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
        uint32_t kbps = layer == 3 ? br_l3[version == 3 ? 0 : 1][bitrate_index]
                                   : br_l2[bitrate_index];
        uint32_t size = layer == 1 ? (12 * kbps * 1000 / rate + ((p[i + 2] >> 1) & 1)) * 4
                        : (layer == 3 && version != 3 ? 72 : 144) * kbps * 1000 / rate +
                          ((p[i + 2] >> 1) & 1);
        if (size < 24)
            continue;
        if (i + size + 4 <= got) {
            const uint8_t *q = p + i + size;
            if (mpeg_layer(q) != layer || ((q[1] >> 3) & 3) != version ||
                ((q[2] >> 2) & 3) != rate_index)
                continue;
        } else if (i + size < got || got < window) {
            /* The second header would be past the end of a short file. */
            if (i + size != got)
                continue;
        }
        return layer == 3 ? FMT_MP3 : FMT_MP2;
    }
    return FMT_UNKNOWN;
}

/* A RIFF/WAVE file: plain PCM or float (playable) or another codec. */
static enum audio_format detect_wav(struct mreader *r)
{
    uint64_t start = mr_tell(r);
    mr_skip(r, 12);
    enum audio_format result = FMT_WAV_OTHER;
    for (int chunks = 0; chunks < 64; chunks++) {
        uint8_t h[8];
        if (mr_read(r, h, 8) != 8)
            break;
        uint32_t size = le32(h + 4);
        if (memcmp(h, "fmt ", 4) == 0) {
            uint8_t f[40];
            size_t n = mr_read(r, f, size < sizeof f ? size : sizeof f);
            if (n >= 16) {
                uint32_t tag = le16(f);
                if (tag == 0xFFFE && n >= 26)
                    tag = le16(f + 24);             /* WAVE_FORMAT_EXTENSIBLE */
                result = tag == 1 || tag == 3 ? FMT_WAV : FMT_WAV_OTHER;
            }
            break;
        }
        if (!mr_skip(r, (uint64_t)size + (size & 1)))
            break;
    }
    mr_seek(r, start);
    return result;
}

enum audio_format format_detect(struct mreader *r, const char *name)
{
    uint64_t start = mr_tell(r);
    size_t got;
    const uint8_t *p = mr_peek(r, 12, &got);
    enum audio_format f = FMT_UNKNOWN;
    if (got >= 12 && memcmp(p, "RIFF", 4) == 0 && memcmp(p + 8, "WAVE", 4) == 0)
        return detect_wav(r);
    if (got >= 4 && memcmp(p, "fLaC", 4) == 0)
        return FMT_FLAC;
    if (got >= 4 && memcmp(p, "OggS", 4) == 0) {
        p = mr_peek(r, 64, &got);
        for (size_t i = 0; i + 8 <= got; i++)
            if (memcmp(p + i, "OpusHead", 8) == 0)
                return FMT_OPUS;
        return FMT_OGG;
    }
    if (got >= 12 && memcmp(p + 4, "ftyp", 4) == 0)
        return FMT_M4A;
    if (got >= 4 && p[0] == 0x30 && p[1] == 0x26 && p[2] == 0xB2 && p[3] == 0x75)
        return FMT_WMA;
    if (got >= 12 && memcmp(p, "FORM", 4) == 0 &&
        (memcmp(p + 8, "AIFF", 4) == 0 || memcmp(p + 8, "AIFC", 4) == 0))
        return FMT_AIFF;
    if (got >= 4 && memcmp(p, "MAC ", 4) == 0)
        return FMT_APE;
    if (got >= 4 && memcmp(p, "wvpk", 4) == 0)
        return FMT_WAVPACK;
    /* An ID3v2 tag in front: FLAC or MPEG audio after it. */
    uint64_t tag = id3v2_size(r);
    if (tag > 0) {
        if (!mr_seek(r, start + tag)) {
            mr_seek(r, start);
            return format_from_name(name);      /* only a tag: trust the name */
        }
        p = mr_peek(r, 4, &got);
        if (got >= 4 && memcmp(p, "fLaC", 4) == 0)
            f = FMT_FLAC;
    }
    if (f == FMT_UNKNOWN)
        f = detect_mpeg(r, tag > 0 ? 16384 : 4096);
    if (f == FMT_UNKNOWN) {
        p = mr_peek(r, 2, &got);
        if (got >= 2 && p[0] == 0xFF && (p[1] & 0xF6) == 0xF0)
            f = FMT_AAC;                        /* ADTS */
    }
    if (f == FMT_UNKNOWN && format_from_name(name) == FMT_MP3)
        f = detect_mpeg(r, 256 * 1024);         /* junk before the first frame */
    mr_seek(r, start);
    return f;
}

const char *decoder_error_name(int err)
{
    switch (err) {
    case DEC_ERR_FORMAT:      return "the file is damaged or not what its name says";
    case DEC_ERR_UNSUPPORTED: return "this kind of file can't be played";
    case DEC_ERR_TOO_BIG:     return "the file's sizes are not believable";
    default:                  return error_name(-err);
    }
}

/* ------------------------------------------------------------- track -- */

static int track_start(struct track *t, const char *name)
{
    enum audio_format f = format_detect(&t->reader, name);
    t->info.format = f;
    switch (f) {
    case FMT_WAV:  t->ops = &wav_decoder; break;
    case FMT_FLAC: t->ops = &flac_decoder; break;
    case FMT_MP3:  t->ops = &mp3_decoder; break;
    default:
        return f == FMT_UNKNOWN ? DEC_ERR_FORMAT : DEC_ERR_UNSUPPORTED;
    }
    int err = t->ops->open(&t->dec, &t->reader, &t->info);
    if (err < 0) {
        t->dec = NULL;
        return err;
    }
    t->info.format = f;
    return 0;
}

int track_open(struct track *t, const char *path, struct stream_info *info_out)
{
    memset(t, 0, sizeof *t);
    int err = mr_open_file(&t->reader, path);
    if (err == 0)
        err = track_start(t, path);
    if (info_out != NULL)
        *info_out = t->info;
    if (err < 0)
        track_close(t);
    return err;
}

int track_open_memory(struct track *t, const void *data, size_t size, const char *name)
{
    memset(t, 0, sizeof *t);
    mr_open_memory(&t->reader, data, size);
    int err = track_start(t, name);
    if (err < 0)
        track_close(t);
    return err;
}

long track_read(struct track *t, int32_t *out, size_t max_frames)
{
    if (t->dec == NULL)
        return 0;
    return t->ops->read(t->dec, out, max_frames);
}

int64_t track_seek(struct track *t, uint64_t frame)
{
    if (t->dec == NULL)
        return -EINVAL;
    return t->ops->seek(t->dec, frame);
}

void track_close(struct track *t)
{
    if (t->dec != NULL)
        t->ops->close(t->dec);
    t->dec = NULL;
    mr_close(&t->reader);
}
