/*
 * wav.c - WAV files: the format reader both the Recorder and Music use,
 * the Recorder's strict whole-file reader, the conversions, the rate
 * halving for 96 kHz files and the 16-bit writer (wav.h says what and
 * why). The format is Microsoft's RIFF "WAVE" as in its Multimedia
 * Programming Interface and Data Specifications 1.0, and
 * WAVE_FORMAT_EXTENSIBLE as in its "Multiple Channel Audio Data and WAVE
 * Files". Everything read here comes from a file: every size is checked
 * before a byte past it is touched.
 */
#ifdef WAV_HOST
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "wav.h"

#define TAG_PCM         1
#define TAG_FLOAT       3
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

/* The sub-format GUIDs are the old format tag in their first two bytes
 * and this tail: XXXXXXXX-0000-0010-8000-00aa00389b71
 * (KSDATAFORMAT_SUBTYPE_PCM is tag 1, _IEEE_FLOAT tag 3). */
static const uint8_t guid_tail[14] = {
    0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
};

/* -------------------------------------------------------- the format -- */

enum wav_error wav_parse_format(const uint8_t *c, size_t size, struct wav_info *out)
{
    if (size < 16)
        return WAV_BAD_FORMAT_SIZE;
    uint16_t tag = le16(c);
    uint16_t channels = le16(c + 2);
    uint32_t rate = le32(c + 4), byte_rate = le32(c + 8);
    uint16_t align = le16(c + 12), bits = le16(c + 14);
    uint16_t valid = bits;
    if (tag == TAG_EXTENSIBLE) {
        /* cbSize (at least 22), valid bits, the channel mask, the
         * sub-format GUID. */
        if (size < 40 || le16(c + 16) < 22)
            return WAV_BAD_FORMAT_SIZE;
        if (memcmp(c + 26, guid_tail, sizeof guid_tail) != 0)
            return WAV_NOT_PCM;
        tag = le16(c + 24);
        if (le16(c + 18) != 0)          /* 0: writers that leave it out */
            valid = le16(c + 18);
    }
    if (tag != TAG_PCM && tag != TAG_FLOAT)
        return WAV_NOT_PCM;
    if (channels == 0 || channels > WAV_FORMAT_CHANNELS_MAX)
        return WAV_FORMAT_CHANNELS;
    if (rate < WAV_FORMAT_RATE_MIN || rate > WAV_FORMAT_RATE_MAX)
        return WAV_FORMAT_RATE;
    /* The container is what each sample takes in the frame. */
    if (align == 0 || align % channels != 0)
        return WAV_INCONSISTENT;
    uint32_t container = (uint32_t)align / channels * 8;
    bool is_float = tag == TAG_FLOAT;
    if (is_float ? container != 32 && container != 64
                 : container != 8 && container != 16 && container != 24 && container != 32)
        return WAV_BITS;
    if (bits == 0 || bits > container || valid == 0 || valid > bits)
        return WAV_INCONSISTENT;
    out->channels = channels;
    out->bits = (uint16_t)container;
    out->valid_bits = valid;
    out->is_float = is_float;
    out->rate = rate;
    out->block_align = align;
    out->byte_rate = byte_rate;
    return WAV_OK;
}

/* The Recorder plays 8000-48000 Hz as it is, and halves or quarters a
 * higher rate that divides evenly into that range. 0: it can't. */
static uint32_t play_factor(uint32_t rate)
{
    if (rate >= WAV_RATE_MIN && rate <= WAV_RATE_MAX)
        return 1;
    if (rate > WAV_RATE_MAX && rate <= 2 * WAV_RATE_MAX && rate % 2 == 0)
        return 2;
    if (rate > 2 * WAV_RATE_MAX && rate <= 4 * WAV_RATE_MAX && rate % 4 == 0)
        return 4;
    return 0;
}

/* ----------------------------------------------------- the whole file -- */

