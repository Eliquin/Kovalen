/*
 * wav.c - the Recorder's WAV reader and writer (wav.h says what and why;
 * the format is Microsoft's RIFF "WAVE" as in its Multimedia Programming
 * Interface and Data Specifications 1.0, and WAVE_FORMAT_EXTENSIBLE as
 * in its "Multiple Channel Audio Data and WAVE Files").
 */
#ifdef WAV_HOST
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "wav.h"

#define TAG_PCM         1
#define TAG_EXTENSIBLE  0xFFFE

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* KSDATAFORMAT_SUBTYPE_PCM: 00000001-0000-0010-8000-00aa00389b71. */
static const uint8_t pcm_guid[16] = {
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
};

static enum wav_error read_format(const uint8_t *c, uint32_t size, struct wav_info *out)
{
    if (size != 16 && size != 18 && size != 40)
        return WAV_BAD_FORMAT_SIZE;
    uint16_t tag = le16(c);
    uint16_t channels = le16(c + 2);
    uint32_t rate = le32(c + 4), byte_rate = le32(c + 8);
    uint16_t align = le16(c + 12), bits = le16(c + 14);
    if (tag == TAG_EXTENSIBLE) {
        /* cbSize 22, then valid bits, the channel mask, the sub-format. */
        if (size != 40 || le16(c + 16) != 22 || memcmp(c + 24, pcm_guid, 16) != 0)
            return WAV_NOT_PCM;
        if (le16(c + 18) != bits)
            return WAV_BITS;            /* "valid bits" short of the container */
    } else if (tag != TAG_PCM) {
        return WAV_NOT_PCM;
    }
    if (channels != 1 && channels != 2)
        return WAV_CHANNELS;
    if (bits != 8 && bits != 16 && bits != 24)
        return WAV_BITS;
    if (rate < WAV_RATE_MIN || rate > WAV_RATE_MAX)
        return WAV_RATE;
    if (align != channels * bits / 8 || byte_rate != rate * align)
        return WAV_INCONSISTENT;
    out->channels = channels;
    out->bits = bits;
    out->rate = rate;
    out->block_align = align;
    return WAV_OK;
}

enum wav_error wav_parse(const uint8_t *file, size_t length, struct wav_info *out)
{
    memset(out, 0, sizeof *out);
    if (file == NULL || length < 12)
        return WAV_TOO_SHORT;
    if (memcmp(file, "RIFF", 4) != 0 || memcmp(file + 8, "WAVE", 4) != 0)
        return WAV_NOT_RIFF;
    uint32_t riff = le32(file + 4);
    /* The RIFF holds "WAVE" and the chunks; it may not run past the file.
     * (A file longer than its RIFF - trailing bytes - is read to the
     * RIFF's end only.) */
    if (riff < 4 || riff > length - 8)
        return WAV_BAD_RIFF_SIZE;
    size_t end = (size_t)riff + 8, at = 12;
    bool have_format = false;
    while (at < end) {
        if (end - at < 8)
            return WAV_BAD_CHUNK;
        const uint8_t *chunk = file + at;
        uint32_t size = le32(chunk + 4);
        if (size > end - at - 8)
            return WAV_BAD_CHUNK;
        const uint8_t *body = chunk + 8;
        if (memcmp(chunk, "fmt ", 4) == 0) {
            if (have_format)
                return WAV_TWO_FORMATS;
            enum wav_error e = read_format(body, size, out);
            if (e != WAV_OK)
                return e;
            have_format = true;
        } else if (memcmp(chunk, "data", 4) == 0) {
            if (!have_format)
                return WAV_NO_FORMAT;
            if (size > WAV_DATA_MAX)
                return WAV_DATA_TOO_BIG;
            out->data_offset = at + 8;
            out->frames = size / out->block_align;
            out->data_bytes = out->frames * out->block_align;
            return WAV_OK;
        }
        /* Next chunk: its size, and the pad byte after an odd one (which
         * the last chunk may leave out). */
        size_t step = 8 + (size_t)size + (size & 1);
        if (step > end - at)
            step = end - at;
        at += step;
    }
    return have_format ? WAV_NO_DATA : WAV_NO_FORMAT;
}

const char *wav_error_text(enum wav_error e)
{
    static const char *const texts[WAV_ERROR_COUNT] = {
        [WAV_OK] = "a WAV file Kovalen can play",
        [WAV_TOO_SHORT] = "the file is too short to be a WAV file",
        [WAV_NOT_RIFF] = "it is not a WAV file (no RIFF/WAVE header)",
        [WAV_BAD_RIFF_SIZE] = "the file is cut short or damaged (its size field is wrong)",
        [WAV_BAD_CHUNK] = "the file is damaged (a part runs past its end)",
        [WAV_NO_FORMAT] = "the file has no format description before its sound",
        [WAV_TWO_FORMATS] = "the file has two format descriptions",
        [WAV_BAD_FORMAT_SIZE] = "the file's format description has an unknown size",
        [WAV_NOT_PCM] = "the sound is compressed or floating point (only PCM plays)",
        [WAV_CHANNELS] = "only mono and stereo files play",
        [WAV_BITS] = "only 8-, 16- and 24-bit samples play",
        [WAV_RATE] = "the sample rate is outside 8000-48000 Hz",
        [WAV_INCONSISTENT] = "the file's format numbers contradict each other",
        [WAV_NO_DATA] = "the file has no sound in it",
        [WAV_DATA_TOO_BIG] = "the sound is larger than 512 MiB",
    };
    return (unsigned)e < WAV_ERROR_COUNT ? texts[e] : "unknown";
}

void wav_to_s16(const struct wav_info *info, const uint8_t *file, size_t first, size_t count,
                int16_t *out)
{
    const uint8_t *p = file + info->data_offset + first * info->block_align;
    size_t samples = count * info->channels;
    switch (info->bits) {
    case 8:
        for (size_t i = 0; i < samples; i++)
            out[i] = (int16_t)(((int)p[i] - 128) * 256);
        break;
    case 16:
        for (size_t i = 0; i < samples; i++)
            out[i] = (int16_t)le16(p + 2 * i);
        break;
    default:                            /* 24: the top two bytes */
        for (size_t i = 0; i < samples; i++)
            out[i] = (int16_t)le16(p + 3 * i + 1);
        break;
    }
}

void wav_header(uint8_t out[WAV_HEADER_BYTES], uint16_t channels, uint32_t rate,
                uint32_t data_bytes)
{
    uint16_t align = (uint16_t)(channels * 2);
    memcpy(out, "RIFF", 4);
    put32(out + 4, 36 + data_bytes);
    memcpy(out + 8, "WAVEfmt ", 8);
    put32(out + 16, 16);
    put16(out + 20, TAG_PCM);
    put16(out + 22, channels);
    put32(out + 24, rate);
    put32(out + 28, rate * align);
    put16(out + 32, align);
    put16(out + 34, 16);
    memcpy(out + 36, "data", 4);
    put32(out + 40, data_bytes);
}
