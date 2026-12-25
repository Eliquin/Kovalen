/*
 * wav.c - the WAV decoder: uncompressed samples in a RIFF file.
 *
 * A WAV file is a RIFF file: "RIFF", a size, "WAVE", then chunks - each a
 * four-letter name, a little-endian size and the data, padded to an even
 * length. Two matter: "fmt " (how the samples are stored) and "data"
 * (the samples, channel after channel within each frame). Others ("LIST"
 * with the tags, "fact", "id3 ") are skipped here; tags.c reads them.
 *
 * WHAT WE PLAY is what the system's WAV format reader takes
 * (user/include/wav.h, wav_parse_format, shared with the Recorder):
 *   format 1 (PCM): 8-bit unsigned, 16, 24 and 32-bit signed
 *   format 3 (IEEE float): 32 and 64-bit
 *   format 0xFFFE (WAVE_FORMAT_EXTENSIBLE): the real format is its
 *   "sub-format" GUID, PCM or IEEE float as above.
 * 1 to 8 channels, 4000 to 192000 Hz. Compressed WAVs (ADPCM, GSM, MP3
 * inside a WAV...) are recognised and refused. The samples are converted
 * by the same library (wav_sample).
 *
 * LENIENCE: recorders that are killed mid-way leave sizes of 0 or
 * 0xFFFFFFFF, and some programs write sizes that are too big; we take the
 * data chunk to the end of the file in those cases. A frame cut short at
 * the end is dropped.
 */
#include "core.h"
#include "wav.h"

#define WAV_READ_FRAMES 2048

struct decoder {
    struct mreader *r;
    uint64_t data_start;            /* file offset of the first sample       */
    uint64_t frames;                /* in the data chunk                     */
    uint64_t next;                  /* the next frame to read                */
    struct wav_info format;         /* wav_parse_format's reading            */
    uint8_t *raw;                   /* WAV_READ_FRAMES frames of file bytes  */
};

static int wav_open(struct decoder **out, struct mreader *r, struct stream_info *info)
{
    uint8_t riff[12];
    if (mr_read(r, riff, 12) != 12 || memcmp(riff, "RIFF", 4) != 0 ||
        memcmp(riff + 8, "WAVE", 4) != 0)
        return DEC_ERR_FORMAT;
    uint8_t fmt[40];                    /* all of it wav_parse_format reads */
    size_t fmt_size = 0;
    bool have_fmt = false;
    uint64_t data_start = 0, data_size = 0;
    for (int chunks = 0; chunks < 1000; chunks++) {
        uint8_t h[8];
        if (mr_read(r, h, 8) != 8)
            break;
        uint32_t size = le32(h + 4);
        if (memcmp(h, "fmt ", 4) == 0) {
            if (size < 16)
                return DEC_ERR_FORMAT;
            memset(fmt, 0, sizeof fmt);
            size_t want = size < sizeof fmt ? size : sizeof fmt;
            if (mr_read(r, fmt, want) != want)
                return DEC_ERR_FORMAT;
            fmt_size = want;
            have_fmt = true;
            if (!mr_skip(r, size - want + (size & 1)))
                break;
            continue;
        }
        if (memcmp(h, "data", 4) == 0) {
            data_start = mr_tell(r);
            uint64_t left = mr_left(r);
            data_size = size == 0 || size == 0xFFFFFFFFu || size > left ? left : size;
            break;
        }
        if (!mr_skip(r, (uint64_t)size + (size & 1)))
            break;
    }
    if (!have_fmt || data_start == 0)
        return DEC_ERR_FORMAT;

    /* The format description: the system's one reader (user/lib/wav.c,
     * K666), which the Recorder uses too. What it refuses as a kind we
     * don't play is "unsupported"; a description that contradicts
     * itself is a damaged file. */
    struct wav_info format;
    memset(&format, 0, sizeof format);
    switch (wav_parse_format(fmt, fmt_size, &format)) {
    case WAV_OK:
        break;
    case WAV_NOT_PCM:
    case WAV_BITS:
    case WAV_FORMAT_CHANNELS:
    case WAV_FORMAT_RATE:
        return DEC_ERR_UNSUPPORTED;
    default:
        return DEC_ERR_FORMAT;
    }
    uint32_t block = format.block_align, channels = format.channels;
    if (channels > DEC_MAX_CHANNELS)
        return DEC_ERR_UNSUPPORTED;

    struct decoder *d = calloc(1, sizeof *d);
    if (d == NULL || (d->raw = malloc((size_t)WAV_READ_FRAMES * block)) == NULL) {
        free(d);
        return -ENOMEM;
    }
    d->r = r;
    d->data_start = data_start;
    d->frames = data_size / block;
    d->format = format;
    mr_seek(r, data_start);

    info->rate = format.rate;
    info->channels = (uint16_t)channels;
    info->bits = format.valid_bits;
    info->frames = d->frames;
    uint64_t bitrate = (uint64_t)format.rate * block * 8;
    info->bitrate = bitrate > 0xFFFFFFFFu / 2 ? 0 : (uint32_t)bitrate;
    info->vbr = false;
    snprintf(info->detail, sizeof info->detail, "PCM, %u-bit %s", format.valid_bits,
             format.is_float ? "float" : format.bits == 8 ? "unsigned" : "integer");
    *out = d;
    return 0;
}

static long wav_read(struct decoder *d, int32_t *out, size_t max_frames)
{
    size_t frames = max_frames < WAV_READ_FRAMES ? max_frames : WAV_READ_FRAMES;
    if (frames > d->frames - d->next)
        frames = (size_t)(d->frames - d->next);
    if (frames == 0)
        return 0;
    size_t block = d->format.block_align, step = d->format.bits / 8;
    size_t got = mr_read(d->r, d->raw, frames * block) / block;
    if (got == 0)
        return d->r->error < 0 ? d->r->error : 0;
    for (size_t f = 0; f < got; f++) {
        const uint8_t *p = d->raw + f * block;
        for (unsigned c = 0; c < d->format.channels; c++)
            out[f * d->format.channels + c] = wav_sample(&d->format, p + c * step);
    }
    d->next += got;
    return (long)got;
}

static int64_t wav_seek(struct decoder *d, uint64_t frame)
{
    if (frame > d->frames)
        frame = d->frames;
    d->next = frame;
    mr_seek(d->r, d->data_start + frame * d->format.block_align);
    return (int64_t)frame;
}

static void wav_close(struct decoder *d)
{
    free(d->raw);
    free(d);
}

const struct decoder_ops wav_decoder = { wav_open, wav_read, wav_seek, wav_close };