enum wav_error wav_parse(const uint8_t *head, size_t head_length, uint64_t file_length,
                         struct wav_info *out)
{
    memset(out, 0, sizeof *out);
    if (head == NULL || head_length > file_length || head_length < 12)
        return WAV_TOO_SHORT;
    if (memcmp(head, "RIFF", 4) != 0 || memcmp(head + 8, "WAVE", 4) != 0)
        return WAV_NOT_RIFF;
    uint32_t riff = le32(head + 4);
    /* The RIFF holds "WAVE" and the chunks; it may not run past the file.
     * (A file longer than its RIFF - trailing bytes - is read to the
     * RIFF's end only.) */
    if (riff < 4 || riff > file_length - 8)
        return WAV_BAD_RIFF_SIZE;
    uint64_t end = (uint64_t)riff + 8, at = 12;
    bool have_format = false;
    while (at < end) {
        if (end - at < 8)
            return WAV_BAD_CHUNK;
        /* The chunk's header must be in what we were given. */
        if (at + 8 > head_length)
            return head_length < file_length ? WAV_HEAD_TOO_LONG : WAV_BAD_CHUNK;
        const uint8_t *chunk = head + at;
        uint32_t size = le32(chunk + 4);
        if (size > end - at - 8)
            return WAV_BAD_CHUNK;
        if (memcmp(chunk, "fmt ", 4) == 0) {
            if (have_format)
                return WAV_TWO_FORMATS;
            if (at + 8 + size > head_length)
                return WAV_HEAD_TOO_LONG;   /* inside the file, past the head */
            enum wav_error e = wav_parse_format(chunk + 8, size, out);
            if (e != WAV_OK)
                return e;
            if (out->channels > 2)
                return WAV_CHANNELS;
            out->factor = play_factor(out->rate);
            if (out->factor == 0)
                return WAV_RATE;
            if (out->byte_rate != out->rate * out->block_align)
                return WAV_INCONSISTENT;
            have_format = true;
        } else if (memcmp(chunk, "data", 4) == 0) {
            if (!have_format)
                return WAV_NO_FORMAT;
            out->data_offset = at + 8;
            out->frames = size / out->block_align;
            out->data_bytes = out->frames * out->block_align;
            return WAV_OK;
        }
        /* Next chunk: its size, and the pad byte after an odd one (which
         * the last chunk may leave out). */
        uint64_t step = 8 + (uint64_t)size + (size & 1);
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
        [WAV_BAD_FORMAT_SIZE] = "the file's format description is too short",
        [WAV_NOT_PCM] = "the sound is compressed (only PCM and floating-point WAV play)",
        [WAV_CHANNELS] = "only mono and stereo files play here",
        [WAV_BITS] = "only 8-, 16-, 24- and 32-bit samples, or 32- and 64-bit floating "
                     "point, play",
        [WAV_RATE] = "its sample rate can't be played here (8000-48000 Hz, or 88200, "
                     "96000, 176400 or 192000 Hz and the like, played at a half or a "
                     "quarter)",
        [WAV_INCONSISTENT] = "the file's format numbers contradict each other",
        [WAV_NO_DATA] = "the file has no sound in it",
        [WAV_HEAD_TOO_LONG] = "the sound starts more than 64 KiB into the file",
        [WAV_FORMAT_CHANNELS] = "the file says it has no channels, or more than 8",
        [WAV_FORMAT_RATE] = "the file's sample rate is outside 4000-192000 Hz",
    };
    return (unsigned)e < WAV_ERROR_COUNT ? texts[e] : "unknown";
}

/* ------------------------------------------------------- the samples -- */

#define FULL_SCALE (1 << 23)

static int32_t from_double(double v)
{
    /* Clip at 4x full scale: a float file may go beyond +-1.0. */
    if (v != v)
        return 0;                       /* NaN: silence */
    if (v <= -4.0)
        return -4 * FULL_SCALE;
    if (v >= 4.0)
        return 4 * FULL_SCALE;
    return (int32_t)(v * (double)FULL_SCALE);
}

