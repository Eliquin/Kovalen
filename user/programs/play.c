/*
 * play - play a .wav file (abi/audio.h).
 *
 *     play FILE.wav
 *
 * A WAV file is a RIFF file: "RIFF", size, "WAVE", then chunks, each a
 * four-letter name and a size. The "fmt " chunk says how the samples are
 * stored (PCM, channels, sample rate, bits per sample); the "data" chunk
 * holds them. We play uncompressed PCM, 8 or 16 bits, mono or stereo (of
 * more channels, the first two), at any rate: the kernel takes 48 kHz
 * stereo, so other rates are converted on the way, by drawing a straight
 * line between neighbouring samples ("linear interpolation"; good enough
 * for 44.1 kHz music, not for a recording studio).
 *
 * Exit code 0; 1 for a file we can't play; 2 if there is no sound device.
 */
#include "kovalen.h"

#define CHUNK_FRAMES 4096               /* source frames read at a time */

struct wav_format {
    uint16_t encoding;                  /* 1 = PCM                        */
    uint16_t channels;
    uint32_t rate;
    uint32_t byte_rate;
    uint16_t block_align;               /* bytes per frame                */
    uint16_t bits;
} __attribute__((packed));

static bool read_exact(int handle, void *buffer, size_t size)
{
    uint8_t *p = buffer;
    while (size > 0) {
        long n = file_read(handle, p, size);
        if (n <= 0)
            return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

/* Find the chunk `name`, skipping others. Returns its size, or -1. */
static int64_t find_chunk(int handle, const char *name)
{
    for (;;) {
        uint8_t header[8];
        if (!read_exact(handle, header, 8))
            return -1;
        uint32_t size = header[4] | header[5] << 8 | header[6] << 16 | (uint32_t)header[7] << 24;
        if (memcmp(header, name, 4) == 0)
            return size;
        /* Chunks are padded to an even size. */
        if (file_seek(handle, (int64_t)size + (size & 1), SEEK_CUR) < 0)
            return -1;
    }
}

/* The converter: source frames (stereo) in, 48 kHz frames out. */
static struct {
    uint32_t rate;
    int16_t  work[(CHUNK_FRAMES + 1) * 2];  /* last frame of before + new ones */
    size_t   work_count;
    uint64_t work_base;                 /* source index of work[0]       */
    uint64_t next_out;                  /* output frame to make next     */
    int16_t  out[(CHUNK_FRAMES * 48000 / 8000 + 2) * 2];
} conv;

static int convert_and_play(void)
{
    size_t made = 0;
    for (;;) {
        /* Where output frame next_out falls in the source, 16.16 fixed. */
        uint64_t at = conv.next_out * conv.rate * 65536 / AUDIO_SAMPLE_RATE;
        uint64_t index = at >> 16;
        uint32_t frac = at & 0xFFFF;
        if (index + 1 >= conv.work_base + conv.work_count)
            break;
        size_t i = (size_t)(index - conv.work_base);
        for (int ch = 0; ch < 2; ch++) {
            int32_t a = conv.work[2 * i + ch], b = conv.work[2 * (i + 1) + ch];
            conv.out[2 * made + ch] = (int16_t)(a + (((b - a) * (int32_t)frac) >> 16));
        }
        made++;
        conv.next_out++;
    }
    /* Keep the last source frame: the next line starts from it. */
    if (conv.work_count > 0) {
        conv.work[0] = conv.work[2 * (conv.work_count - 1)];
        conv.work[1] = conv.work[2 * (conv.work_count - 1) + 1];
        conv.work_base += conv.work_count - 1;
        conv.work_count = 1;
    }
    return audio_play_all(conv.out, made * AUDIO_FRAME_BYTES, false);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: play FILE.wav\n");
        return 1;
    }
    struct audio_info info;
    if (audio_info(&info) == -ENODEV) {
        printf("play: no sound device\n");
        return 2;
    }
    int handle = file_open(argv[1], FILE_READ);
    if (handle < 0) {
        printf("play: %s: %s\n", argv[1], error_name(handle));
        return 1;
    }
    uint8_t riff[12];
    struct wav_format format;
    int64_t format_size;
    if (!read_exact(handle, riff, 12) || memcmp(riff, "RIFF", 4) != 0 ||
        memcmp(riff + 8, "WAVE", 4) != 0 || (format_size = find_chunk(handle, "fmt ")) < 16 ||
        !read_exact(handle, &format, sizeof format) ||
        file_seek(handle, format_size - (int64_t)sizeof format + (format_size & 1), SEEK_CUR) < 0) {
        printf("play: %s is not a WAV file\n", argv[1]);
        handle_close(handle);
        return 1;
    }
    unsigned bytes_per_sample = format.bits / 8;
    if (format.encoding != 1 || (format.bits != 8 && format.bits != 16) ||
        format.channels == 0 || format.rate < 8000 || format.rate > 192000 ||
        format.block_align != format.channels * bytes_per_sample) {
        printf("play: only PCM WAV, 8 or 16 bits (this one: encoding %u, %u bits)\n",
               format.encoding, format.bits);
        handle_close(handle);
        return 1;
    }
    int64_t data_size = find_chunk(handle, "data");
    if (data_size < 0) {
        printf("play: %s has no sound data\n", argv[1]);
        handle_close(handle);
        return 1;
    }
    uint64_t frames = (uint64_t)data_size / format.block_align;
    printf("Playing %s: %u Hz, %u-bit, %s, %lu.%lu s on %s\n", argv[1], format.rate,
           format.bits, format.channels == 1 ? "mono" : "stereo",
           (unsigned long)(frames / format.rate),
           (unsigned long)(frames % format.rate * 10 / format.rate), info.name);

    conv.rate = format.rate;
    uint8_t *raw = malloc(CHUNK_FRAMES * format.block_align);
    if (raw == NULL) {
        handle_close(handle);
        return 1;
    }
    int err = 0;
    while (frames > 0 && err == 0) {
        size_t n = frames < CHUNK_FRAMES ? (size_t)frames : CHUNK_FRAMES;
        if (!read_exact(handle, raw, n * format.block_align))
            break;                      /* a short file: play what there is */
        frames -= n;
        for (size_t f = 0; f < n; f++) {
            const uint8_t *frame = raw + f * format.block_align;
            int16_t s[2];
            for (unsigned ch = 0; ch < 2; ch++) {
                unsigned from = ch < format.channels ? ch : 0;      /* mono: both */
                const uint8_t *p = frame + from * bytes_per_sample;
                s[ch] = format.bits == 8 ? (int16_t)((p[0] - 128) << 8)
                                         : (int16_t)(p[0] | p[1] << 8);
            }
            conv.work[2 * (conv.work_count + f)] = s[0];
            conv.work[2 * (conv.work_count + f) + 1] = s[1];
        }
        conv.work_count += n;
        err = convert_and_play();
    }
    free(raw);
    handle_close(handle);
    if (err == 0)
        err = audio_play_all(NULL, 0, true);        /* wait for the end */
    if (err < 0) {
        printf("play: %s\n", error_name(err));
        return err == -ENODEV ? 2 : 1;
    }
    return 0;
}
