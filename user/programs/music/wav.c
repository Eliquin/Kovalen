/*
 * wav.c - the WAV decoder: uncompressed samples in a RIFF file.
 *
 * A WAV file is a RIFF file: "RIFF", a size, "WAVE", then chunks - each a
 * four-letter name, a little-endian size and the data, padded to an even
 * length. Two matter: "fmt " (how the samples are stored) and "data"
 * (the samples, channel after channel within each frame). Others ("LIST"
 * with the tags, "fact", "id3 ") are skipped here; tags.c reads them.
 *
 * WHAT WE PLAY
 *   format 1 (PCM): 8-bit unsigned, 16, 24 and 32-bit signed
 *   format 3 (IEEE float): 32 and 64-bit
 *   format 0xFFFE (WAVE_FORMAT_EXTENSIBLE): the real format is in its
 *   "sub-format" GUID, whose first two bytes are 1 or 3 as above.
 * 1 to 8 channels, 4000 to 192000 Hz. Compressed WAVs (ADPCM, GSM, MP3
 * inside a WAV...) are recognised and refused.
 *
 * LENIENCE: recorders that are killed mid-way leave sizes of 0 or
 * 0xFFFFFFFF, and some programs write sizes that are too big; we take the
 * data chunk to the end of the file in those cases. A frame cut short at
 * the end is dropped.
 */
#include "core.h"

#define WAV_READ_FRAMES 2048

struct decoder {
    struct mreader *r;
    uint64_t data_start;            /* file offset of the first sample       */
    uint64_t frames;                /* in the data chunk                     */
    uint64_t next;                  /* the next frame to read                */
    uint16_t channels;
    uint16_t bits;                  /* container size: 8, 16, 24, 32, 64     */
    uint16_t block;                 /* bytes per frame                       */
    bool     is_float;
    uint8_t *raw;                   /* WAV_READ_FRAMES frames of file bytes  */
};

static int32_t from_float(float v)
{
    /* Clip at 4x full scale: a float file may go beyond +-1.0. */
    if (!(v > -4.0f))               /* also catches NaN */
        return v != v ? 0 : -4 * SAMPLE_ONE;
    if (v > 4.0f)
        return 4 * SAMPLE_ONE;
    return (int32_t)(v * (float)SAMPLE_ONE);
}

static int32_t sample_at(const struct decoder *d, const uint8_t *p)
{
    switch (d->bits) {
    case 8:  return ((int32_t)p[0] - 128) * 65536;
    case 16: return (int32_t)(int16_t)le16(p) * 256;
    case 24: return ((int32_t)(p[0] << 8 | p[1] << 16 | (uint32_t)p[2] << 24)) >> 8;
    case 32:
        if (d->is_float) {
            uint32_t bits = le32(p);
            float f;
            memcpy(&f, &bits, 4);
            return from_float(f);
        }
        return (int32_t)le32(p) >> 8;
    case 64: {
        uint64_t bits = le32(p) | (uint64_t)le32(p + 4) << 32;
        double v;
        memcpy(&v, &bits, 8);
        return from_float((float)v);
    }
    }
    return 0;
}

static int wav_open(struct decoder **out, struct mreader *r, struct stream_info *info)
{
    uint8_t riff[12];
    if (mr_read(r, riff, 12) != 12 || memcmp(riff, "RIFF", 4) != 0 ||
        memcmp(riff + 8, "WAVE", 4) != 0)
        return DEC_ERR_FORMAT;
    uint8_t fmt[40];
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

    uint32_t tag = le16(fmt), channels = le16(fmt + 2), rate = le32(fmt + 4);
    uint32_t block = le16(fmt + 12), bits = le16(fmt + 14);
    if (tag == 0xFFFE)
        tag = le16(fmt + 24);           /* the sub-format GUID's first word */
    if (tag != 1 && tag != 3)
        return DEC_ERR_UNSUPPORTED;
    bool is_float = tag == 3;
    /* bits is the meaningful size; the container is block / channels. */
    if (channels == 0 || channels > DEC_MAX_CHANNELS || rate < 4000 || rate > 192000)
        return DEC_ERR_UNSUPPORTED;
    uint32_t container = channels > 0 ? block / channels * 8 : 0;
    if (block == 0 || block % channels != 0 || bits == 0 || bits > container)
        return DEC_ERR_FORMAT;
    if (is_float ? (container != 32 && container != 64)
                 : (container != 8 && container != 16 && container != 24 && container != 32))
        return DEC_ERR_UNSUPPORTED;

    struct decoder *d = calloc(1, sizeof *d);
    if (d == NULL || (d->raw = malloc((size_t)WAV_READ_FRAMES * block)) == NULL) {
        free(d);
        return -ENOMEM;
    }
    d->r = r;
    d->data_start = data_start;
    d->frames = data_size / block;
    d->channels = (uint16_t)channels;
    d->bits = (uint16_t)container;
    d->block = (uint16_t)block;
    d->is_float = is_float;
    mr_seek(r, data_start);

    info->rate = rate;
    info->channels = (uint16_t)channels;
    info->bits = (uint16_t)bits;
    info->frames = d->frames;
    info->bitrate = rate * block * 8 > 0xFFFFFFFFu / 2 ? 0 : rate * block * 8;
    info->vbr = false;
    snprintf(info->detail, sizeof info->detail, "PCM, %u-bit %s", bits,
             is_float ? "float" : bits == 8 ? "unsigned" : "integer");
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
    size_t got = mr_read(d->r, d->raw, frames * d->block) / d->block;
    if (got == 0)
        return d->r->error < 0 ? d->r->error : 0;
    for (size_t f = 0; f < got; f++) {
        const uint8_t *p = d->raw + f * d->block;
        for (unsigned c = 0; c < d->channels; c++)
            out[f * d->channels + c] = sample_at(d, p + c * (d->bits / 8));
    }
    d->next += got;
    return (long)got;
}

static int64_t wav_seek(struct decoder *d, uint64_t frame)
{
    if (frame > d->frames)
        frame = d->frames;
    d->next = frame;
    mr_seek(d->r, d->data_start + frame * d->block);
    return (int64_t)frame;
}

static void wav_close(struct decoder *d)
{
    free(d->raw);
    free(d);
}

const struct decoder_ops wav_decoder = { wav_open, wav_read, wav_seek, wav_close };