int32_t wav_sample(const struct wav_info *w, const uint8_t *p)
{
    switch (w->bits) {
    case 8:
        return ((int32_t)p[0] - 128) * 65536;
    case 16:
        return (int32_t)(int16_t)le16(p) * 256;
    case 24:
        return (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 8;
    case 32:
        if (w->is_float) {
            uint32_t bits = le32(p);
            float f;
            memcpy(&f, &bits, 4);
            return from_double((double)f);
        }
        return (int32_t)le32(p) >> 8;
    case 64: {
        uint64_t bits = le32(p) | (uint64_t)le32(p + 4) << 32;
        double v;
        memcpy(&v, &bits, 8);
        return from_double(v);
    }
    }
    return 0;                           /* not a container wav_parse_format takes */
}

void wav_to_s16(const struct wav_info *w, const uint8_t *frames, size_t count, int16_t *out)
{
    size_t samples = count * w->channels, step = w->bits / 8;
    if (w->bits == 16 && !w->is_float) {        /* the Recorder's own: as they are */
        for (size_t i = 0; i < samples; i++)
            out[i] = (int16_t)le16(frames + 2 * i);
        return;
    }
    for (size_t i = 0; i < samples; i++) {
        int32_t v = wav_sample(w, frames + i * step) >> 8;
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}

/* ----------------------------------------------------- halving rates -- */

/*
 * The filters: Kaiser-windowed sincs (beta 7.86, for 80 dB) cut at the
 * output's Nyquist frequency, 63 taps for 2x and 127 for 4x, in Q30, the
 * centre tap adjusted so they sum to exactly 1.0 (silence stays silence
 * and a constant stays that constant). Symmetric, so only the centre and
 * one side are kept: coefficient k is for input frames n*factor +- k.
 * Made by the design in docs/AUDIO.md ("Playing 96 kHz files"); the host
 * test measures their passband and stopband.
 */
static const int32_t half2[32] = {
    536871306, 340479552, 0, -110069397, 0, 62094803, 0, -40400179, 0, 27695255, 0,
    -19293149, 0, 13396057, 0, -9153011, 0, 6090986, 0, -3908619, 0, 2391403, 0,
    -1374443, 0, 725739, 0, -338649, 0, 128302, 0, -29391,
};
static const int32_t half4[64] = {
    268438704, 241456325, 170262207, 79891795, 0, -47229580, -55095200, -32991671, 0,
    24906234, 31142402, 19629019, 0, -15875713, -20322632, -13048369, 0, 10831382,
    13988947, 9042624, 0, -7569633, -9797109, -6339093, 0, 5300976, 6848413, 4419736, 0,
    -3669168, -4718457, -3029273, 0, 2484288, 3172496, 2021405, 0, -1629935, -2062031,
    -1300744, 0, 1025878, 1282108, 798302, 0, -611734, -752417, -460523, 0, 339577, 408706,
    244302, 0, -170572, -198863, -114700, 0, 73415, 81077, 43845, 0, -23494, -22762, -10226,
};

void wav_decimate(const int16_t *in, uint64_t in_first, size_t in_count, unsigned channels,
                  unsigned factor, uint64_t out_first, size_t out_count, int16_t *out)
{
    const int32_t *h = factor == 4 ? half4 : half2;
    int64_t reach = factor == 4 ? 63 : 31;
    int64_t lo = (int64_t)in_first, hi = (int64_t)(in_first + in_count);   /* [lo, hi) */
    for (size_t n = 0; n < out_count; n++) {
        int64_t centre = (int64_t)((out_first + n) * factor);
        for (unsigned c = 0; c < channels; c++) {
            int64_t sum = 0;
            for (int64_t k = -reach; k <= reach; k++) {
                int64_t at = centre + k;
                if (at < lo || at >= hi)
                    continue;           /* silence */
                int32_t coefficient = h[k < 0 ? -k : k];
                if (coefficient != 0)
                    sum += (int64_t)coefficient * in[(size_t)(at - lo) * channels + c];
            }
            /* Round to nearest, then clip (a filter can overshoot a
             * full-scale square wave by a little). */
            int64_t v = (sum + ((int64_t)1 << 29)) >> 30;
            out[n * channels + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    }
}

/* ------------------------------------------------------- the writer -- */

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
