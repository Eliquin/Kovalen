/*
 * selftest.c - `music --selftest`: checks everything below the window.
 *
 * The core (core.h: the decoders, tags, the resampler, the engine, the
 * queue and the library) draws nothing, so it can be tested without a
 * screen. The kernel's test suite runs this (src/proc/music_test.c) and
 * only looks at the exit code: 0 means every check passed; otherwise the
 * first failing check of each test is printed with its line number and
 * the exit code is 1.
 *
 * What is covered:
 *   - formats: telling WAV, FLAC, MP3 and the ones we don't play apart by
 *     their bytes, whatever the name says;
 *   - WAV: 8/16/24/32-bit integer and 32/64-bit float, 1, 2 and 6
 *     channels, WAVE_FORMAT_EXTENSIBLE, odd chunks - bit exact;
 *   - FLAC: files from ffmpeg's encoder (LPC, fixed predictors, 16 and 24
 *     bits, silence) - bit exact against the signal, and the MD5 stored
 *     in the file; seeking to random places;
 *   - MP3 (libmp3lame: MPEG-1 CBR and VBR, MPEG-2, MPEG-2.5): the exact
 *     gapless length, and a window of ffmpeg's decode matched to better
 *     than 70 dB; seeking is sample exact;
 *   - tags: ID3v2.2/2.3/2.4 (Latin-1, UTF-16 both ways, UTF-8,
 *     unsynchronisation, extended headers, BMP/PNG pictures, WebP refused), ID3v1, Vorbis
 *     comments and FLAC pictures, RIFF INFO; text conversion;
 *   - the resampler: tones at many rates (> 85 dB), exact lengths, DC,
 *     aliasing when going down, channel folding, chunk independence;
 *   - the queue: every edit, shuffle and back, repeat;
 *   - the library: scanning a folder tree in small steps, the cache
 *     saved and loaded, a changed and a deleted file, groups, sorting,
 *     searching;
 *   - the engine against a pretend sound card: gapless (bit exact, also
 *     through the resampler), pause/resume and seek continuing exactly,
 *     taking back the next track, a broken file skipped;
 *   - damaged files by the hundred (bit flips, random bytes, cuts) for
 *     every decoder and the tag parsers: never a crash, never stuck;
 *   - speed: how many times faster than real time MP3 and FLAC decode
 *     and the resampler runs (`music --selftest fast` does fewer damaged
 *     files).
 * The layout test uses geometry only; it does not open a display or draw.
 */
#include "music.h"
#include "golden.h"
#include "wm/wm.h"

#define TEST_DIR "/tmp/music-selftest"

static unsigned checks;
static bool fast;

#define CHECK(condition)                                                        \
    do {                                                                        \
        checks++;                                                               \
        if (!(condition)) {                                                     \
            printf("music selftest: FAILED at selftest.c:%d: %s\n", __LINE__,     \
                   #condition);                                                 \
            return false;                                                       \
        }                                                                       \
    } while (0)

/* ------------------------------------------------------------- helpers -- */

static uint32_t seed = 12345;

static uint32_t next_random(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

/* The signal of tools/make_music_tests.py (keep the two the same). */
#define TEST_FRAMES       6000
#define TEST_SILENCE_FROM 5200

static void test_signal(int32_t *out, uint32_t rate, int channels, int bits)
{
    uint32_t state[8];
    for (int c = 0; c < channels; c++)
        state[c] = 0x1234u + 77u * (uint32_t)c;
    uint32_t burst = rate / 5;
    for (uint32_t n = 0; n < TEST_FRAMES; n++) {
        for (int c = 0; c < channels; c++) {
            state[c] = state[c] * 1103515245u + 12345u;
            int32_t noise = (int32_t)((state[c] >> 16) & 1023) - 512;
            int32_t saw = (int32_t)((n * (37u + 11u * (uint32_t)c)) % 4096) - 2048;
            int32_t v = saw * 4 + noise;
            if (n % burst < 300)
                v += noise * 24;
            v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
            if (n >= TEST_SILENCE_FROM)
                v = 0;
            if (bits == 24)
                v = v * 256 + (n < TEST_SILENCE_FROM ? (int32_t)((state[c] >> 8) & 255) - 128 : 0);
            out[n * (uint32_t)channels + (uint32_t)c] = v;
        }
    }
}

static const struct test_file *test_file(const char *name)
{
    for (size_t i = 0; i < music_test_file_count; i++)
        if (strcmp(music_test_files[i].name, name) == 0)
            return &music_test_files[i];
    return NULL;
}

/* The scrolling controls must remain inside the client area at every size. */
static bool test_layout(void)
{
    /* utf8_trim: a cut UTF-8 character goes, a whole one stays */
    {
        char t[16];
        strlcpy(t, "ab\xE2\x80", sizeof t);       /* a dash cut after 2 of 3 */
        utf8_trim(t);
        CHECK(strcmp(t, "ab") == 0);
        strlcpy(t, "ab\xE2\x80\x94", sizeof t);
        utf8_trim(t);
        CHECK(strcmp(t, "ab\xE2\x80\x94") == 0);
        strlcpy(t, "a\xC3", sizeof t);
        utf8_trim(t);
        CHECK(strcmp(t, "a") == 0);
        strlcpy(t, "\x80\x80", sizeof t);          /* no lead byte at all */
        utf8_trim(t);
        CHECK(strcmp(t, "\x80\x80") == 0);
        strlcpy(t, "", sizeof t);
        utf8_trim(t);
        CHECK(t[0] == '\0');
    }
    /* The song table's columns (ui.c), as before kui: the fixed ones, the
     * text ones sharing the rest, Format, Year and Album left out in turn
     * as the list narrows, and nothing wider than the list. */
    for (int32_t lw = 300; lw <= 2400; lw += 7) {
        struct columns c;
        columns_for(lw, &c);
        CHECK(c.w[COL_NUMBER] == 44 && c.w[COL_TIME] == 60);
        CHECK((c.w[COL_ALBUM] > 0) == (lw >= 470));
        CHECK((c.w[COL_YEAR] > 0) == (lw >= 600));
        CHECK((c.w[COL_FORMAT] > 0) == (lw >= 680));
        CHECK(c.w[COL_TITLE] >= c.w[COL_ARTIST] && c.w[COL_ARTIST] > 0);
        for (int i = 0; i < COL_COUNT; i++)
            CHECK(c.x[i + 1] == c.x[i] + c.w[i] && c.w[i] >= 0);
        if (lw >= 420)
            CHECK(c.x[COL_COUNT] <= lw && c.x[COL_COUNT] >= lw - 2);
        /* K583: at 150% text the fixed columns grow by half, columns
         * leave at half as much again; at 100% nothing changes. */
        struct columns same, big;
        columns_for_sized(lw, 100, &same);
        CHECK(memcmp(&same, &c, sizeof c) == 0);
        columns_for_sized(lw, 150, &big);
        CHECK(big.w[COL_NUMBER] == 66 && big.w[COL_TIME] == 90);
        CHECK((big.w[COL_YEAR] > 0) == (lw >= 900) && (big.w[COL_FORMAT] > 0) == (lw >= 1020));
        if (lw >= 630)
            CHECK(big.x[COL_COUNT] <= lw && big.x[COL_COUNT] >= lw - 2);
    }
    return true;
}

/* Decode a whole track into new memory; returns frames (or < 0). */
static long decode_all(struct track *t, int32_t **out)
{
    size_t cap = 4096, n = 0;
    int ch = t->info.channels;
    int32_t *buf = malloc(cap * (size_t)ch * sizeof *buf);
    if (buf == NULL)
        return -ENOMEM;
    for (;;) {
        if (n + 4096 > cap) {
            cap *= 2;
            int32_t *p = realloc(buf, cap * (size_t)ch * sizeof *buf);
            if (p == NULL) {
                free(buf);
                return -ENOMEM;
            }
            buf = p;
        }
        long got = track_read(t, buf + n * (size_t)ch, 4096);
        if (got < 0) {
            free(buf);
            return got;
        }
        if (got == 0)
            break;
        n += (size_t)got;
        if (n > 50u * 1000 * 1000) {
            free(buf);
            return -E2BIG;
        }
    }
    *out = buf;
    return (long)n;
}

static int16_t to16(int32_t v)
{
    int32_t s = (v + 128) >> 8;
    return (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
}

/* 10 log10(x), well enough for a pass mark (no libm). */
static double db(double x)
{
    if (!(x > 0))
        return -999;                        /* (also NaN) */
    if (x > 1e30)
        return 300;
    int e = 0;
    while (x >= 2) {
        x /= 2;
        e++;
    }
    while (x < 1) {
        x *= 2;
        e--;
    }
    /* log2(x) for x in [1, 2): a few terms of ln((1+y)/(1-y)). */
    double y = (x - 1) / (x + 1), y2 = y * y, ln = 0, term = y;
    for (int k = 1; k < 30; k += 2) {
        ln += term / k;
        term *= y2;
    }
    double log2 = e + 2 * ln / 0.69314718055994531;
    return 10 * log2 * 0.30102999566398120;
}

static int write_file(const char *path, const void *data, size_t size)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    long n = size > 0 ? file_write(h, data, size) : 0;
    handle_close(h);
    return n == (long)size ? 0 : -EIO;
}

/* A WAV file in memory: `frames` of `channels`, from gen(n, c). */
struct wav_spec {
    uint32_t rate;
    uint16_t channels, bits, tag;           /* tag: 1 PCM, 3 float, 0xFFFE */
    uint16_t container;                     /* bytes per sample (0: bits/8) */
    uint32_t frames;
};

typedef int32_t (*gen_fn)(uint32_t n, uint32_t c, uint32_t salt);

/* A 16-bit value (any noise-like signal will do), from a hash. */
static int32_t gen_noise(uint32_t n, uint32_t c, uint32_t salt)
{
    uint32_t x = n * 2654435761u ^ (c + 1) * 2246822519u ^ salt * 3266489917u;
    x ^= x >> 15;
    x *= 2246822519u;
    x ^= x >> 13;
    return (int32_t)(x & 0xFFFF) - 32768;
}

static uint8_t *make_wav(const struct wav_spec *w, gen_fn gen, uint32_t salt, const uint8_t *extra,
                         size_t extra_size, size_t *size_out)
{
    uint32_t width = w->container ? w->container : w->bits / 8u;
    uint32_t data = w->frames * w->channels * width;
    bool ext = w->tag == 0xFFFE;
    uint32_t fmt = ext ? 40 : 16;
    size_t size = 12 + 8 + fmt + extra_size + 8 + data + (data & 1);
    uint8_t *b = calloc(1, size);
    if (b == NULL)
        return NULL;
    uint8_t *p = b;
    #define PUT32(v) do { uint32_t v_ = (v); p[0] = (uint8_t)v_; p[1] = (uint8_t)(v_ >> 8); \
                          p[2] = (uint8_t)(v_ >> 16); p[3] = (uint8_t)(v_ >> 24); p += 4; } while (0)
    #define PUT16(v) do { uint32_t v_ = (v); p[0] = (uint8_t)v_; p[1] = (uint8_t)(v_ >> 8); p += 2; } while (0)
    memcpy(p, "RIFF", 4);
    p += 4;
    PUT32((uint32_t)size - 8);
    memcpy(p, "WAVEfmt ", 8);
    p += 8;
    PUT32(fmt);
    PUT16(w->tag);
    PUT16(w->channels);
    PUT32(w->rate);
    PUT32(w->rate * w->channels * width);
    PUT16(w->channels * width);
    PUT16(w->bits);
    if (ext) {
        PUT16(22);
        PUT16(w->bits);
        PUT32(0);
        bool fl = w->bits == 32 && w->container == 4 && salt == 0xF10A7;
        PUT16(fl ? 3 : 1);              /* the sub-format GUID's first part */
        memcpy(p, "\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71", 14);
        p += 14;
    }
    if (extra_size) {
        memcpy(p, extra, extra_size);
        p += extra_size;
    }
    memcpy(p, "data", 4);
    p += 4;
    PUT32(data);
    for (uint32_t n = 0; n < w->frames; n++) {
        for (uint32_t c = 0; c < w->channels; c++) {
            int32_t v = gen(n, c, salt);    /* 16-bit */
            if (w->tag == 3 || (w->tag == 0xFFFE && salt == 0xF10A7)) {
                if (width == 4) {
                    float f = (float)v / 32768.0f;
                    memcpy(p, &f, 4);
                } else {
                    double d = (double)v / 32768.0;
                    memcpy(p, &d, 8);
                }
            } else if (w->tag != 1 && w->tag != 0xFFFE) {
                memset(p, 0, width);            /* compressed: any bytes */
            } else if (w->bits == 8) {
                p[0] = (uint8_t)((v >> 8) + 128);
            } else {
                int64_t s = (int64_t)v * ((int64_t)1 << (w->bits - 16));
                for (uint32_t i = 0; i < width; i++)
                    p[i] = (uint8_t)(s >> (8 * i + (width * 8 - w->bits)));
                if (width * 8 > w->bits) {
                    /* Left-justified in a bigger container. */
                    int64_t j = s * ((int64_t)1 << (width * 8 - w->bits));
                    for (uint32_t i = 0; i < width; i++)
                        p[i] = (uint8_t)(j >> (8 * i));
                }
            }
            p += width;
        }
    }
    #undef PUT32
    #undef PUT16
    *size_out = size;
    return b;
}

/* The decoder's value for a 16-bit sample v in a file of `bits`. */
static int32_t expected_from16(int32_t v, int bits)
{
    if (bits == 8)
        return (v >> 8) * 65536;
    return v * 256;
}

/* ------------------------------------------------------------ formats -- */

static bool detect_bytes(const void *data, size_t size, const char *name, enum audio_format want)
{
    struct mreader r;
    mr_open_memory(&r, data, size);
    enum audio_format got = format_detect(&r, name);
    if (got != want)
        printf("music selftest: %s detected as %s, not %s\n", name, format_name(got), format_name(want));
    return got == want && mr_tell(&r) == 0;
}

static bool test_formats(void)
{
    for (size_t i = 0; i < music_test_file_count; i++) {
        const struct test_file *f = &music_test_files[i];
        enum audio_format want = strstr(f->name, ".flac") ? FMT_FLAC : FMT_MP3;
        CHECK(detect_bytes(f->data, (size_t)(f->end - f->data), f->name, want));
        /* The bytes decide, not the name. */
        CHECK(detect_bytes(f->data, (size_t)(f->end - f->data), "song.wav", want));
    }
    static uint8_t buf[512];
    memset(buf, 0, sizeof buf);
    memcpy(buf, "OggS", 4);
    CHECK(detect_bytes(buf, sizeof buf, "a.ogg", FMT_OGG));
    memcpy(buf + 28, "OpusHead", 8);
    CHECK(detect_bytes(buf, sizeof buf, "a.ogg", FMT_OPUS));
    memset(buf, 0, sizeof buf);
    memcpy(buf + 4, "ftypM4A ", 8);
    CHECK(detect_bytes(buf, sizeof buf, "a.m4a", FMT_M4A));
    memset(buf, 0, sizeof buf);
    memcpy(buf, "\x30\x26\xB2\x75\x8E\x66\xCF\x11", 8);
    CHECK(detect_bytes(buf, sizeof buf, "a.wma", FMT_WMA));
    memset(buf, 0, sizeof buf);
    memcpy(buf, "FORM\0\0\0\0AIFF", 12);
    CHECK(detect_bytes(buf, sizeof buf, "a.aif", FMT_AIFF));
    memset(buf, 0, sizeof buf);
    buf[0] = 0xFF;
    buf[1] = 0xF1;                          /* ADTS (AAC) */
    CHECK(detect_bytes(buf, sizeof buf, "a.aac", FMT_AAC));
    /* Two MPEG-1 Layer II frames (192 kbps, 48 kHz: 576 bytes). */
    static uint8_t mp2[1200];
    memset(mp2, 0, sizeof mp2);
    for (int i = 0; i < 2; i++) {
        mp2[i * 576] = 0xFF;
        mp2[i * 576 + 1] = 0xFD;
        mp2[i * 576 + 2] = 0xA4;
    }
    CHECK(detect_bytes(mp2, sizeof mp2, "a.mp2", FMT_MP2));
    /* A compressed WAV (ADPCM): recognised, not playable. */
    struct wav_spec w = { 8000, 1, 4, 2, 1, 100 };
    size_t size;
    uint8_t *adpcm = make_wav(&w, gen_noise, 1, NULL, 0, &size);
    CHECK(adpcm != NULL);
    CHECK(detect_bytes(adpcm, size, "a.wav", FMT_WAV_OTHER));
    struct track t;
    CHECK(track_open_memory(&t, adpcm, size, "a.wav") == DEC_ERR_UNSUPPORTED);
    free(adpcm);
    /* Junk is nothing, whatever it is called; so is nothing at all. */
    for (size_t i = 0; i < sizeof buf; i++)
        buf[i] = (uint8_t)(next_random() & 0x7F);
    CHECK(detect_bytes(buf, sizeof buf, "a.mp3", FMT_UNKNOWN));
    CHECK(detect_bytes(buf, 0, "a.flac", FMT_UNKNOWN));
    CHECK(track_open_memory(&t, buf, sizeof buf, "a.mp3") == DEC_ERR_FORMAT);
    CHECK(format_audio_name("x/Song.MP3") && format_audio_name("a.flac") && format_audio_name("b.m4a"));
    CHECK(!format_audio_name("a.txt") && !format_audio_name("mp3") && !format_audio_name("a.mp3/x"));
    CHECK(format_playable(FMT_MP3) && !format_playable(FMT_AAC));
    return true;
}

/* ---------------------------------------------------------------- WAV -- */

static bool check_wav(const struct wav_spec *w, uint32_t salt, const uint8_t *extra, size_t extra_size)
{
    size_t size;
    uint8_t *file = make_wav(w, gen_noise, salt, extra, extra_size, &size);
    CHECK(file != NULL);
    struct track t;
    int err = track_open_memory(&t, file, size, "t.wav");
    if (err < 0)
        printf("music selftest: WAV %u-bit tag %u: %d\n", w->bits, w->tag, err);
    CHECK(err == 0);
    CHECK(t.info.format == FMT_WAV && t.info.rate == w->rate && t.info.channels == w->channels);
    CHECK(t.info.frames == w->frames);
    int32_t *pcm = NULL;
    long n = decode_all(&t, &pcm);
    CHECK(n == (long)w->frames);
    bool same = true;
    for (uint32_t i = 0; i < w->frames && same; i++)
        for (uint32_t c = 0; c < w->channels; c++)
            same &= pcm[i * w->channels + c] == expected_from16(gen_noise(i, c, salt), w->bits);
    CHECK(same);
    /* Seek to a few places. */
    for (int k = 0; k < 4; k++) {
        uint32_t at = next_random() % w->frames;
        CHECK(track_seek(&t, at) == at);
        int32_t one[8];
        CHECK(track_read(&t, one, 1) == 1);
        CHECK(one[0] == pcm[at * w->channels]);
    }
    free(pcm);
    track_close(&t);
    free(file);
    return true;
}

static bool test_wav(void)
{
    static const struct wav_spec specs[] = {
        { 44100, 2, 16, 1, 0, 3000 }, { 22050, 1, 8, 1, 0, 2000 }, { 48000, 2, 24, 1, 0, 2000 },
        { 96000, 2, 32, 1, 0, 1500 }, { 32000, 1, 32, 3, 0, 1500 }, { 44100, 2, 64, 3, 8, 1000 },
        { 48000, 6, 16, 1, 0, 1200 }, { 44100, 2, 24, 0xFFFE, 0, 1000 },
        { 44100, 2, 20, 0xFFFE, 3, 1000 }, { 11025, 1, 16, 1, 0, 1 },
    };
    for (size_t i = 0; i < sizeof specs / sizeof specs[0]; i++)
        if (!check_wav(&specs[i], (uint32_t)i + 1, NULL, 0))
            return false;
    /* Float in an extensible header (the salt selects float there). */
    struct wav_spec fl = { 44100, 2, 32, 0xFFFE, 4, 800 };
    if (!check_wav(&fl, 0xF10A7, NULL, 0))
        return false;
    /* Unknown chunks before the data are skipped (odd sizes padded). */
    static const uint8_t junk[] = { 'J', 'U', 'N', 'K', 3, 0, 0, 0, 1, 2, 3, 0,
                                    'L', 'I', 'S', 'T', 4, 0, 0, 0, 'a', 'd', 't', 'l' };
    struct wav_spec s = { 44100, 2, 16, 1, 0, 700 };
    if (!check_wav(&s, 77, junk, sizeof junk))
        return false;
    /* A data size larger than the file (a recording cut off): what is
     * there plays. */
    size_t size;
    uint8_t *file = make_wav(&s, gen_noise, 5, NULL, 0, &size);
    CHECK(file != NULL);
    file[40] = file[41] = file[42] = 0xFF;
    struct track t;
    CHECK(track_open_memory(&t, file, size - 400, "cut.wav") == 0);
    int32_t *pcm = NULL;
    CHECK(decode_all(&t, &pcm) == 700 - 100);
    free(pcm);
    track_close(&t);
    /* Refused: no channels, absurd rates. */
    file[22] = 0;
    file[23] = 0;
    CHECK(track_open_memory(&t, file, size, "x.wav") < 0);
    file[22] = 2;
    file[24] = 1;
    file[25] = file[26] = file[27] = 0;     /* 1 Hz */
    CHECK(track_open_memory(&t, file, size, "x.wav") < 0);
    free(file);
    return true;
}

/* --------------------------------------------------------------- FLAC -- */

static bool test_flac(void)
{
    static const struct { const char *name; uint32_t rate; int channels, bits; } files[] = {
        { "f16s.flac", 44100, 2, 16 }, { "f24m.flac", 48000, 1, 24 },
    };
    int32_t *want = malloc(TEST_FRAMES * 2 * sizeof *want);
    CHECK(want != NULL);
    for (size_t f = 0; f < 2; f++) {
        const struct test_file *tf = test_file(files[f].name);
        CHECK(tf != NULL);
        struct track t;
        CHECK(track_open_memory(&t, tf->data, (size_t)(tf->end - tf->data), tf->name) == 0);
        CHECK(t.info.format == FMT_FLAC && t.info.rate == files[f].rate);
        CHECK(t.info.channels == files[f].channels && t.info.bits == files[f].bits);
        CHECK(t.info.frames == TEST_FRAMES);
        test_signal(want, files[f].rate, files[f].channels, files[f].bits);
        int32_t *pcm = NULL;
        CHECK(decode_all(&t, &pcm) == TEST_FRAMES);
        int shift = files[f].bits == 16 ? 8 : 0;
        bool same = true;
        for (size_t i = 0; i < TEST_FRAMES * (size_t)files[f].channels; i++)
            same &= pcm[i] == want[i] * (1 << shift);
        CHECK(same);
        /* The MD5 the encoder stored, of the samples as in the file. */
        uint8_t stored[16], ours[16];
        CHECK(flac_stream_md5(t.dec, stored));
        struct md5 m;
        md5_init(&m);
        int bytes = files[f].bits / 8;
        for (size_t i = 0; i < TEST_FRAMES * (size_t)files[f].channels; i++) {
            uint8_t s[4];
            for (int k = 0; k < bytes; k++)
                s[k] = (uint8_t)(want[i] >> (8 * k));
            md5_update(&m, s, (size_t)bytes);
        }
        md5_final(&m, ours);
        CHECK(memcmp(stored, ours, 16) == 0);
        /* Seeking: anywhere, exactly. */
        for (int k = 0; k < 12; k++) {
            uint32_t at = k == 0 ? TEST_FRAMES - 1 : next_random() % TEST_FRAMES;
            CHECK(track_seek(&t, at) == at);
            int32_t got[64 * 2];
            long n = track_read(&t, got, 64);
            CHECK(n > 0);
            for (long i = 0; i < n * files[f].channels; i++)
                CHECK(got[i] == pcm[(size_t)at * (size_t)files[f].channels + (size_t)i]);
        }
        CHECK(track_seek(&t, TEST_FRAMES + 50) >= 0);
        int32_t dummy[16];
        CHECK(track_read(&t, dummy, 4) == 0);   /* past the end: the end */
        free(pcm);
        track_close(&t);
    }
    free(want);
    return true;
}

/* ---------------------------------------------------------------- MP3 -- */

static bool test_mp3(void)
{
    static const struct { const char *name; uint32_t rate; int channels; bool vbr; } files[] = {
        { "m1cbr.mp3", 44100, 2, false }, { "m1vbr.mp3", 44100, 2, true },
        { "m2mono.mp3", 22050, 1, false }, { "m25mono.mp3", 11025, 1, false },
    };
    for (size_t f = 0; f < sizeof files / sizeof files[0]; f++) {
        const struct test_file *tf = test_file(files[f].name);
        CHECK(tf != NULL && tf->ref != NULL);
        uint32_t total = le32(tf->ref), start = le32(tf->ref + 4), window = le32(tf->ref + 8);
        uint32_t channels = le32(tf->ref + 12);
        const uint8_t *ref = tf->ref + 16;
        CHECK((size_t)(tf->ref_end - ref) == (size_t)window * channels * 2);
        struct track t;
        CHECK(track_open_memory(&t, tf->data, (size_t)(tf->end - tf->data), tf->name) == 0);
        CHECK(t.info.format == FMT_MP3 && t.info.rate == files[f].rate);
        CHECK(t.info.channels == files[f].channels && channels == t.info.channels);
        CHECK(t.info.vbr == files[f].vbr);
        CHECK(t.info.frames == total);
        int32_t *pcm = NULL;
        long n = decode_all(&t, &pcm);
        if (n != (long)total)
            printf("music selftest: %s: %ld samples, ffmpeg %u\n", tf->name, n, total);
        CHECK(n == (long)total);
        /* Ours against ffmpeg's: the error must be tiny. */
        double signal = 0, error = 0;
        for (uint32_t i = 0; i < window * channels; i++) {
            int32_t r = (int16_t)le16(ref + 2 * i);
            int32_t o = to16(pcm[start * channels + i]);
            signal += (double)r * r;
            error += (double)(o - r) * (o - r);
        }
        double snr = error > 0 ? db(signal / error) : 999;
        if (snr < 70)
            printf("music selftest: %s: %d dB against ffmpeg\n", tf->name, (int)snr);
        CHECK(signal > 0 && snr >= 70);
        /* Seeking is sample exact (the frame index). */
        uint32_t spots[3] = { 1, total / 2, total - 300 };
        for (int k = 0; k < 3; k++) {
            CHECK(track_seek(&t, spots[k]) == spots[k]);
            int32_t got[256 * 2];
            long m = track_read(&t, got, 256);
            CHECK(m > 0);
            long bad = -1;
            for (long i = 0; i < m * (long)channels && bad < 0; i++)
                if (got[i] != pcm[(size_t)spots[k] * channels + (size_t)i])
                    bad = i;
            if (bad >= 0)
                printf("music selftest: %s: seek to %u differs at %ld\n", tf->name, spots[k], bad);
            CHECK(bad < 0);
        }
        free(pcm);
        track_close(&t);
    }
    return true;
}

/* --------------------------------------------------------------- tags -- */

/* A tag under construction. */
struct tag_builder {
    uint8_t b[4096];
    size_t  n;
};

static void tb_bytes(struct tag_builder *t, const void *p, size_t n)
{
    memcpy(t->b + t->n, p, n);
    t->n += n;
}

static void tb_frame(struct tag_builder *t, int version, const char *id, const void *data, size_t n,
                     uint16_t flags)
{
    tb_bytes(t, id, version == 2 ? 3 : 4);
    uint8_t h[6];
    if (version == 2) {
        h[0] = (uint8_t)(n >> 16);
        h[1] = (uint8_t)(n >> 8);
        h[2] = (uint8_t)n;
        tb_bytes(t, h, 3);
    } else {
        if (version == 4) {
            h[0] = (uint8_t)((n >> 21) & 0x7F);
            h[1] = (uint8_t)((n >> 14) & 0x7F);
            h[2] = (uint8_t)((n >> 7) & 0x7F);
            h[3] = (uint8_t)(n & 0x7F);
        } else {
            h[0] = (uint8_t)(n >> 24);
            h[1] = (uint8_t)(n >> 16);
            h[2] = (uint8_t)(n >> 8);
            h[3] = (uint8_t)n;
        }
        h[4] = (uint8_t)(flags >> 8);
        h[5] = (uint8_t)flags;
        tb_bytes(t, h, 6);
    }
    tb_bytes(t, data, n);
}

static void tb_header(struct tag_builder *t, int version, uint8_t flags)
{
    uint8_t h[10] = { 'I', 'D', '3', (uint8_t)version, 0, flags, 0, 0, 0, 0 };
    tb_bytes(t, h, 10);
}

static void tb_finish(struct tag_builder *t, size_t padding)
{
    memset(t->b + t->n, 0, padding);
    t->n += padding;
    size_t size = t->n - 10;
    t->b[6] = (uint8_t)((size >> 21) & 0x7F);
    t->b[7] = (uint8_t)((size >> 14) & 0x7F);
    t->b[8] = (uint8_t)((size >> 7) & 0x7F);
    t->b[9] = (uint8_t)(size & 0x7F);
}

static bool parse_tag(const struct tag_builder *t, struct tags *out)
{
    struct mreader r;
    mr_open_memory(&r, t->b, t->n);
    memset(out, 0, sizeof *out);
    bool ok = tags_parse_id3v2(&r, out);
    return ok && mr_tell(&r) == t->n;
}

static bool test_tags(void)
{
    struct tags tg;
    struct tag_builder *t = calloc(1, sizeof *t);
    CHECK(t != NULL);

    /* ID3v2.3: Latin-1, UTF-16 with either byte order mark, a genre
     * number, track/total, and a BMP picture. */
    tb_header(t, 3, 0);
    tb_frame(t, 3, "TIT2", "\0Caf\xE9 au lait", 14, 0);
    static const uint8_t artist[] = { 1, 0xFF, 0xFE, 'B', 0, 'j', 0, 0xF6, 0, 'r', 0, 'k', 0, 0, 0 };
    tb_frame(t, 3, "TPE1", artist, sizeof artist, 0);
    static const uint8_t album[] = { 1, 0xFE, 0xFF, 0, 'H', 0x00, 0xE9, 0xD8, 0x3D, 0xDE, 0x00 };
    tb_frame(t, 3, "TALB", album, sizeof album, 0);
    tb_frame(t, 3, "TRCK", "\0003/12", 5, 0);
    tb_frame(t, 3, "TYER", "\0001997", 5, 0);
    tb_frame(t, 3, "TCON", "\000(17)", 5, 0);
    tb_frame(t, 3, "TXXX", "\0x\0y", 4, 0);
    static const uint8_t pic[] = { 0, 'i', 'm', 'a', 'g', 'e', '/', 'b', 'm', 'p', 0, 3, 'c', 0,
                                   'B', 'M', 1, 2, 3, 4, 5, 6, 7, 8 };
    size_t pic_at = t->n + 10;
    tb_frame(t, 3, "APIC", pic, sizeof pic, 0);
    tb_finish(t, 64);
    CHECK(parse_tag(t, &tg));
    CHECK(strcmp(tg.title, "Caf\xC3\xA9 au lait") == 0);
    CHECK(strcmp(tg.artist, "Bj\xC3\xB6rk") == 0);
    CHECK(strcmp(tg.album, "H\xC3\xA9\xF0\x9F\x98\x80") == 0);  /* a surrogate pair */
    CHECK(tg.track == 3 && tg.track_total == 12 && tg.year == 1997);
    CHECK(strcmp(tg.genre, "Rock") == 0);
    CHECK(tg.cover_offset == pic_at + 14 && tg.cover_size == 10);

    /* ID3v2.4: syncsafe sizes, UTF-8, a date, per-frame
     * unsynchronisation with a data length indicator, a WebP picture
     * (not shown: no cover) and then a PNG one (shown). */
    t->n = 0;
    tb_header(t, 4, 0);
    tb_frame(t, 4, "TIT2", "\003\xE6\x97\xA5\xE6\x9C\xAC", 7, 0);
    tb_frame(t, 4, "TDRC", "\0002004-05-06", 11, 0);
    static const uint8_t unsynced[] = { 0, 0, 0, 5, 0, 'A', 0xFF, 0x00, 'B' };
    tb_frame(t, 4, "TPE2", unsynced, sizeof unsynced, 0x0003);
    tb_frame(t, 4, "TCON", "\0Trip-Hop\0Jazz", 14, 0);
    static const uint8_t webp[] = { 0, 'i', 'm', 'a', 'g', 'e', '/', 'p', 'n', 'g', 0, 3, 0,
                                    'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P' };
    tb_frame(t, 4, "APIC", webp, sizeof webp, 0);
    static const uint8_t png[] = { 0, 'i', 'm', 'a', 'g', 'e', '/', 'p', 'n', 'g', 0, 3, 0,
                                   0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0 };
    tb_frame(t, 4, "APIC", png, sizeof png, 0);
    tb_finish(t, 0);
    CHECK(parse_tag(t, &tg));
    CHECK(strcmp(tg.title, "\xE6\x97\xA5\xE6\x9C\xAC") == 0);
    CHECK(tg.year == 2004);
    CHECK(strcmp(tg.album_artist, "A\xC3\xBF" "B") == 0);  /* FF 00 -> FF (Latin-1 y-umlaut) */
    CHECK(strcmp(tg.genre, "Trip-Hop") == 0);
    CHECK(tg.cover_size == 10);             /* the PNG's 10 bytes, not the WebP */

    /* ID3v2.2: three-letter names, a BMP "PIC". */
    t->n = 0;
    tb_header(t, 2, 0);
    tb_frame(t, 2, "TT2", "\0Old", 4, 0);
    tb_frame(t, 2, "TP1", "\0Someone", 8, 0);
    tb_frame(t, 2, "TRK", "\0009", 2, 0);
    static const uint8_t pic22[] = { 0, 'B', 'M', 'P', 3, 0, 'B', 'M', 0, 0 };
    tb_frame(t, 2, "PIC", pic22, sizeof pic22, 0);
    tb_finish(t, 10);
    CHECK(parse_tag(t, &tg));
    CHECK(strcmp(tg.title, "Old") == 0 && strcmp(tg.artist, "Someone") == 0 && tg.track == 9);
    CHECK(tg.cover_size == 4);

    /* ID3v2.3 unsynchronised as a whole, with an extended header: a
     * value with FF 00 in it comes out with FF alone. */
    t->n = 0;
    tb_header(t, 3, 0xC0);
    tb_bytes(t, "\0\0\0\6\0\0\0\0\0\0", 10);   /* extended header: 6 more bytes */
    tb_frame(t, 3, "TIT2", "\0X\xFF\x00Y", 5, 0);
    tb_finish(t, 4);
    CHECK(parse_tag(t, &tg));
    CHECK(strcmp(tg.title, "X\xC3\xBFY") == 0 || strcmp(tg.title, "X\xC3\xBF") == 0);

    /* A frame size that runs past the tag: what came before still counts. */
    t->n = 0;
    tb_header(t, 3, 0);
    tb_frame(t, 3, "TIT2", "\0Fine", 5, 0);
    tb_bytes(t, "TPE1\x7F\0\0\0\0\0\0Bad", 14);
    tb_finish(t, 0);
    CHECK(parse_tag(t, &tg));
    CHECK(strcmp(tg.title, "Fine") == 0 && tg.artist[0] == '\0');
    free(t);

    /* ID3v1 and v1.1, used only where v2 said nothing. */
    uint8_t v1[128] = { 'T', 'A', 'G' };
    memcpy(v1 + 3, "Title", 5);
    memcpy(v1 + 33, "Mot\xF6rhead", 9);
    memcpy(v1 + 93, "1980", 4);
    v1[125] = 0;
    v1[126] = 7;
    v1[127] = 9;
    memset(&tg, 0, sizeof tg);
    strlcpy(tg.title, "Kept", sizeof tg.title);
    CHECK(tags_parse_id3v1(v1, &tg));
    CHECK(strcmp(tg.title, "Kept") == 0 && strcmp(tg.artist, "Mot\xC3\xB6rhead") == 0);
    CHECK(tg.year == 1980 && tg.track == 7 && strcmp(tg.genre, "Metal") == 0);
    v1[0] = 'X';
    CHECK(!tags_parse_id3v1(v1, &tg));

    /* Vorbis comments: keys in any case, TRACKNUMBER n/total. */
    static uint8_t vc[256];
    size_t n = 0;
    #define VC32(v) do { uint32_t v_ = (v); vc[n] = (uint8_t)v_; vc[n + 1] = (uint8_t)(v_ >> 8); \
                         vc[n + 2] = (uint8_t)(v_ >> 16); vc[n + 3] = (uint8_t)(v_ >> 24); n += 4; } while (0)
    #define VCS(s) do { VC32((uint32_t)strlen(s)); memcpy(vc + n, s, strlen(s)); n += strlen(s); } while (0)
    VCS("vendor");
    VC32(6);
    VCS("title=Song");
    VCS("ARTIST=Band");
    VCS("Album=Disc");
    VCS("TRACKNUMBER=4/10");
    VCS("DATE=2001-02-03");
    VCS("ALBUMARTIST=Various");
    #undef VC32
    #undef VCS
    memset(&tg, 0, sizeof tg);
    tags_parse_vorbis(vc, n, &tg);
    CHECK(strcmp(tg.title, "Song") == 0 && strcmp(tg.artist, "Band") == 0);
    CHECK(strcmp(tg.album, "Disc") == 0 && strcmp(tg.album_artist, "Various") == 0);
    CHECK(tg.track == 4 && tg.track_total == 10 && tg.year == 2001);
    memset(&tg, 0, sizeof tg);
    tags_parse_vorbis(vc, 20, &tg);          /* cut short: no crash, nothing */
    CHECK(tg.title[0] == '\0');

    /* RIFF INFO, through the probe of a whole WAV file. */
    static const uint8_t info[] = { 'L', 'I', 'S', 'T', 30, 0, 0, 0, 'I', 'N', 'F', 'O',
                                    'I', 'N', 'A', 'M', 5, 0, 0, 0, 'W', 'a', 'v', 'e', 's', 0,
                                    'I', 'A', 'R', 'T', 3, 0, 0, 0, 'M', 'e', '!', 0 };
    struct wav_spec w = { 44100, 2, 16, 1, 0, 4410 };
    size_t size;
    uint8_t *wav = make_wav(&w, gen_noise, 3, info, sizeof info, &size);
    CHECK(wav != NULL);
    struct mreader r;
    mr_open_memory(&r, wav, size);
    struct track_meta m;
    CHECK(probe_reader(&r, "w.wav", &m) == 0);
    CHECK(strcmp(m.tags.title, "Waves") == 0 && strcmp(m.tags.artist, "Me!") == 0);
    CHECK(m.duration_ms == 100 && m.info.rate == 44100 && m.file_size == size);
    free(wav);

    /* The probe of the embedded files: ffmpeg's ID3v2.4 tag, durations. */
    const struct test_file *f = test_file("m1cbr.mp3");
    mr_open_memory(&r, f->data, (size_t)(f->end - f->data));
    CHECK(probe_reader(&r, f->name, &m) == 0);
    CHECK(m.duration_ms == le32(f->ref) * 1000u / 44100u);
    CHECK(m.info.channels == 2 && m.info.bitrate > 100000);
    f = test_file("f24m.flac");
    mr_open_memory(&r, f->data, (size_t)(f->end - f->data));
    CHECK(probe_reader(&r, f->name, &m) == 0);
    CHECK(m.duration_ms == TEST_FRAMES * 1000u / 48000u && m.info.bits == 24);

    /* Text: invalid UTF-8 is taken as Latin-1; a cut never splits a
     * character; control characters become spaces; trimmed. */
    char out[16];
    text_to_utf8(3, (const uint8_t *)"a\xE9z", 3, out, sizeof out);
    CHECK(strcmp(out, "a\xC3\xA9z") == 0);
    text_to_utf8(3, (const uint8_t *)"  \xE6\x97\xA5\xE6\x97\xA5\xE6\x97\xA5\xE6\x97\xA5\xE6\x97\xA5x", 18,
                 out, 8);
    CHECK(strcmp(out, "\xE6\x97\xA5\xE6\x97\xA5") == 0);
    text_to_utf8(0, (const uint8_t *)"a\tb ", 4, out, sizeof out);
    CHECK(strcmp(out, "a b") == 0);
    static const uint8_t lone[] = { 0xFF, 0xFE, 0x00, 0xD8, 'x', 0 };
    text_to_utf8(1, lone, sizeof lone, out, sizeof out);
    CHECK(strcmp(out, "?x") == 0);           /* a lone surrogate */
    char ini[8];
    tags_initials("Bohemian Rhapsody", ini);
    CHECK(strcmp(ini, "BR") == 0);
    tags_initials("abba", ini);
    CHECK(strcmp(ini, "A") == 0);
    tags_initials("  (the) 'best' of", ini);
    CHECK(strcmp(ini, "TB") == 0);
    tags_initials("", ini);
    CHECK(strcmp(ini, "?") == 0);
    tags_initials("\xC3\xA9t\xC3\xA9 x", ini);
    CHECK(strcmp(ini, "\xC3\xA9X") == 0);
    return true;
}

/* ---------------------------------------------------------- resampler -- */

/* Resample `in` (frames of channels) all through one resampler, in
 * chunks of random sizes; returns frames made (out: frames * 2). */
static size_t resample_all(struct resampler *rs, const int32_t *in, size_t frames, int channels,
                           int16_t *out, bool random_chunks)
{
    size_t made = 0, at = 0;
    while (at < frames) {
        size_t k = random_chunks ? 1 + next_random() % 1500 : 4096;
        if (k > frames - at)
            k = frames - at;
        made += resampler_process(rs, in + at * (size_t)channels, k, out + made * 2,
                                  resampler_out_max(rs, k));
        at += k;
    }
    made += resampler_flush(rs, out + made * 2, resampler_out_max(rs, RS_MAX_TAPS));
    return made;
}

/* A sine wave of `cycles` per sample into every channel, by rotating a
 * vector (two multiplications a sample, no sine per sample: that would
 * be slow where floating point is emulated). */
static void tone(int32_t *out, int channels, size_t frames, double cycles, double amplitude)
{
    const double pi = 3.14159265358979323846;
    double c = music_cos(2 * pi * cycles), s = music_sin(2 * pi * cycles);
    double x = 1, y = 0;
    for (size_t i = 0; i < frames; i++) {
        double v = y * amplitude;
        int32_t q = (int32_t)(v < 0 ? v - 0.5 : v + 0.5);
        for (int ch = 0; ch < channels; ch++)
            out[i * (size_t)channels + (size_t)ch] = q;
        double nx = x * c - y * s;
        y = x * s + y * c;
        x = nx;
        if ((i & 1023) == 1023) {
            /* Keep its length 1 (rounding errors add up otherwise). */
            double len = x * x + y * y;
            double k = 1.5 - 0.5 * len;         /* ~ 1 / sqrt(len) near 1 */
            x *= k;
            y *= k;
        }
    }
}

static bool test_resampler(void)
{
    static const uint32_t rates[] = { 44100, 22050, 32000, 8000, 96000, 44056, 11025 };
    size_t max_in = 96000 + 30000;
    int32_t *in = malloc(max_in * 2 * sizeof *in);
    int16_t *out = malloc(60000 * 2 * sizeof *out), *out2 = malloc(60000 * 2 * sizeof *out2);
    CHECK(in != NULL && out != NULL && out2 != NULL);
    struct resampler rs = { 0 };
    for (size_t ri = 0; ri < sizeof rates / sizeof rates[0]; ri++) {
        uint32_t rate = rates[ri];
        size_t frames = rate / 2;           /* half a second */
        double freq = rate < 30000 ? rate * 0.3 : 9000.0;
        tone(in, 2, frames, freq / rate, 0.5 * SAMPLE_ONE);
        CHECK(resampler_init(&rs, rate, 2) == 0);
        size_t made = resample_all(&rs, in, frames, 2, out, true);
        /* The length: exactly in * 48000 / rate, give or take one. */
        size_t want = (size_t)((uint64_t)frames * 48000 / rate);
        CHECK(made + 1 >= want && made <= want + 1);
        /* The tone, against the ideal one at 48 kHz (away from the ends). */
        double signal = 0, error = 0;
        int32_t *ideal = in + frames * 2;       /* (room after the input) */
        tone(ideal, 1, want, freq / 48000.0, 0.5 * 32768.0);
        bool sides = true;
        for (size_t i = 1000; i + 1000 < want; i++) {
            double e = out[2 * i] - (double)ideal[i];
            signal += (double)ideal[i] * ideal[i];
            error += e * e;
            sides &= out[2 * i] == out[2 * i + 1];
        }
        CHECK(sides);
        double snr = error > 0 ? db(signal / error) : 300;
        if (snr < 85)
            printf("music selftest: resampler %u Hz: %d dB\n", rate, (int)snr);
        CHECK(snr >= 85);
        /* Chunk sizes change nothing. */
        resampler_reset(&rs);
        size_t made2 = resample_all(&rs, in, frames, 2, out2, false);
        CHECK(made2 == made && memcmp(out, out2, made * 4) == 0);
    }
    /* Going down: what is above the new Nyquist (24 kHz) must vanish. */
    CHECK(resampler_init(&rs, 96000, 1) == 0);
    tone(in, 1, 48000, 30000.0 / 96000, 0.5 * SAMPLE_ONE);
    size_t made = resample_all(&rs, in, 48000, 1, out, true);
    double power = 0;
    for (size_t i = 1000; i + 1000 < made; i++)
        power += (double)out[2 * i] * out[2 * i];
    CHECK(power / (double)(made - 2000) < 0.5 * 0.5 * 32768.0 * 32768.0 / 2 * 1e-8);   /* < -80 dB */
    /* DC passes unchanged (each phase adds up to one). */
    CHECK(resampler_init(&rs, 44100, 1) == 0);
    for (size_t i = 0; i < 20000; i++)
        in[i] = 1000 * 256;
    made = resample_all(&rs, in, 20000, 1, out, true);
    for (size_t i = 200; i + 200 < made; i++)
        CHECK(out[2 * i] == 1000 && out[2 * i + 1] == 1000);
    /* 48 kHz: bypassed, bit exact; 16-bit values clip at the ends. */
    CHECK(resampler_init(&rs, 48000, 2) == 0 && rs.bypass);
    int32_t loud[4] = { 40000 * 256, -40000 * 256, 123 * 256, -7 * 256 };
    CHECK(resampler_process(&rs, loud, 2, out, 2) == 2);
    CHECK(out[0] == 32767 && out[1] == -32768 && out[2] == 123 && out[3] == -7);
    /* Channels: mono to both sides; 5.1 folded with the LFE left out. */
    CHECK(resampler_init(&rs, 48000, 1) == 0);
    int32_t mono[1] = { 500 * 256 };
    CHECK(resampler_process(&rs, mono, 1, out, 1) == 1 && out[0] == 500 && out[1] == 500);
    CHECK(resampler_init(&rs, 48000, 6) == 0);
    int32_t six[6] = { 1000 * 256, 0, 0, 30000 * 256, 0, 0 };   /* FL and a loud LFE */
    CHECK(resampler_process(&rs, six, 1, out, 1) == 1);
    CHECK(out[1] == 0 && out[0] > 300 && out[0] < 500);           /* FL / (1 + .707 + .707) */
    int32_t centre[6] = { 0, 0, 1000 * 256, 0, 0, 0 };
    CHECK(resampler_process(&rs, centre, 1, out, 1) == 1 && out[0] == out[1] && out[0] > 250);
    CHECK(resampler_init(&rs, 100, 2) < 0 && resampler_init(&rs, 44100, 9) < 0);
    resampler_free(&rs);
    free(in);
    free(out);
    free(out2);
    return true;
}

/* -------------------------------------------------------------- queue -- */

static bool queue_is(const struct play_queue *q, const uint32_t *ids, size_t n)
{
    if (q->count != n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (q->items[i] != ids[i])
            return false;
    return true;
}

static bool test_queue(void)
{
    struct play_queue q;
    queue_init(&q, 42);
    uint32_t id;
    CHECK(!queue_current_id(&q, &id) && queue_after(&q, -1, false) == -1);
    static const uint32_t ids[] = { 10, 20, 30, 40, 50 };
    CHECK(queue_set(&q, ids, 5, 2) == 0);
    CHECK(queue_current_id(&q, &id) && id == 30);
    CHECK(queue_play_next(&q, 99) == 0);
    static const uint32_t a[] = { 10, 20, 30, 99, 40, 50 };
    CHECK(queue_is(&q, a, 6) && q.current == 2);
    CHECK(queue_append(&q, 77) == 0);
    CHECK(q.count == 7 && q.items[6] == 77);
    CHECK(queue_remove(&q, 0) && q.current == 1);          /* before current */
    CHECK(queue_move(&q, 5, 0));                            /* 77 to the front */
    static const uint32_t b[] = { 77, 20, 30, 99, 40, 50 };
    CHECK(queue_is(&q, b, 6) && q.current == 2 && q.items[q.current] == 30);
    CHECK(queue_move(&q, 2, 4) && q.current == 4);          /* the current one moves */
    CHECK(queue_move(&q, 4, 2) && q.current == 2);
    CHECK(!queue_move(&q, 9, 0) && !queue_remove(&q, 6));
    /* Next and previous, with every repeat mode. */
    CHECK(queue_after(&q, 2, false) == 3 && queue_before(&q, 2) == 1);
    CHECK(queue_after(&q, 5, false) == -1 && queue_before(&q, 0) == -1);
    q.repeat = REPEAT_ALL;
    CHECK(queue_after(&q, 5, false) == 0 && queue_before(&q, 0) == 5);
    q.repeat = REPEAT_ONE;
    CHECK(queue_after(&q, 3, false) == 3 && queue_after(&q, 3, true) == 4);
    q.repeat = REPEAT_OFF;
    /* Shuffle: the current one stays first of what's left, nothing is
     * lost, and off again gives the old order back. */
    uint32_t before[6];
    memcpy(before, q.items, sizeof before);
    long cur = q.current;
    queue_set_shuffle(&q, true);
    CHECK(q.current == cur && q.items[q.current] == 30 && q.count == 6);
    for (int i = 0; i <= cur; i++)
        CHECK(q.items[i] == before[i]);         /* what was heard stays */
    uint32_t seen = 0;
    for (size_t i = 0; i < 6; i++)
        for (size_t j = 0; j < 6; j++)
            if (q.items[i] == before[j])
                seen |= 1u << j;
    CHECK(seen == 0x3F);
    queue_append(&q, 123);                      /* changes while shuffled */
    queue_set_shuffle(&q, false);
    static const uint32_t c[] = { 77, 20, 30, 99, 40, 50, 123 };
    CHECK(queue_is(&q, c, 7) && q.items[q.current] == 30);
    /* A shuffled queue_set starts with the chosen song. */
    q.shuffle = false;
    queue_set_shuffle(&q, true);
    static const uint32_t many[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    CHECK(queue_set(&q, many, 12, 7) == 0);
    CHECK(q.current == 0 && q.items[0] == 8);
    bool moved = false;
    for (size_t i = 1; i < 12; i++)
        moved |= q.items[i] != many[i - 1 + (i > 7 ? 1 : 0)];
    CHECK(moved);                               /* (a 1 in 11! chance) */
    queue_set_shuffle(&q, false);
    CHECK(queue_is(&q, many, 12) && q.current == 7);
    /* Forgetting a song removes every copy. */
    queue_append(&q, 3);
    queue_forget(&q, 3);
    for (size_t i = 0; i < q.count; i++)
        CHECK(q.items[i] != 3);
    CHECK(q.count == 11);
    /* Removing the current song makes the next one current. */
    long at = q.current;
    uint32_t next = q.items[at + 1];
    CHECK(queue_remove(&q, (size_t)at) && q.items[q.current] == next);
    uint32_t version = q.version;
    queue_clear(&q);
    CHECK(q.count == 0 && q.current == -1 && q.version != version);
    /* The random numbers spread evenly enough. */
    uint64_t state = 7;
    unsigned bins[8] = { 0 };
    for (int i = 0; i < 8000; i++)
        bins[rng_next(&state) % 8]++;
    for (int i = 0; i < 8; i++)
        CHECK(bins[i] > 850 && bins[i] < 1150);
    queue_free(&q);
    return true;
}

/* ------------------------------------------------------------ library -- */

static void remove_tree(const char *path, int depth)
{
    int h = file_open(path, FILE_READ | FILE_DIRECTORY);
    if (h >= 0) {
        struct file_entry e;
        char names[64][64];
        int n = 0;
        while (n < 64 && dir_read(h, &e) > 0) {
            if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
                continue;
            strlcpy(names[n++], e.name, sizeof names[0]);
        }
        handle_close(h);
        for (int i = 0; i < n; i++) {
            char child[MUSIC_PATH_MAX + 80];
            if (strlen(path) + strlen(names[i]) + 2 > MUSIC_PATH_MAX)
                continue;
            memcpy(child, path, strlen(path));
            child[strlen(path)] = '/';
            strlcpy(child + strlen(path) + 1, names[i], 64);
            struct file_info info = { 0 };
            if (file_stat(child, &info) == 0 && info.type == FILE_TYPE_DIR && depth < 8)
                remove_tree(child, depth + 1);
            else
                file_delete(child);
        }
    }
    dir_delete(path);
}

/* A WAV with a RIFF INFO title and album, into `path`. */
static int write_tagged_wav(const char *path, const char *title, const char *album, uint32_t frames,
                            uint32_t salt)
{
    uint8_t info[128];
    size_t tl = strlen(title) + 1, al = strlen(album) + 1;
    size_t tp = tl + (tl & 1), ap = al + (al & 1);
    size_t list = 4 + 8 + tp + 8 + ap;
    uint8_t *p = info;
    memcpy(p, "LIST", 4);
    p[4] = (uint8_t)list;
    p[5] = p[6] = p[7] = 0;
    memcpy(p + 8, "INFOINAM", 8);
    p[16] = (uint8_t)tl;
    p[17] = p[18] = p[19] = 0;
    memset(p + 20, 0, tp);
    memcpy(p + 20, title, tl);
    p += 20 + tp;
    memcpy(p, "IPRD", 4);
    p[4] = (uint8_t)al;
    p[5] = p[6] = p[7] = 0;
    memset(p + 8, 0, ap);
    memcpy(p + 8, album, al);
    p += 8 + ap;
    struct wav_spec w = { 44100, 2, 16, 1, 0, frames };
    size_t size;
    uint8_t *wav = make_wav(&w, gen_noise, salt, info, (size_t)(p - info), &size);
    if (wav == NULL)
        return -ENOMEM;
    int err = write_file(path, wav, size);
    free(wav);
    return err;
}

static long find_title(const struct library *lib, const char *title)
{
    for (size_t i = 0; i < lib->count; i++)
        if (lib->songs[i].title && strcmp(lib->songs[i].title, title) == 0)
            return (long)i;
    return -1;
}

static int scan_all(struct library *lib, unsigned *steps)
{
    library_scan_start(lib);
    unsigned n = 0;
    while (library_scan_step(lib, 0) && n < 100000)
        n++;
    *steps = n;
    return lib->scanning ? -ETIMEDOUT : 0;
}

static bool test_library(void)
{
    remove_tree(TEST_DIR, 0);
    CHECK(dir_create(TEST_DIR) == 0);
    CHECK(dir_create(TEST_DIR "/lib") == 0);
    CHECK(dir_create(TEST_DIR "/lib/Album A") == 0);
    CHECK(dir_create(TEST_DIR "/lib/Album A/deeper") == 0);
    CHECK(dir_create(TEST_DIR "/lib/.hidden") == 0);
    CHECK(write_tagged_wav(TEST_DIR "/lib/Album A/one.wav", "One", "Alpha", 4410, 1) == 0);
    CHECK(write_tagged_wav(TEST_DIR "/lib/Album A/two.wav", "Two", "Alpha", 8820, 2) == 0);
    CHECK(write_tagged_wav(TEST_DIR "/lib/Album A/deeper/three.WAV", "Three", "Beta", 2205, 3) == 0);
    CHECK(write_tagged_wav(TEST_DIR "/lib/.hidden/secret.wav", "Secret", "X", 100, 4) == 0);
    const struct test_file *f = test_file("m1cbr.mp3");
    CHECK(write_file(TEST_DIR "/lib/song.mp3", f->data, (size_t)(f->end - f->data)) == 0);
    CHECK(write_file(TEST_DIR "/lib/notes.txt", "hello", 5) == 0);
    CHECK(write_file(TEST_DIR "/lib/tune.m4a", "\0\0\0\x18" "ftypM4A \0\0\0\0", 16) == 0);

    struct library lib;
    library_init(&lib);
    CHECK(library_add_folder(&lib, TEST_DIR "/lib/") == 0);
    CHECK(library_add_folder(&lib, TEST_DIR "/lib") == -EEXIST);
    CHECK(library_add_folder(&lib, "relative") == -EINVAL);
    unsigned steps;
    CHECK(scan_all(&lib, &steps) == 0);
    CHECK(lib.count == 5);                      /* 3 WAV, the MP3, the M4A */
    CHECK(steps >= 8);                          /* a little at a time */
    long one = find_title(&lib, "One");
    CHECK(one >= 0 && strcmp(lib.songs[one].album, "Alpha") == 0);
    CHECK(lib.songs[one].duration_ms == 100 && lib.songs[one].format == FMT_WAV);
    CHECK(find_title(&lib, "Three") >= 0 && find_title(&lib, "Secret") < 0);
    long m4a = library_find_path(&lib, TEST_DIR "/lib/tune.m4a");
    CHECK(m4a >= 0 && lib.songs[m4a].error == DEC_ERR_UNSUPPORTED && lib.songs[m4a].format == FMT_M4A);
    CHECK(library_find_id(&lib, lib.songs[one].id) == one && library_find_id(&lib, 9999) < 0);
    CHECK(library_in_folders(&lib, TEST_DIR "/lib/x.mp3") && !library_in_folders(&lib, TEST_DIR "/libx"));

    /* Groups: two albums with songs (the M4A plays not: not counted). */
    struct group *g;
    size_t ng = library_groups(&lib, GROUP_ALBUM, &g);
    CHECK(ng == 3);                             /* Alpha, Beta, and the MP3's (none) */
    CHECK(strcmp(g[0].name, "Alpha") == 0 && g[0].songs == 2 && g[0].duration_ms == 300);
    CHECK(song_in_group(&lib.songs[one], GROUP_ALBUM, &g[0]));
    CHECK(!song_in_group(&lib.songs[find_title(&lib, "Three")], GROUP_ALBUM, &g[0]));
    library_groups_free(g, ng);
    ng = library_groups(&lib, GROUP_FOLDER, &g);
    CHECK(ng == 3);
    library_groups_free(g, ng);

    /* Sorting (stable) and searching. */
    uint32_t idx[8];
    size_t n = 0;
    for (size_t i = 0; i < lib.count; i++)
        idx[n++] = (uint32_t)i;
    library_sort(&lib, idx, n, SORT_TITLE, false);
    for (size_t i = 1; i < n; i++)
        CHECK(text_compare(song_title(&lib.songs[idx[i - 1]]), song_title(&lib.songs[idx[i]])) <= 0);
    library_sort(&lib, idx, n, SORT_TIME, true);
    for (size_t i = 1; i < n; i++)
        CHECK(lib.songs[idx[i - 1]].duration_ms >= lib.songs[idx[i]].duration_ms);
    CHECK(song_matches(&lib.songs[one], "alph") && song_matches(&lib.songs[one], "ONE"));
    CHECK(!song_matches(&lib.songs[one], "zzz") && song_matches(&lib.songs[one], ""));
    CHECK(text_compare("abc", "ABD") < 0 && text_compare("", "a") > 0 && text_compare("B", "b") == 0);

    /* The cache: saved, loaded into a new library, the same songs. */
    CHECK(library_save(&lib, TEST_DIR "/cache.txt") == 0);
    struct library lib2;
    library_init(&lib2);
    CHECK(library_load(&lib2, TEST_DIR "/cache.txt") == 0);
    if (lib2.count != lib.count)
        printf("music selftest: the cache has %zu songs, not %zu\n", lib2.count, lib.count);
    CHECK(lib2.count == lib.count && lib2.folder_count == 1);
    long one2 = find_title(&lib2, "One");
    CHECK(one2 >= 0 && strcmp(lib2.songs[one2].path, lib.songs[one].path) == 0);
    CHECK(lib2.songs[one2].modified == lib.songs[one].modified);
    CHECK(lib2.songs[one2].file_size == lib.songs[one].file_size);
    /* A rescan with nothing changed opens no file. */
    CHECK(scan_all(&lib2, &steps) == 0);
    CHECK(lib2.scan_probed == 0 && lib2.count == 5);
    /* A changed file is read again, a deleted one goes, a new one comes. */
    CHECK(write_tagged_wav(TEST_DIR "/lib/Album A/two.wav", "Two (remix)", "Alpha", 9000, 5) == 0);
    CHECK(file_delete(TEST_DIR "/lib/Album A/deeper/three.WAV") == 0);
    CHECK(write_tagged_wav(TEST_DIR "/lib/four.wav", "Four", "Gamma", 1000, 6) == 0);
    CHECK(scan_all(&lib2, &steps) == 0);
    CHECK(lib2.count == 5 && find_title(&lib2, "Three") < 0 && find_title(&lib2, "Four") >= 0);
    CHECK(find_title(&lib2, "Two (remix)") >= 0 && lib2.scan_removed == 1);
    /* A damaged cache is refused (and changes nothing). */
    CHECK(write_file(TEST_DIR "/bad.txt", "not a cache\nsong\tx\n", 19) == 0);
    struct library lib3;
    library_init(&lib3);
    CHECK(library_load(&lib3, TEST_DIR "/bad.txt") == -EINVAL && lib3.count == 0);
    CHECK(library_load(&lib3, TEST_DIR "/none.txt") < 0);
    /* An interrupted save (only .new and .old there) is finished. */
    CHECK(library_save(&lib2, TEST_DIR "/c2.txt") == 0);
    CHECK(file_rename(TEST_DIR "/c2.txt", TEST_DIR "/c2.txt.new") == 0);
    CHECK(write_file(TEST_DIR "/c2.txt.old", "old", 3) == 0);
    CHECK(library_load(&lib3, TEST_DIR "/c2.txt") == 0 && lib3.count == lib2.count);
    struct file_info info;
    CHECK(file_stat(TEST_DIR "/c2.txt.old", &info) < 0 && file_stat(TEST_DIR "/c2.txt.new", &info) < 0);
    /* A file opened directly is not saved; adding its folder adopts it. */
    long t = library_add_file(&lib3, TEST_DIR "/lib/song.mp3", true);
    CHECK(t >= 0 && !lib3.songs[t].transient);  /* already in a folder: kept */
    CHECK(library_remove_folder(&lib3, 0) && lib3.count == 0 && lib3.folder_count == 0);
    t = library_add_file(&lib3, TEST_DIR "/lib/song.mp3", true);
    CHECK(t >= 0 && lib3.songs[t].transient);
    CHECK(library_add_file(&lib3, TEST_DIR "/lib/missing.mp3", true) == -ENOENT);
    /* A library folder that can't be read keeps its songs. */
    CHECK(library_add_folder(&lib2, TEST_DIR "/gone") == 0);
    size_t had = lib2.count;
    CHECK(scan_all(&lib2, &steps) == 0 && lib2.count == had);
    library_free(&lib);
    library_free(&lib2);
    library_free(&lib3);
    char word[16];
    format_duration(187000, word, sizeof word);
    CHECK(strcmp(word, "3:07") == 0);
    format_duration(3723000, word, sizeof word);
    CHECK(strcmp(word, "1:02:03") == 0);
    return true;
}

/* ------------------------------------------------------------- engine -- */

/* A pretend sound card: a FIFO the engine fills, which "plays" when the
 * test says so, into a capture buffer. Fades like the real driver. */
#define FAKE_CAPACITY   33600           /* 0.7 s, like the HDA driver */
#define FAKE_MARGIN     256

struct fake_card {
    int16_t  fifo[FAKE_CAPACITY * 2];
    size_t   head, count;
    int16_t *capture;
    size_t   captured, capture_max;
    size_t   starved;                   /* frames played while empty */
    bool     no_device;
};

static int fake_info(void *context, uint32_t *queued, uint32_t *capacity)
{
    struct fake_card *c = context;
    if (c->no_device)
        return -ENODEV;
    *queued = (uint32_t)c->count * 4;
    *capacity = FAKE_CAPACITY * 4;
    return 0;
}

static long fake_play(void *context, const void *samples, size_t bytes)
{
    struct fake_card *c = context;
    size_t frames = bytes / 4, room = FAKE_CAPACITY - c->count;
    if (frames > room)
        frames = room;
    const int16_t *s = samples;
    for (size_t i = 0; i < frames; i++) {
        size_t at = (c->head + c->count + i) % FAKE_CAPACITY;
        c->fifo[2 * at] = s[2 * i];
        c->fifo[2 * at + 1] = s[2 * i + 1];
    }
    c->count += frames;
    return (long)frames * 4;
}

static long fake_fade(void *context, uint32_t ms)
{
    struct fake_card *c = context;
    size_t keep = c->count < FAKE_MARGIN ? c->count : FAKE_MARGIN;
    size_t rest = c->count - keep, fade = ms * 48;
    if (fade > rest)
        fade = rest;
    for (size_t i = 0; i < fade; i++) {
        size_t at = (c->head + keep + i) % FAKE_CAPACITY;
        int32_t g = (int32_t)(((fade - i) << 15) / (fade + 1));
        c->fifo[2 * at] = (int16_t)((c->fifo[2 * at] * g) >> 15);
        c->fifo[2 * at + 1] = (int16_t)((c->fifo[2 * at + 1] * g) >> 15);
    }
    size_t dropped = rest - fade;
    c->count = keep + fade;
    return (long)dropped * 4;
}

/* Play `frames` (the time passes). */
static void fake_run(struct fake_card *c, size_t frames)
{
    for (size_t i = 0; i < frames; i++) {
        int16_t l = 0, r = 0;
        if (c->count > 0) {
            l = c->fifo[2 * c->head];
            r = c->fifo[2 * c->head + 1];
            c->head = (c->head + 1) % FAKE_CAPACITY;
            c->count--;
        } else {
            c->starved++;
        }
        if (c->captured < c->capture_max && (c->count > 0 || l || r || c->starved == 0)) {
            c->capture[2 * c->captured] = l;
            c->capture[2 * c->captured + 1] = r;
            c->captured++;
        }
    }
}

/* The queue for the engine: a list of paths, one after the other. */
struct fake_queue {
    const char *paths[6];
    int count, next;
};

static bool fake_next(void *context, char *path, size_t size, uint32_t *id)
{
    struct fake_queue *q = context;
    if (q->next >= q->count)
        return false;
    strlcpy(path, q->paths[q->next], size);
    *id = 100 + (uint32_t)q->next;
    q->next++;
    return true;
}

static int32_t gen_track(uint32_t n, uint32_t c, uint32_t salt)
{
    return gen_noise(n, c, salt) / 4;
}

static int write_track(const char *path, uint32_t rate, uint32_t frames, uint32_t salt)
{
    struct wav_spec w = { rate, 2, 16, 1, 0, frames };
    size_t size;
    uint8_t *wav = make_wav(&w, gen_track, salt, NULL, 0, &size);
    if (wav == NULL)
        return -ENOMEM;
    int err = write_file(path, wav, size);
    free(wav);
    return err;
}

/* Run the engine until it ends (or `limit` frames pass): 20 ms steps. */
static unsigned run_engine(struct player *p, struct fake_card *c, size_t limit, size_t *changed_at,
                           int max_changes)
{
    unsigned all = 0;
    int changes = 0;
    for (size_t t = 0; t < limit; t += 960) {
        unsigned ev = player_pump(p, 50);
        all |= ev;
        if ((ev & PLAYER_EV_TRACK_CHANGED) && changed_at != NULL && changes < max_changes)
            changed_at[changes++] = c->captured;
        if (ev & PLAYER_EV_ENDED)
            break;
        fake_run(c, 960);
    }
    return all;
}

static bool test_engine(void)
{
    remove_tree(TEST_DIR, 0);
    CHECK(dir_create(TEST_DIR) == 0);
    CHECK(write_track(TEST_DIR "/a.wav", 48000, 48000, 11) == 0);
    CHECK(write_track(TEST_DIR "/b.wav", 48000, 20000, 12) == 0);
    CHECK(write_track(TEST_DIR "/c.wav", 48000, 9000, 13) == 0);
    CHECK(write_track(TEST_DIR "/a44.wav", 44100, 30000, 14) == 0);
    CHECK(write_track(TEST_DIR "/b44.wav", 44100, 17000, 15) == 0);
    struct fake_card *card = calloc(1, sizeof *card);
    CHECK(card != NULL);
    card->capture_max = 48000 * 8;
    card->capture = malloc(card->capture_max * 4);
    CHECK(card->capture != NULL);
    struct audio_out out = { card, fake_info, fake_play, fake_fade };
    struct fake_queue fq = { { TEST_DIR "/b.wav" }, 1, 0 };
    struct player_next next = { &fq, fake_next };
    struct player *p = malloc(sizeof *p);
    CHECK(p != NULL && player_init(p, &out, &next) == 0);

    /* 1. Gapless: A then B, every sample, nothing between. */
    CHECK(player_play(p, TEST_DIR "/a.wav", 7, 0) == 0);
    CHECK(player_heard_id(p) == 7 && p->state == PLAYER_PLAYING);
    size_t changed[4] = { 0 };
    unsigned ev = run_engine(p, card, 48000 * 4, changed, 4);
    CHECK(ev & PLAYER_EV_ENDED);
    CHECK(ev & PLAYER_EV_TRACK_CHANGED);
    CHECK(card->captured == 68000);
    for (size_t i = FADE_FRAMES; i < 48000; i++)
        CHECK(card->capture[2 * i] == gen_track((uint32_t)i, 0, 11) &&
              card->capture[2 * i + 1] == gen_track((uint32_t)i, 1, 11));
    for (size_t i = 0; i < 20000; i++)
        CHECK(card->capture[2 * (48000 + i)] == gen_track((uint32_t)i, 0, 12));
    /* B was announced when the listener got there (one 20 ms step). */
    CHECK(changed[0] >= 48000 - 960 && changed[0] <= 48000 + 960);
    CHECK(p->underruns == 0 && p->state == PLAYER_STOPPED && player_heard_id(p) == 0);

    /* 2. Gapless through the resampler: as one stream. */
    card->captured = 0;
    card->starved = 0;
    fq = (struct fake_queue){ { TEST_DIR "/b44.wav" }, 1, 0 };
    CHECK(player_play(p, TEST_DIR "/a44.wav", 8, 0) == 0);
    ev = run_engine(p, card, 48000 * 4, NULL, 0);
    CHECK(ev & PLAYER_EV_ENDED);
    int32_t *both = malloc(47000 * 2 * sizeof *both);
    int16_t *want = malloc(52000 * 2 * sizeof *want);
    CHECK(both != NULL && want != NULL);
    for (uint32_t i = 0; i < 47000; i++)
        for (uint32_t c = 0; c < 2; c++)
            both[2 * i + c] = (i < 30000 ? gen_track(i, c, 14) : gen_track(i - 30000, c, 15)) * 256;
    struct resampler rs = { 0 };
    CHECK(resampler_init(&rs, 44100, 2) == 0);
    size_t made = resample_all(&rs, both, 47000, 2, want, false);
    resampler_free(&rs);
    CHECK(card->captured == made);
    bool same = true;
    for (size_t i = FADE_FRAMES * 2; i < made * 2; i++) {
        if (same && card->capture[i] != want[i])
            printf("music selftest: gapless differs at %zu: %d, not %d\n", i / 2, card->capture[i], want[i]);
        same &= card->capture[i] == want[i];
    }
    CHECK(same);
    free(both);
    free(want);

    /* 3. Pause and resume: it goes on exactly where the sound stopped
     *    (after the faded bit), and the position says so. */
    card->captured = 0;
    fq = (struct fake_queue){ { 0 }, 0, 0 };
    CHECK(player_play(p, TEST_DIR "/a.wav", 9, 0) == 0);
    run_engine(p, card, 9600, NULL, 0);            /* 0.2 s */
    player_pump(p, 50);
    player_pause(p);
    CHECK(p->state == PLAYER_PAUSED);
    size_t heard_then = card->captured;
    fake_run(card, 48000);                          /* plays out the margin and fade */
    size_t stop = card->captured;
    CHECK(stop - heard_then == FAKE_MARGIN + FADE_FRAMES);
    uint64_t pos = player_position_ms(p);
    player_pump(p, 50);
    CHECK(player_position_ms(p) == (uint64_t)stop * 1000 / 48000);
    CHECK(pos <= player_position_ms(p));
    fake_run(card, 4800);                           /* paused: nothing comes */
    CHECK(card->captured == stop);
    player_resume(p);
    run_engine(p, card, 4800, NULL, 0);
    for (size_t i = stop + FADE_FRAMES; i < stop + 2000; i++)
        CHECK(card->capture[2 * i] == gen_track((uint32_t)i, 0, 11));

    /* 4. Seek: the next sound (after the fade) is from the new place. */
    size_t before_seek = card->captured;
    CHECK(player_seek(p, 500) == 0);
    run_engine(p, card, 9600, NULL, 0);
    size_t from = before_seek + card->count;        /* (what the card held) */
    (void)from;
    bool found = false;
    for (size_t i = before_seek; i < card->captured - 2000 && !found; i++) {
        if (card->capture[2 * i] == gen_track(24000 + FADE_FRAMES, 0, 11) &&
            card->capture[2 * i + 2] == gen_track(24001 + FADE_FRAMES, 0, 11) &&
            card->capture[2 * i + 4] == gen_track(24002 + FADE_FRAMES, 0, 11))
            found = i - before_seek <= FAKE_MARGIN + 3 * FADE_FRAMES + 960;
    }
    CHECK(found);
    uint64_t at = player_position_ms(p);
    CHECK(at >= 500 && at <= 500 + 250);
    CHECK(player_length_ms(p) == 1000);

    /* 5. Requeue: B was decoded ahead; the queue changes to C before the
     *    listener gets there - C plays, not B. */
    card->captured = 0;
    fq = (struct fake_queue){ { TEST_DIR "/b.wav", TEST_DIR "/c.wav" }, 2, 0 };
    CHECK(player_play(p, TEST_DIR "/a.wav", 10, 0) == 0);
    size_t lead = card->count;                      /* the old sound, fading */
    CHECK(lead == FAKE_MARGIN + FADE_FRAMES);
    run_engine(p, card, 4800, NULL, 0);
    CHECK(fq.next == 1);                            /* B was asked for already */
    fq.next = 1;                                    /* "the queue changed": C is next */
    CHECK(player_requeue(p));
    ev = run_engine(p, card, 48000 * 4, NULL, 0);
    CHECK(ev & PLAYER_EV_ENDED);
    CHECK(card->captured == lead + 48000 + 9000);
    for (size_t i = 0; i < 9000; i++)
        CHECK(card->capture[2 * (lead + 48000 + i)] == gen_track((uint32_t)i, 0, 13));

    /* 6. A file that can't be played is skipped with an error. */
    card->captured = 0;
    fq = (struct fake_queue){ { TEST_DIR "/missing.wav", TEST_DIR "/c.wav" }, 2, 0 };
    CHECK(player_play(p, TEST_DIR "/b.wav", 11, 0) == 0);
    ev = run_engine(p, card, 48000 * 4, NULL, 0);
    CHECK((ev & PLAYER_EV_ERROR) && (ev & PLAYER_EV_ENDED));
    CHECK(p->last_error == -ENOENT && card->captured == 20000 + 9000);
    CHECK(player_play(p, TEST_DIR "/missing.wav", 1, 0) == -ENOENT);
    CHECK(player_play(p, TEST_DIR "/a.wav", 1, 5000) == 0);    /* past the end: start */
    CHECK(player_position_ms(p) == 0);
    player_stop(p);
    CHECK(player_heard_id(p) == 0 && player_pump(p, 10) == 0);
    card->no_device = true;
    CHECK(player_play(p, TEST_DIR "/a.wav", 1, 0) == -ENODEV);
    player_free(p);
    free(p);
    free(card->capture);
    free(card);
    remove_tree(TEST_DIR, 0);
    return true;
}

/* --------------------------------------------------------------- fuzz -- */

/* Damage a copy of a file in one of several ways. */
static size_t damage(uint8_t *m, const uint8_t *orig, size_t n)
{
    memcpy(m, orig, n);
    size_t len = n;
    switch (next_random() % 6) {
    case 0:                                 /* a few flipped bits */
        for (int i = 1 + (int)(next_random() % 16); i > 0; i--)
            m[next_random() % len] ^= (uint8_t)(1u << (next_random() % 8));
        break;
    case 1:                                 /* cut off */
        len = next_random() % (n + 1);
        break;
    case 2:                                 /* random bytes here and there */
        for (int i = 1 + (int)(next_random() % 100); i > 0; i--)
            m[next_random() % len] = (uint8_t)next_random();
        break;
    case 3: {                               /* a stretch of garbage */
        size_t at = next_random() % len, k = next_random() % 2048;
        if (at + k > len)
            k = len - at;
        for (size_t i = 0; i < k; i++)
            m[at + i] = (uint8_t)next_random();
        break;
    }
    case 4:                                 /* the headers hit */
        for (int i = 1 + (int)(next_random() % 6); i > 0; i--)
            m[next_random() % (len < 256 ? len : 256)] ^= (uint8_t)(1u << (next_random() % 8));
        break;
    default: {                              /* a stretch of 0xFF (false syncs) */
        size_t at = next_random() % len, k = next_random() % 64;
        if (at + k > len)
            k = len - at;
        memset(m + at, 0xFF, k);
        break;
    }
    }
    return len;
}

static bool fuzz_one(const char *name, const uint8_t *orig, size_t n, unsigned rounds)
{
    uint8_t *m = malloc(n + 16);
    int32_t *buf = malloc(4096 * DEC_MAX_CHANNELS * sizeof *buf);
    CHECK(m != NULL && buf != NULL);
    for (unsigned it = 0; it < rounds; it++) {
        size_t len = damage(m, orig, n);
        struct track t;
        if (track_open_memory(&t, m, len, name) == 0) {
            CHECK(t.info.channels >= 1 && t.info.channels <= DEC_MAX_CHANNELS);
            CHECK(t.info.rate >= 1000);
            uint64_t frames = 0;
            int seeks = 0;
            for (;;) {
                long got = track_read(&t, buf, 1 + next_random() % 4096);
                CHECK(got <= 4096);
                if (got <= 0)
                    break;
                frames += (uint64_t)got;
                CHECK(frames < 20u * 1000 * 1000);      /* never endless */
                if (seeks < 2 && next_random() % 64 == 0) {
                    track_seek(&t, next_random() % (t.info.frames + 100));
                    seeks++;
                }
            }
            track_close(&t);
        }
        struct mreader r;
        struct track_meta meta;
        mr_open_memory(&r, m, len);
        probe_reader(&r, name, &meta);
        CHECK(strlen(meta.tags.title) < TAG_TEXT_MAX);
    }
    free(m);
    free(buf);
    return true;
}

static bool test_fuzz(void)
{
    unsigned rounds = fast ? 40 : 250;
    for (size_t i = 0; i < music_test_file_count; i++) {
        const struct test_file *f = &music_test_files[i];
        if (!fuzz_one(f->name, f->data, (size_t)(f->end - f->data), rounds))
            return false;
    }
    /* WAV, and a tag-heavy MP3 (an ID3v2.3 tag with pictures in front). */
    struct wav_spec w = { 44100, 2, 24, 0xFFFE, 0, 3000 };
    size_t size;
    uint8_t *wav = make_wav(&w, gen_noise, 9, NULL, 0, &size);
    CHECK(wav != NULL);
    bool ok = fuzz_one("f.wav", wav, size, rounds);
    free(wav);
    if (!ok)
        return false;
    const struct test_file *f = test_file("m2mono.mp3");
    struct tag_builder *t = calloc(1, sizeof *t);
    CHECK(t != NULL);
    tb_header(t, 3, 0);
    tb_frame(t, 3, "TIT2", "\1\xFF\xFEX\0Y\0", 7, 0);
    static const uint8_t pic[] = { 0, 'i', 'm', 'a', 'g', 'e', '/', 'b', 'm', 'p', 0, 3, 0, 'B', 'M', 9 };
    tb_frame(t, 3, "APIC", pic, sizeof pic, 0);
    tb_frame(t, 3, "TRCK", "\0001/2", 4, 0);
    tb_finish(t, 32);
    size_t fsize = (size_t)(f->end - f->data);
    uint8_t *tagged = malloc(t->n + fsize);
    CHECK(tagged != NULL);
    memcpy(tagged, t->b, t->n);
    memcpy(tagged + t->n, f->data, fsize);
    ok = fuzz_one("t.mp3", tagged, t->n + fsize, rounds);
    free(tagged);
    free(t);
    return ok;
}

/* ---------------------------------------------------------- playlists -- */

/* playlist.c: names, edits and their limits, the file written and read
 * back the same, a power cut while saving, and damaged files - every
 * byte flipped, cut short, lines too long, too many lists - read without
 * a crash and within the limits. */
static bool test_playlists(void)
{
    struct playlists pl = { 0 };
    pl.queue_current = -1;
    char clean[PLAYLIST_NAME_MAX];
    CHECK(playlist_name_check("  Road trip ", clean, sizeof clean) == 0 &&
          strcmp(clean, "Road trip") == 0);
    CHECK(playlist_name_check("   ", clean, sizeof clean) == -EINVAL);
    CHECK(playlist_name_check("a\tb", clean, sizeof clean) == -EINVAL);
    char longname[PLAYLIST_NAME_MAX + 1];
    memset(longname, 'x', sizeof longname - 1);
    longname[sizeof longname - 1] = '\0';
    CHECK(playlist_name_check(longname, clean, sizeof clean) == -ENAMETOOLONG);
    CHECK(playlist_create(&pl, "Road trip") == 0);
    CHECK(playlist_create(&pl, "Evening") == 1);
    CHECK(playlist_create(&pl, "Road trip") == -EEXIST);
    CHECK(playlist_rename(&pl, 1, "Road trip") == -EEXIST);
    CHECK(playlist_rename(&pl, 1, "Late \\ night") == 0);
    CHECK(playlist_rename(&pl, 7, "x") == -ENOENT);
    CHECK(playlist_add_path(&pl.lists[0], "/disk0/a\tb.mp3") == -EINVAL);
    CHECK(playlist_add_path(&pl.lists[0], "relative.mp3") == -EINVAL);
    CHECK(playlist_add_path(&pl.lists[0], "/disk0/one.flac") == 0);
    CHECK(playlist_add_path(&pl.lists[0], "/disk0/two \\ two.mp3") == 0);
    CHECK(playlist_add_path(&pl.lists[0], "/disk0/three.wav") == 0);
    CHECK(playlist_move(&pl.lists[0], 2, 0) && strcmp(pl.lists[0].paths[0], "/disk0/three.wav") == 0);
    CHECK(!playlist_move(&pl.lists[0], 0, 3));
    CHECK(playlist_remove_at(&pl.lists[0], 1) && pl.lists[0].count == 2);
    pl.has_queue = true;
    pl.queue_current = 1;
    CHECK(playlist_add_path(&pl.queue, "/disk0/q1.mp3") == 0);
    CHECK(playlist_add_path(&pl.queue, "/disk0/q2.mp3") == 0);

    /* written and read back: the same text */
    char *text = NULL, *again = NULL;
    size_t size = 0, size2 = 0, skipped = 9;
    CHECK(playlists_text(&pl, &text, &size) == 0);
    char *copy = malloc(size + 1);
    CHECK(copy != NULL);
    memcpy(copy, text, size);
    copy[size] = '\0';
    struct playlists back = { 0 };
    CHECK(playlists_parse(&back, copy, size, &skipped) == 0 && skipped == 0);
    CHECK(back.count == 2 && strcmp(back.lists[1].name, "Late \\ night") == 0);
    CHECK(back.lists[0].count == 2 && strcmp(back.lists[0].paths[1], "/disk0/two \\ two.mp3") == 0);
    CHECK(back.has_queue && back.queue.count == 2 && back.queue_current == 1);
    CHECK(playlists_text(&back, &again, &size2) == 0);
    CHECK(size2 == size && memcmp(text, again, size) == 0);
    free(again);
    free(copy);

    /* saved on the disk, and a save cut by a power failure keeps the old */
    const char *path = TEST_DIR "/playlists.txt";
    remove_tree(TEST_DIR, 0);
    CHECK(dir_create(TEST_DIR) == 0);
    CHECK(playlists_save(&pl, path) == 0);
    CHECK(playlist_delete(&pl, 0) == 0 && pl.count == 1);
    file_save_fail_step = FILE_SAVE_FAIL_SYNC;
    CHECK(playlists_save(&pl, path) == -EIO);
    file_save_fail_step = 0;
    CHECK(playlists_load(&back, path, &skipped) == 0 && back.count == 2 && skipped == 0);

    /* not this format, and too big */
    char other[] = "kovalen-music-playlists 9\nplaylist\tx\n";
    CHECK(playlists_parse(&back, other, sizeof other - 1, &skipped) == -EINVAL);
    CHECK(playlists_parse(&back, other, PLAYLISTS_FILE_MAX + 1, &skipped) == -EFBIG);

    /* lines that break the rules are skipped and counted */
    char bad[] = "kovalen-music-playlists 1\r\n"
                 "song\t/before/any.mp3\n"          /* no list yet           */
                 "playlist\t\n"                     /* no name               */
                 "song\t/its/song.mp3\n"            /* ...its songs go too   */
                 "playlist\tA\n"
                 "song\tnot/absolute\n"
                 "song\t/a/1.mp3\textra\n"          /* a field too many      */
                 "song\t/a/2.mp3\n"
                 "playlist\tA\n"                    /* the same name again   */
                 "song\t/dup.mp3\n"
                 "queue\tnine\n"
                 "queue\t5\n"                       /* past the end: 0       */
                 "song\t/q.mp3\n"
                 "queue\t0\n"                       /* a second queue        */
                 "whatever\n"
                 "song\t/a/3.mp3";                  /* no \n at the end      */
    CHECK(playlists_parse(&back, bad, sizeof bad - 1, &skipped) == 0);
    CHECK(back.count == 1 && back.lists[0].count == 1 &&
          strcmp(back.lists[0].paths[0], "/a/2.mp3") == 0);
    CHECK(back.has_queue && back.queue.count == 1 && back.queue_current == 0);
    CHECK(skipped == 11);

    /* a cut last line (no \n: the writer always ends one) is damage, not
     * a song with a shorter path (review, 23 December 2026) */
    char cut[] = "kovalen-music-playlists 1\nplaylist\tB\nsong\t/a/1.mp3\nsong\t/disk0/Mus";
    CHECK(playlists_parse(&back, cut, sizeof cut - 1, &skipped) == 0);
    CHECK(back.count == 1 && back.lists[0].count == 1 && skipped == 1);

    /* the limits: more lists and songs than allowed are refused */
    size_t cap = (PLAYLISTS_MAX + 5) * 16 + (PLAYLIST_SONGS_MAX + 5) * 12 + 64;
    char *many = malloc(cap);
    CHECK(many != NULL);
    size_t at = (size_t)snprintf(many, cap, "kovalen-music-playlists 1\n");
    at += (size_t)snprintf(many + at, cap - at, "playlist\tL0\n");
    for (int i = 0; i < PLAYLIST_SONGS_MAX + 5; i++)
        at += (size_t)snprintf(many + at, cap - at, "song\t/s%d\n", i);
    for (int i = 1; i < PLAYLISTS_MAX + 5; i++)
        at += (size_t)snprintf(many + at, cap - at, "playlist\tL%d\n", i);
    CHECK(at < cap);
    CHECK(playlists_parse(&back, many, at, &skipped) == 0);
    CHECK(back.count == PLAYLISTS_MAX && back.lists[0].count == PLAYLIST_SONGS_MAX);
    CHECK(skipped == 5 + 5);         /* the songs and the lists past the limits */
    free(many);

    /* damaged copies: a byte changed, cut short, a NUL inside */
    uint64_t seed = 0x5EED0F11;
    unsigned rounds = fast ? 300 : 3000;
    char *damaged = malloc(size + 1);
    CHECK(damaged != NULL);
    for (unsigned r = 0; r < rounds; r++) {
        memcpy(damaged, text, size);
        size_t n = size - (r % 3 == 0 ? rng_next(&seed) % size : 0);
        for (int k = 0; k < 1 + (int)(r % 4); k++)
            damaged[rng_next(&seed) % n] = (char)(rng_next(&seed) & 0xFF);
        damaged[n] = '\0';
        if (playlists_parse(&back, damaged, n, &skipped) == 0) {
            CHECK(back.count <= PLAYLISTS_MAX);
            for (size_t i = 0; i < back.count; i++) {
                CHECK(back.lists[i].count <= PLAYLIST_SONGS_MAX);
                CHECK(strlen(back.lists[i].name) < PLAYLIST_NAME_MAX);
                for (size_t k = 0; k < back.lists[i].count; k++)
                    CHECK(back.lists[i].paths[k][0] == '/' &&
                          strlen(back.lists[i].paths[k]) < MUSIC_PATH_MAX);
            }
            CHECK(back.queue_current >= -1 &&
                  (back.queue_current < 0 || (size_t)back.queue_current < back.queue.count));
        }
    }
    free(damaged);
    free(text);
    playlists_free(&back);
    playlists_free(&pl);
    remove_tree(TEST_DIR, 0);
    return true;
}

/* -------------------------------------------------------------- speed -- */

static bool test_speed(void)
{
    static const char *const names[] = { "m1cbr.mp3", "f16s.flac" };
    int32_t *buf = malloc(4096 * 2 * sizeof *buf);
    int16_t *out = malloc(8192 * 2 * sizeof *out);
    CHECK(buf != NULL && out != NULL);
    for (int k = 0; k < 2; k++) {
        const struct test_file *f = test_file(names[k]);
        uint64_t frames = 0, start = uptime_ms(), took;
        uint32_t rate = 44100;
        do {
            struct track t;
            CHECK(track_open_memory(&t, f->data, (size_t)(f->end - f->data), f->name) == 0);
            long got;
            while ((got = track_read(&t, buf, 4096)) > 0)
                frames += (uint64_t)got;
            track_close(&t);
            took = uptime_ms() - start;
        } while (took < 400);
        uint64_t times = frames * 1000 / rate / (took ? took : 1);
        printf("music selftest: %s decodes %llu times faster than real time\n", f->name,
               (unsigned long long)times);
        /* MP3 must leave the processor mostly free, even emulated. */
        CHECK(times >= (k == 0 ? 4u : 8u));
    }
    /* The resampler, 44.1 -> 48 kHz stereo. */
    struct resampler rs = { 0 };
    CHECK(resampler_init(&rs, 44100, 2) == 0);
    for (int i = 0; i < 4096 * 2; i++)
        buf[i] = gen_noise((uint32_t)i, 0, 1) * 64;
    uint64_t frames = 0, start = uptime_ms(), took;
    do {
        resampler_process(&rs, buf, 4096, out, 8192);
        frames += 4096;
        took = uptime_ms() - start;
    } while (took < 300);
    uint64_t times = frames * 1000 / 44100 / (took ? took : 1);
    printf("music selftest: the resampler runs %llu times faster than real time\n",
           (unsigned long long)times);
    CHECK(times >= 8);
    resampler_free(&rs);
    free(buf);
    free(out);
    return true;
}

/* ----------------------------------------------------------- pictures -- */

/* The window drawn headless (scenes.c), its pixels hashed: the pictures
 * Music keeps as it moves to kui (TK7). A changed hash is printed with
 * the new number; the picture is looked at (--golden-out) before the
 * number here changes. */
static bool test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[MUSIC_SCENE_COUNT] = {
        [MUSIC_SCENE_SONGS]      = { "songs", 0x4dd793e49b913ee7ull },
        [MUSIC_SCENE_ALBUMS]     = { "albums", 0x9bb50f97edf43f24ull },
        [MUSIC_SCENE_QUEUE_MENU] = { "queue-menu", 0x2a9db59f014cf4b9ull },
        [MUSIC_SCENE_PROPERTIES] = { "properties", 0x043fd7e648c459abull },
        [MUSIC_SCENE_FOLDERS]    = { "folders", 0xb9f75fe3e3be9e23ull },
        [MUSIC_SCENE_SONGS_TEXT_150] = { "songs-text-150", 0xd0c1f922d533cdf6ull },
    };
    bool ok = true;
    for (int i = 0; i < MUSIC_SCENE_COUNT; i++) {
        struct gfx_surface s;
        int r = music_scene(i, &s);
        checks++;
        if (r < 0) {
            printf("music selftest: FAILED: scene %s: %s\n", scenes[i].name, error_name(-r));
            ok = false;
            continue;
        }
        checks++;
        if (golden_check("music", scenes[i].name, &s, scenes[i].expected) < 0)
            ok = false;
        free(s.pixels);
    }
    return ok;
}

/* ------------------------------------------------------------ window -- */

/* An element's id from its keys below the window's root. */
static kui_id path_id(const char *const *keys, size_t count)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (size_t i = 0; i < count; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}
#define PATH(...) path_id((const char *const[]){ __VA_ARGS__ },                      \
                          sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *))

static kui_id column_id(enum column c)
{
    kui_id head = PATH("music", "body", "top", "main", "head");
    return kui_child_id(head, kui_key_n("col", (uint64_t)c));
}

static kui_id dialog_part(const char *const *keys, size_t count)
{
    kui_id id = kui_child_id(kui_child_id(0, kui_key("kui-root")),
                             kui_key_n("dialog", app.dialog_generation));
    for (size_t i = 0; i < count; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}
#define DIALOG(...) dialog_part((const char *const[]){ __VA_ARGS__ },                \
                                sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *))

static uint32_t id_of_title(const char *title)
{
    for (size_t i = 0; i < app.lib.count; i++)
        if (strcmp(song_title(&app.lib.songs[i]), title) == 0)
            return app.lib.songs[i].id;
    return 0;
}

static kui_app *win_app;
static uint64_t win_clock;
static struct fake_card *win_card;

static void win_key(uint32_t key, uint32_t mods)
{
    scene_event(win_app, KUI_EV_KEY_DOWN, key, mods, 0, 0, &win_clock);
    scene_step(win_app, &win_clock, NULL);
}

static void win_text(const char *t)
{
    win_clock += 20;
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = t,
                           .text_len = strlen(t), .time_ms = win_clock };
    kui_app_event(win_app, &e);
    scene_step(win_app, &win_clock, NULL);
}

static int win_act(kui_id id, enum kui_action action)
{
    int r = kui_act(kui_app_ui(win_app), id, action, KUI_SOURCE_PERSON, 0);
    scene_step(win_app, &win_clock, NULL);
    return r;
}

static void win_focus_list(void)
{
    win_act(ui_list_id(), KUI_ACT_FOCUS);
}

/* Time passes while the pretend card plays: the tick feeds the engine. */
static void win_play(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 40) {
        win_clock += 40;
        scene_step(win_app, &win_clock, NULL);
        fake_run(win_card, 40 * 48);
    }
}

/* The window as a person uses it, without a screen: the views and their
 * keys, sorting, search, choosing, playing through a pretend sound card
 * (Space, next, previous, seek, the tray), the volume keys, a queue row
 * dragged, the right-click menu, Properties, Library folders refusing a
 * path that isn't there, and the window's X. */
static bool test_window(void)
{
    remove_tree(TEST_DIR, 0);
    CHECK(dir_create(TEST_DIR) == 0);
    CHECK(write_track(TEST_DIR "/One.wav", 48000, 48000 * 8, 21) == 0);
    CHECK(write_track(TEST_DIR "/Two.wav", 48000, 48000 * 8, 22) == 0);
    win_card = calloc(1, sizeof *win_card);
    CHECK(win_card != NULL);
    win_card->capture_max = 0;
    win_clock = 1000;
    win_app = NULL;
    CHECK(scene_open(&win_app) == 0);
    scene_step(win_app, &win_clock, NULL);

    /* the sidebar: a click on each view opens it (each used to open Songs:
     * every item sent the same message) */
    for (int v = VIEW_COUNT - 1; v >= 0; v--) {
        CHECK(win_act(ui_view_id(v), KUI_ACT_PRESS) == 0);
        CHECK(app.view == (enum view)v);
    }

    /* the views: Ctrl+2 Albums (4 tiles), Home and Enter open the first */
    win_focus_list();
    win_key('2', KUI_MOD_CTRL);
    CHECK(app.view == VIEW_ALBUMS && app.tile_count == 4);
    win_focus_list();
    win_key(KUI_KEY_HOME, 0);
    CHECK(app.selected == 0);
    win_key(KUI_KEY_ENTER, 0);
    CHECK(app.group_open >= 0 && app.row_count == 3 &&
          strcmp(app.group_name, "Glass Orchard") == 0);
    win_key(KUI_KEY_BACKSPACE, 0);
    CHECK(app.group_open < 0 && app.tile_count == 4);
    win_key('1', KUI_MOD_CTRL);
    CHECK(app.view == VIEW_SONGS && app.row_count == 12);

    /* sorting: Title again is the other way */
    CHECK(app.sort == SORT_TITLE && !app.descending);
    CHECK(win_act(column_id(COL_TITLE), KUI_ACT_PRESS) == 0);
    CHECK(app.sort == SORT_TITLE && app.descending);
    CHECK(strcmp(song_title(row_song(0)), "Velvet Static") == 0);
    CHECK(win_act(column_id(COL_ARTIST), KUI_ACT_PRESS) == 0);
    CHECK(app.sort == SORT_ARTIST && !app.descending);
    CHECK(win_act(column_id(COL_TITLE), KUI_ACT_PRESS) == 0);
    CHECK(app.sort == SORT_TITLE && !app.descending);

    /* search, by the box (as an agent types it) and Esc from the list */
    CHECK(kui_act_text(kui_app_ui(win_app), ui_search_id(), "orchard", 7, KUI_SOURCE_AGENT,
                       7) == 0);
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.search_length == 7 && app.row_count == 3);
    win_focus_list();
    win_key(KUI_KEY_ESCAPE, 0);
    CHECK(app.search_length == 0 && app.row_count == 12);
    win_key('f', KUI_MOD_CTRL);
    CHECK(kui_focused(kui_app_ui(win_app)) == ui_search_id());

    /* choosing with the keys: the arrows are the player's (kui 1.1
     * KUI_ARROWS_OUT), Shift+arrows and the page keys choose */
    win_focus_list();
    win_key(KUI_KEY_HOME, 0);
    CHECK(app.selected == 0);
    win_key(KUI_KEY_DOWN, KUI_MOD_SHIFT);
    CHECK(app.selected == 1);
    win_key(KUI_KEY_END, 0);
    CHECK(app.selected == 11);
    win_key(KUI_KEY_UP, KUI_MOD_SHIFT);
    CHECK(app.selected == 10);
    uint32_t volume = app.volume;
    win_key(KUI_KEY_UP, 0);
    CHECK(app.volume == volume + 5 && app.selected == 10);
    win_key(KUI_KEY_DOWN, 0);
    CHECK(app.volume == volume);
    win_text("m");
    CHECK(app.muted);
    win_text("m");
    CHECK(!app.muted);
    bool shuffle = app.queue.shuffle;
    win_text("s");
    CHECK(app.queue.shuffle != shuffle);
    win_text("s");
    CHECK(app.queue.shuffle == shuffle);
    win_text("r");
    CHECK(app.queue.repeat == REPEAT_ALL);
    win_text("r");
    CHECK(app.queue.repeat == REPEAT_ONE);
    win_text("r");
    CHECK(app.queue.repeat == REPEAT_OFF);

    /* playing: two real files through the pretend card */
    struct audio_out out = { win_card, fake_info, fake_play, fake_fade };
    player_free(&app.player);
    CHECK(player_init(&app.player, &out, &music_next_track) == 0);
    app.have_player = true;
    long one = library_add_file(&app.lib, TEST_DIR "/One.wav", true);
    long two = library_add_file(&app.lib, TEST_DIR "/Two.wav", true);
    CHECK(one >= 0 && two >= 0);
    uint32_t ids[2] = { app.lib.songs[one].id, app.lib.songs[two].id };
    CHECK(queue_set(&app.queue, ids, 2, 0) == 0);
    app.resume_ms = 0;
    app.decode_index = 0;
    win_key(KUI_KEY_SPACE, 0);
    CHECK(app.player.state == PLAYER_PLAYING && app.queue.current == 0);
    CHECK(strstr(kui_app_title(win_app), "One") != NULL);
    CHECK(app.tick_timer > 0 && app.tick_ms == 40);
    win_play(1000);
    uint64_t at = player_position_ms(&app.player);
    CHECK(at >= 600 && at <= 1400);
    CHECK(win_card->starved == 0);
    win_key(KUI_KEY_RIGHT, 0);                  /* 5 s on */
    at = player_position_ms(&app.player);
    CHECK(at >= 5600 && at <= 6600);
    win_key(KUI_KEY_RIGHT, KUI_MOD_CTRL);       /* the next song */
    win_play(200);
    CHECK(app.queue.current == 1 && strstr(kui_app_title(win_app), "Two") != NULL);
    win_key(KUI_KEY_LEFT, KUI_MOD_CTRL);        /* under 3 s in: the one before */
    win_play(200);
    CHECK(app.queue.current == 0);
    win_key(KUI_KEY_SPACE, 0);
    win_play(300);
    CHECK(app.player.state == PLAYER_PAUSED && app.tick_ms == 250);
    /* the tray's left click plays again */
    struct kui_msg tray = { .size = sizeof tray, .msg = MSG_TRAY, .what = KUI_WHAT_TRAY,
                            .source = KUI_SOURCE_PERSON, .x = 1 };
    CHECK(kui_app_deliver(win_app, &tray));
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.player.state == PLAYER_PLAYING);
    CHECK(kui_app_tray(win_app, 0) == MSG_TRAY);
    /* the tray's menu: Pause first (bold) while playing; Next, Show Music */
    CHECK(app.tray_menu_playing == 1);
    struct kui_msg tray_menu = { .size = sizeof tray_menu, .msg = MSG_TRAY,
                                 .what = KUI_WHAT_TRAY_MENU, .source = KUI_SOURCE_PERSON,
                                 .value = 0, .last = 1 };
    CHECK(kui_app_deliver(win_app, &tray_menu));
    win_play(200);
    CHECK(app.queue.current == 1 && app.player.state == PLAYER_PLAYING);
    tray_menu.last = 2;                         /* Previous */
    CHECK(kui_app_deliver(win_app, &tray_menu));
    win_play(200);
    CHECK(app.queue.current == 0);
    tray_menu.last = 0;                         /* Pause */
    CHECK(kui_app_deliver(win_app, &tray_menu));
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.player.state == PLAYER_PAUSED && app.tray_menu_playing == 0);
    tray_menu.last = 4;                         /* Show Music: headless, nothing */
    CHECK(kui_app_deliver(win_app, &tray_menu));
    tray_menu.last = 3;                         /* the separator: nothing */
    CHECK(kui_app_deliver(win_app, &tray_menu));
    tray_menu.last = 0;
    CHECK(kui_app_deliver(win_app, &tray_menu));
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.player.state == PLAYER_PLAYING && app.tray_menu_playing == 1);
    /* the bar's Play, as an agent presses it */
    CHECK(win_act(ui_bar_id("play"), KUI_ACT_PRESS) == 0);
    CHECK(app.player.state == PLAYER_PAUSED);

    /* the media session (K1310 step 3): what plays is told (paused now,
     * the first song); the island's and the keys' controls obeyed */
    CHECK(app.media_on && app.media_state == WM_MEDIA_PAUSED && app.media_track == ids[0]);
    struct wm_media_event me = { .what = WM_MEDIA_EV_PLAY_PAUSE, .origin = WM_MEDIA_FROM_ISLAND };
    struct kui_msg media = { .size = sizeof media, .msg = MSG_MEDIA, .what = KUI_WHAT_MEDIA,
                             .source = KUI_SOURCE_PERSON, .raw = &me };
    uint32_t done = app.media_controls_done;
    media.value = (int32_t)me.what;
    CHECK(kui_app_deliver(win_app, &media));
    win_play(200);
    CHECK(app.player.state == PLAYER_PLAYING && app.media_state == WM_MEDIA_PLAYING);
    me.what = WM_MEDIA_EV_NEXT;
    me.origin = WM_MEDIA_FROM_KEY;
    CHECK(kui_app_deliver(win_app, &media));
    win_play(200);
    CHECK(app.queue.current == 1 && app.media_track == ids[1]);
    me.what = WM_MEDIA_EV_PREVIOUS;
    CHECK(kui_app_deliver(win_app, &media));
    win_play(200);
    CHECK(app.queue.current == 0 && app.media_track == ids[0]);
    me.what = WM_MEDIA_EV_SEEK;
    me.position_ms = 4000;
    CHECK(kui_app_deliver(win_app, &media));
    win_play(100);
    at = player_position_ms(&app.player);
    CHECK(at >= 3900 && at <= 4600);
    CHECK(app.media_position >= 3900 && app.media_position <= 4600);  /* a seek is told */
    me.what = WM_MEDIA_EV_STOP;                 /* no stop of its own: a pause */
    CHECK(kui_app_deliver(win_app, &media));
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.player.state == PLAYER_PAUSED && app.media_state == WM_MEDIA_PAUSED);
    CHECK(kui_app_deliver(win_app, &media));    /* Stop again: never a start */
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.player.state == PLAYER_PAUSED);
    CHECK(app.media_controls_done == done + 5);
    /* a refusal, a newer desktop's event and a message without its event:
     * nothing done */
    me.what = WM_MEDIA_EV_REFUSED;
    me.rule = WM_MEDIA_RULE_LIMIT;
    me.error = -ENOSPC;
    CHECK(kui_app_deliver(win_app, &media));
    me.what = 99;
    CHECK(kui_app_deliver(win_app, &media));
    media.raw = NULL;
    me.what = WM_MEDIA_EV_PLAY_PAUSE;
    CHECK(kui_app_deliver(win_app, &media));
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.player.state == PLAYER_PAUSED && app.media_controls_done == done + 5);
    /* the position told only when it drifts: a paused session's SET is
     * not made again for nothing */
    uint64_t told = app.media_told_at;
    win_play(300);
    CHECK(app.media_told_at == told);
    /* refused for its rate (songs stopped and started fast): no session
     * there, so it is told again at the housekeeping */
    media.raw = &me;
    me.what = WM_MEDIA_EV_REFUSED;
    me.rule = WM_MEDIA_RULE_RATE;
    me.error = -EAGAIN;
    CHECK(kui_app_deliver(win_app, &media));
    CHECK(!app.media_on && app.media_retry);
    struct kui_msg tidy = { .size = sizeof tidy, .msg = MSG_HOUSE };
    CHECK(kui_app_deliver(win_app, &tidy));
    CHECK(app.media_on && !app.media_retry && app.media_state == WM_MEDIA_PAUSED);

    /* the queue: a row dragged two rows down with the pointer */
    uint32_t ids3[3] = { app.lib.songs[one].id, app.lib.songs[two].id,
                         id_of_title("Velvet Static") };
    CHECK(queue_set(&app.queue, ids3, 3, 0) == 0);
    win_key('5', KUI_MOD_CTRL);
    CHECK(app.view == VIEW_QUEUE && app.row_count == 3);
    struct gfx_rect list;
    CHECK(kui_rect_of(kui_app_ui(win_app), ui_list_id(), &list));
    int32_t x = list.x + list.w / 2, y0 = list.y + ROW_H / 2;
    scene_event(win_app, KUI_EV_POINTER_DOWN, 0, 0, x, y0, &win_clock);
    scene_step(win_app, &win_clock, NULL);
    scene_event(win_app, KUI_EV_POINTER_MOVE, 0, 0, x, y0 + ROW_H, &win_clock);
    scene_event(win_app, KUI_EV_POINTER_MOVE, 0, 0, x, y0 + 2 * ROW_H, &win_clock);
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.dragging && app.drop_row == 2);
    scene_event(win_app, KUI_EV_POINTER_UP, 0, 0, x, y0 + 2 * ROW_H, &win_clock);
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.queue.items[2] == ids3[0] && app.queue.items[0] == ids3[1]);
    CHECK(!app.dragging);
    /* Delete removes the chosen row; Alt+Up moves one */
    win_focus_list();
    win_key(KUI_KEY_END, 0);
    win_key(KUI_KEY_UP, KUI_MOD_ALT);
    CHECK(app.queue.items[1] == ids3[0]);
    win_key(KUI_KEY_HOME, 0);
    win_key(KUI_KEY_DELETE, 0);
    CHECK(app.queue.count == 2);
    /* Clear queue, then Undo (the button), then Ctrl+Z with nothing to undo */
    uint32_t kept[2] = { app.queue.items[0], app.queue.items[1] };
    if (app.player.state != PLAYER_PLAYING)
        win_key(KUI_KEY_SPACE, 0);
    win_play(300);
    CHECK(app.player.state == PLAYER_PLAYING);
    app.media_scene_err = -EAGAIN;      /* the desktop too busy for the CLEAR */
    CHECK(win_act(PATH("music", "body", "top", "main", "header", "actions", "clear"),
                  KUI_ACT_PRESS) == 0);
    CHECK(app.queue.count == 0 && app.player.state == PLAYER_STOPPED && can_undo_clear());
    CHECK(strstr(app.message, "Ctrl+Z") != NULL);
    CHECK(app.media_on && app.media_retry);     /* the session still stands */
    app.media_scene_err = 0;
    struct kui_msg house = { .size = sizeof house, .msg = MSG_HOUSE };
    CHECK(kui_app_deliver(win_app, &house));
    CHECK(!app.media_on && !app.media_retry);   /* ended at the housekeeping */
    scene_step(win_app, &win_clock, NULL);
    CHECK(win_act(PATH("music", "body", "top", "main", "header", "actions", "undo"),
                  KUI_ACT_PRESS) == 0);
    CHECK(app.queue.count == 2 && app.queue.items[0] == kept[0] &&
          app.queue.items[1] == kept[1] && app.player.state == PLAYER_PLAYING);
    CHECK(!can_undo_clear() && app.message[0] == '\0');
    win_key('z', KUI_MOD_CTRL);
    CHECK(app.queue.count == 2 && strcmp(app.message, "There is nothing to undo.") == 0);
    /* a queue changed after the clear can't be undone into */
    win_key(KUI_KEY_SPACE, 0);
    CHECK(win_act(PATH("music", "body", "top", "main", "header", "actions", "clear"),
                  KUI_ACT_PRESS) == 0);
    CHECK(queue_append(&app.queue, kept[0]) == 0);
    CHECK(!can_undo_clear());
    win_key('z', KUI_MOD_CTRL);
    CHECK(app.queue.count == 1);
    CHECK(queue_set(&app.queue, kept, 2, 0) == 0);
    scene_step(win_app, &win_clock, NULL);

    /* playlists: the queue saved as one (its name box takes the keys) */
    kui_id actions = PATH("music", "body", "top", "main", "header", "actions");
    CHECK(win_act(kui_child_id(actions, kui_key("save-queue")), KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_NAME && app.name_for == NAME_SAVE_QUEUE &&
          strcmp(app.name_field, "Queue 1") == 0);
    win_clock += 5;
    scene_step(win_app, &win_clock, NULL);
    scene_step(win_app, &win_clock, NULL);
    CHECK(kui_focused(kui_app_ui(win_app)) == DIALOG("content", "name"));
    CHECK(kui_act_text(kui_app_ui(win_app), DIALOG("content", "name"), "Road trip", 9,
                       KUI_SOURCE_AGENT, 7) == 0);
    scene_step(win_app, &win_clock, NULL);
    CHECK(win_act(DIALOG("buttons", "ok"), KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_NONE && app.playlists.count == 1 &&
          strcmp(app.playlists.lists[0].name, "Road trip") == 0 &&
          app.playlists.lists[0].count == 2);
    /* the Playlists page (Ctrl+6): its tile opens with Enter, in the list's order */
    win_key('6', KUI_MOD_CTRL);
    CHECK(app.view == VIEW_PLAYLISTS && showing_tiles() && app.tile_count == 1);
    win_focus_list();
    win_key(KUI_KEY_HOME, 0);
    win_key(KUI_KEY_ENTER, 0);
    CHECK(ordered_view() && open_playlist() != NULL && app.row_count == 2);
    CHECK(row_song(0)->id == kept[0]);
    win_focus_list();
    win_key(KUI_KEY_HOME, 0);
    win_key(KUI_KEY_DOWN, KUI_MOD_ALT);            /* moved down */
    CHECK(row_song(0)->id == kept[1] && row_song(1)->id == kept[0]);
    win_key(KUI_KEY_DELETE, 0);                     /* the chosen one goes */
    CHECK(app.playlists.lists[0].count == 1 && app.row_count == 1);
    win_key(KUI_KEY_BACKSPACE, 0);
    CHECK(showing_tiles());
    /* a song added from its menu: Add to playlist..., the list, Add */
    win_key('1', KUI_MOD_CTRL);
    win_focus_list();
    win_key(KUI_KEY_HOME, 0);
    win_key(KUI_KEY_MENU, 0);
    int add_item = -1;
    for (int i = 0; i < app.menu_count; i++)
        if (app.menu[i].label != NULL && app.menu[i].action == ACT_ADD_TO_PLAYLIST)
            add_item = i;
    CHECK(add_item >= 0);
    kui_id song_menu = kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                    kui_key_n("menu", app.menu_generation));
    CHECK(win_act(kui_child_id(song_menu, kui_key_n("item", (uint64_t)add_item)),
                  KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_ADD_TO && app.pending_count == 1 && app.add_choice == 0);
    uint32_t first = row_song(0)->id;
    CHECK(win_act(DIALOG("buttons", "ok"), KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_NONE && app.playlists.lists[0].count == 2 &&
          app.pending_ids == NULL);
    CHECK(strcmp(app.playlists.lists[0].paths[1], song_by_id(first)->path) == 0);
    /* New playlist: a name in use is refused, saying why; Esc leaves */
    win_key('6', KUI_MOD_CTRL);
    CHECK(win_act(kui_child_id(actions, kui_key("new-playlist")), KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_NAME && strcmp(app.name_field, "Playlist 1") == 0);
    CHECK(kui_act_text(kui_app_ui(win_app), DIALOG("content", "name"), "Road trip", 9,
                       KUI_SOURCE_PERSON, 0) == 0);
    scene_step(win_app, &win_clock, NULL);
    CHECK(win_act(DIALOG("buttons", "ok"), KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_NAME && strstr(app.problem, "that name already") != NULL &&
          app.playlists.count == 1);
    CHECK(kui_act_text(kui_app_ui(win_app), DIALOG("content", "name"), "Evening", 7,
                       KUI_SOURCE_PERSON, 0) == 0);
    scene_step(win_app, &win_clock, NULL);
    CHECK(win_act(DIALOG("content", "name"), KUI_ACT_FOCUS) == 0);
    win_key(KUI_KEY_ENTER, 0);                      /* Enter in the box saves */
    CHECK(app.dialog == DIALOG_NONE && app.playlists.count == 2 && app.tile_count == 2);
    CHECK(win_act(kui_child_id(actions, kui_key("new-playlist")), KUI_ACT_PRESS) == 0);
    win_key(KUI_KEY_ESCAPE, 0);
    CHECK(app.dialog == DIALOG_NONE && app.playlists.count == 2);
    /* F2 renames the chosen tile */
    win_focus_list();
    win_key(KUI_KEY_HOME, 0);
    win_key(KUI_KEY_F2, 0);
    CHECK(app.dialog == DIALOG_NAME && app.name_for == NAME_RENAME &&
          strcmp(app.name_field, "Road trip") == 0);
    CHECK(kui_act_text(kui_app_ui(win_app), DIALOG("content", "name"), "Late night", 10,
                       KUI_SOURCE_PERSON, 0) == 0);
    scene_step(win_app, &win_clock, NULL);
    CHECK(win_act(DIALOG("buttons", "ok"), KUI_ACT_PRESS) == 0);
    CHECK(strcmp(app.playlists.lists[0].name, "Late night") == 0);
    /* Delete asks first; an agent can't answer for the person */
    win_focus_list();
    win_key(KUI_KEY_END, 0);
    win_key(KUI_KEY_DELETE, 0);
    CHECK(app.dialog == DIALOG_DELETE && app.name_target == 1);
    CHECK(kui_act(kui_app_ui(win_app), DIALOG("buttons", "ok"), KUI_ACT_PRESS, KUI_SOURCE_AGENT,
                  7) == -EACCES);
    scene_step(win_app, &win_clock, NULL);
    CHECK(app.dialog == DIALOG_DELETE && app.playlists.count == 2);
    CHECK(win_act(DIALOG("buttons", "ok"), KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_NONE && app.playlists.count == 1 && app.tile_count == 1 &&
          strcmp(app.playlists.lists[0].name, "Late night") == 0);
    /* the queue kept for next time, and found again by its song */
    uint32_t keep_ids[3] = { id_of_title("Velvet Static"), id_of_title("Paper Kites"),
                             id_of_title("Glass Orchard") };
    CHECK(keep_ids[0] && keep_ids[1] && keep_ids[2]);
    CHECK(queue_set(&app.queue, keep_ids, 3, 1) == 0);
    bool was_shuffle = app.queue.shuffle;
    app.queue.shuffle = false;
    CHECK(queue_set(&app.queue, keep_ids, 3, 1) == 0);
    /* a playlists file that couldn't be read is never saved over by the
     * queue alone (review, 23 December 2026): only a person's edit may */
    bool was_dirty = app.playlists_dirty;
    app.playlists_dirty = false;
    app.playlists_unreadable = true;
    playlists_keep_queue();
    CHECK(!app.playlists_dirty);
    app.playlists_unreadable = false;
    app.playlists_dirty = was_dirty;
    playlists_keep_queue();
    CHECK(app.playlists.has_queue && app.playlists.queue.count == 3 &&
          app.playlists.queue_current == 1);
    queue_clear(&app.queue);
    CHECK(!playlists_restore_queue(song_by_id(keep_ids[0])->path));   /* not its song */
    CHECK(playlists_restore_queue(song_by_id(keep_ids[1])->path));
    CHECK(app.queue.count == 3 && app.queue.current == 1 && app.queue.items[2] == keep_ids[2]);
    app.queue.shuffle = was_shuffle;
    scene_changed(win_app);
    scene_step(win_app, &win_clock, NULL);

    /* the right-click menu, by the Menu key; Properties from it; Esc */
    win_key('1', KUI_MOD_CTRL);
    win_focus_list();
    win_key(KUI_KEY_HOME, 0);
    win_key(KUI_KEY_MENU, 0);
    CHECK(app.menu_open && app.menu_target == 0);
    int props = -1;
    for (int i = 0; i < app.menu_count; i++)
        if (app.menu[i].label != NULL && app.menu[i].action == ACT_PROPERTIES)
            props = i;
    CHECK(props >= 0);
    kui_id menu = kui_child_id(kui_child_id(0, kui_key("kui-root")),
                               kui_key_n("menu", app.menu_generation));
    CHECK(win_act(kui_child_id(menu, kui_key_n("item", (uint64_t)props)), KUI_ACT_PRESS) == 0);
    CHECK(!app.menu_open && app.dialog == DIALOG_PROPERTIES && app.prop_lines > 5);
    win_key(KUI_KEY_ESCAPE, 0);
    CHECK(app.dialog == DIALOG_NONE);
    win_key(KUI_KEY_ENTER, KUI_MOD_ALT);
    CHECK(app.dialog == DIALOG_PROPERTIES);
    CHECK(win_act(DIALOG("buttons", "close"), KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_NONE);

    /* Library folders: a path that isn't there is refused, saying why */
    CHECK(win_act(PATH("music", "body", "top", "side", "manage", "folders-button"),
                  KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_FOLDERS);
    win_clock += 5;                             /* its path box takes the keys */
    scene_step(win_app, &win_clock, NULL);
    scene_step(win_app, &win_clock, NULL);
    CHECK(kui_focused(kui_app_ui(win_app)) == DIALOG("content", "add", "path"));
    size_t folders = app.lib.folder_count;
    CHECK(kui_act_text(kui_app_ui(win_app), DIALOG("content", "add", "path"), "/no/such/music",
                       14, KUI_SOURCE_PERSON, 0) == 0);
    scene_step(win_app, &win_clock, NULL);
    CHECK(win_act(DIALOG("content", "add", "add-button"), KUI_ACT_PRESS) == 0);
    CHECK(app.lib.folder_count == folders && app.problem[0] != '\0');
    CHECK(win_act(DIALOG("buttons", "done"), KUI_ACT_PRESS) == 0);
    CHECK(app.dialog == DIALOG_NONE);

    /* the window's X */
    kui_app_close(win_app);
    scene_step(win_app, &win_clock, NULL);
    int code = -1;
    CHECK(kui_app_done(win_app, &code) && code == 0);
    scene_close(win_app);
    win_app = NULL;
    free(win_card);
    remove_tree(TEST_DIR, 0);
    return true;
}

/* ---------------------------------------------- scrolling, clicking -- */

/* The list's "scroll=Y/MAX" from the meaning tree (its line has first=):
 * what an agent reads, and the numbers the bar is drawn from. */
static bool list_scroll(kui_app *a, int *y, int *most)
{
    static char text[262144];
    size_t n = kui_meaning(kui_app_ui(a), text, sizeof text);
    if (n >= sizeof text)
        return false;
    for (char *line = text; line != NULL && *line; ) {
        char *end = strchr(line, '\n');
        if (end != NULL)
            *end = '\0';
        char *at = strstr(line, " first=");
        char *sc = at != NULL ? strstr(at, " scroll=") : NULL;
        if (sc != NULL) {
            const char *c = sc + 8;     /* past " scroll=" */
            int v[2] = { 0, 0 };
            for (int k = 0; k < 2; k++) {
                if (*c < '0' || *c > '9')
                    return false;
                while (*c >= '0' && *c <= '9' && v[k] < 100000000)
                    v[k] = v[k] * 10 + (*c++ - '0');
                if (k == 0 && *c++ != '/')
                    return false;
            }
            *y = v[0];
            *most = v[1];
            return true;
        }
        line = end != NULL ? end + 1 : NULL;
    }
    return false;
}

/* The last item of the shown view is in sight inside the list, and the
 * list is scrolled to its end (the bar's thumb at the bottom). */
static bool at_end(kui_app *a, const char *view, const char *how)
{
    long count = item_count();
    kui_id last = kui_child_id(ui_list_id(), kui_key_n(showing_tiles() ? "tile" : "row",
                                                       (uint64_t)(count - 1)));
    struct gfx_rect lr, ir;
    int y = -1, most = -1;
    bool ok = count > 0 && kui_rect_of(kui_app_ui(a), ui_list_id(), &lr) &&
              kui_rect_of(kui_app_ui(a), last, &ir) && ir.y >= lr.y &&
              ir.y + ir.h <= lr.y + lr.h && list_scroll(a, &y, &most) && most > 0 && y == most;
    if (!ok)
        printf("music selftest: %s, %s: the last of %ld items not reached (scroll %d of %d)\n",
               view, how, count, y, most);
    return ok;
}

static void wheel_down(kui_app *a, int32_t x, int32_t y, uint64_t *clock, int times)
{
    int at = 0, most = 1;
    for (int i = 0; i < times && !(list_scroll(a, &at, &most) && at == most); i++) {
        *clock += 20;
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_WHEEL, .x = x, .y = y,
                               .delta = 3, .time_ms = *clock };
        kui_app_event(a, &e);
        scene_step(a, clock, NULL);
    }
}

/* Each view scrolled to its end three ways - the wheel over its rows or
 * tiles, the scroll bar's thumb dragged, the End key - at 100% and 150%
 * (the owner, 24 December 2026: only the Songs view scrolled right: the
 * wheel over a tile or a queue row went to an element that dropped it,
 * and kui's bar couldn't be taken hold of). Then a tile: a click
 * chooses it and opens nothing, a double-click opens it, Enter opens it,
 * an agent opens it by name, its menu comes by kui_act. */
static bool test_scrolling(void)
{
    kui_app *a = NULL;
    uint64_t clock = 1000;
    CHECK(scene_open_big(&a, 160) == 0);
    /* K682: and the Playlists page, its tiles and an open playlist (the
     * first holds the whole library, so it scrolls as the queue does) */
    static const struct { enum view view; bool open; const char *name; } views[] = {
        { VIEW_SONGS, false, "Songs" }, { VIEW_ALBUMS, false, "Albums" },
        { VIEW_ARTISTS, false, "Artists" }, { VIEW_FOLDERS, false, "Folders" },
        { VIEW_QUEUE, false, "Queue" }, { VIEW_PLAYLISTS, false, "Playlists" },
        { VIEW_PLAYLISTS, true, "an open playlist" },
    };
    uint32_t *ids = calloc(app.lib.count, sizeof *ids);
    CHECK(ids != NULL);
    for (size_t i = 0; i < app.lib.count; i++)
        ids[i] = app.lib.songs[i].id;
    CHECK(queue_set(&app.queue, ids, app.lib.count, 0) == 0);
    free(ids);
    CHECK(scene_playlists(60) == 0 && app.playlists.count == 60);
    for (uint32_t scale = 100; scale <= 150; scale += 50) {
        struct kui_choices c = *kui_get_choices(NULL);
        c.scale = scale;
        CHECK(kui_app_follow(a, &c, kui_system_theme(c.dark)) >= 0);   /* the scale */
        for (size_t v = 0; v < sizeof views / sizeof views[0]; v++) {
            const char *name = views[v].name;
            for (int how = 0; how < 3; how++) {
                app_set_view(views[v].view);
                app.list_generation++;          /* a fresh list, from the top */
                scene_changed(a);
                scene_step(a, &clock, NULL);
                scene_step(a, &clock, NULL);
                if (views[v].open) {            /* Mix 01, the first tile */
                    CHECK(showing_tiles() && app.tile_count == 60);
                    cmd_open_group(0);
                    scene_changed(a);
                    scene_step(a, &clock, NULL);
                    scene_step(a, &clock, NULL);
                    CHECK(!showing_tiles() && open_playlist() != NULL &&
                          strcmp(open_playlist()->name, "Mix 01") == 0 &&
                          app.row_count == app.lib.count);
                }
                CHECK(item_count() > 20);
                struct gfx_rect lr;
                CHECK(kui_rect_of(kui_app_ui(a), ui_list_id(), &lr));
                int y = -1, most = -1;
                CHECK(list_scroll(a, &y, &most) && y == 0 && most > 0);
                if (how == 0) {                 /* the wheel over an item */
                    wheel_down(a, lr.x + lr.w / 3, lr.y + lr.h / 2, &clock, 200);
                } else if (how == 1) {          /* the thumb, top to past the end */
                    int32_t x = lr.x + lr.w - kui_scaled(5, scale);
                    scene_event(a, KUI_EV_POINTER_MOVE, 0, 0, x, lr.y + 4, &clock);
                    scene_event(a, KUI_EV_POINTER_DOWN, 0, 0, x, lr.y + 4, &clock);
                    scene_event(a, KUI_EV_POINTER_MOVE, 0, 0, x, lr.y + lr.h / 2, &clock);
                    scene_step(a, &clock, NULL);
                    CHECK(list_scroll(a, &y, &most) && y > 0 && y < most);
                    scene_event(a, KUI_EV_POINTER_MOVE, 0, 0, x, lr.y + lr.h + 300, &clock);
                    scene_event(a, KUI_EV_POINTER_UP, 0, 0, x, lr.y + lr.h + 300, &clock);
                    scene_step(a, &clock, NULL);
                    /* the bar opened nothing (an open playlist stays the one open) */
                    CHECK(views[v].open ? open_playlist() != NULL &&
                                          strcmp(open_playlist()->name, "Mix 01") == 0
                                        : app.group_open < 0);
                } else {                        /* the keys */
                    win_app = a;
                    win_clock = clock;
                    win_focus_list();
                    win_key(KUI_KEY_END, 0);
                    clock = win_clock;
                    CHECK(app.selected == item_count() - 1);
                }
                scene_step(a, &clock, NULL);
                if (!at_end(a, name, how == 0 ? "wheel" : how == 1 ? "bar" : "End"))
                    CHECK(!"scrolled to the end");
                /* and back to the top by the bar's track: a page at a time */
                if (how == 1) {
                    int32_t x = lr.x + lr.w - kui_scaled(5, scale);
                    for (int k = 0; k < 200 && list_scroll(a, &y, &most) && y > 0; k++) {
                        scene_event(a, KUI_EV_POINTER_DOWN, 0, 0, x, lr.y + 2, &clock);
                        scene_event(a, KUI_EV_POINTER_UP, 0, 0, x, lr.y + 2, &clock);
                        scene_step(a, &clock, NULL);
                    }
                    CHECK(list_scroll(a, &y, &most) && y == 0);
                }
            }
        }
    }
    struct kui_choices c = *kui_get_choices(NULL);
    CHECK(kui_app_follow(a, &c, kui_system_theme(c.dark)) >= 0);   /* the scale */

    /* Albums: a click chooses, a double-click opens, Enter opens */
    app_set_view(VIEW_ALBUMS);
    app.list_generation++;
    scene_changed(a);
    scene_step(a, &clock, NULL);
    scene_step(a, &clock, NULL);
    int32_t x, y;
    kui_id tile2 = kui_child_id(ui_list_id(), kui_key_n("tile", 2));
    CHECK(scene_center(a, tile2, &x, &y));
    scene_event(a, KUI_EV_POINTER_MOVE, 0, 0, x, y, &clock);
    scene_event(a, KUI_EV_POINTER_DOWN, 0, 0, x, y, &clock);
    scene_event(a, KUI_EV_POINTER_UP, 0, 0, x, y, &clock);
    scene_step(a, &clock, NULL);
    CHECK(app.selected == 2 && app.group_open < 0);
    CHECK(kui_focused(kui_app_ui(a)) == ui_list_id());
    clock += 1000;                              /* not a double-click */
    kui_id tile1 = kui_child_id(ui_list_id(), kui_key_n("tile", 1));
    CHECK(scene_center(a, tile1, &x, &y));
    scene_event(a, KUI_EV_POINTER_DOWN, 0, 0, x, y, &clock);
    scene_event(a, KUI_EV_POINTER_UP, 0, 0, x, y, &clock);
    scene_step(a, &clock, NULL);
    CHECK(app.selected == 1 && app.group_open < 0);
    scene_event(a, KUI_EV_POINTER_DOWN, 0, 0, x, y, &clock);
    scene_event(a, KUI_EV_POINTER_UP, 0, 0, x, y, &clock);
    scene_step(a, &clock, NULL);
    CHECK(app.group_open >= 0);                 /* the second click opened it */
    win_app = a;
    win_clock = clock;
    win_key(KUI_KEY_BACKSPACE, 0);
    CHECK(app.group_open < 0 && showing_tiles());
    win_focus_list();
    win_key(KUI_KEY_HOME, 0);
    win_key(KUI_KEY_ENTER, 0);
    CHECK(app.group_open >= 0);
    win_key(KUI_KEY_BACKSPACE, 0);
    /* an agent: chooses by name, opens with ACTIVATE, asks for its menu */
    scene_step(a, &clock, NULL);
    CHECK(kui_act_choose(kui_app_ui(a), ui_list_id(), KUI_WHAT_PRESS, 3, 0, KUI_SOURCE_AGENT,
                         7) == 0);
    scene_step(a, &clock, NULL);
    CHECK(app.selected == 3 && app.group_open < 0);
    CHECK(kui_act(kui_app_ui(a), kui_child_id(ui_list_id(), kui_key_n("tile", 3)), KUI_ACT_MENU,
                  KUI_SOURCE_AGENT, 7) == 0);
    scene_step(a, &clock, NULL);
    CHECK(app.menu_open && app.menu_tile);
    win_key(KUI_KEY_ESCAPE, 0);
    CHECK(!app.menu_open);
    CHECK(kui_act_choose(kui_app_ui(a), ui_list_id(), KUI_WHAT_ACTIVATE, 3, 0, KUI_SOURCE_AGENT,
                         7) == 0);
    scene_step(a, &clock, NULL);
    CHECK(app.group_open >= 0);
    /* the same in Artists, Folders and Playlists: a click only chooses */
    static const enum view more[] = { VIEW_ARTISTS, VIEW_FOLDERS, VIEW_PLAYLISTS };
    for (size_t v = 0; v < sizeof more / sizeof more[0]; v++) {
        app_set_view(more[v]);
        app.list_generation++;
        scene_changed(a);
        scene_step(a, &clock, NULL);
        scene_step(a, &clock, NULL);
        clock += 1000;
        CHECK(scene_center(a, kui_child_id(ui_list_id(), kui_key_n("tile", 4)), &x, &y));
        scene_event(a, KUI_EV_POINTER_DOWN, 0, 0, x, y, &clock);
        scene_event(a, KUI_EV_POINTER_UP, 0, 0, x, y, &clock);
        scene_step(a, &clock, NULL);
        CHECK(app.selected == 4 && app.group_open < 0);
        scene_event(a, KUI_EV_POINTER_DOWN, 0, 0, x, y, &clock);
        scene_event(a, KUI_EV_POINTER_UP, 0, 0, x, y, &clock);
        scene_step(a, &clock, NULL);
        CHECK(app.group_open >= 0);
    }
    /* K682: the double-click opened Mix 05 (tile 4: three songs, from the
     * library's fifth); in it a click chooses a row and plays nothing,
     * the row's menu comes by kui_act, Backspace goes back to the tiles */
    CHECK(app.view == VIEW_PLAYLISTS && open_playlist() != NULL &&
          strcmp(open_playlist()->name, "Mix 05") == 0 && app.row_count == 3);
    clock += 1000;
    kui_id row1 = kui_child_id(ui_list_id(), kui_key_n("row", 1));
    CHECK(scene_center(a, row1, &x, &y));
    enum player_state was = app.player.state;
    scene_event(a, KUI_EV_POINTER_MOVE, 0, 0, x, y, &clock);
    scene_event(a, KUI_EV_POINTER_DOWN, 0, 0, x, y, &clock);
    scene_event(a, KUI_EV_POINTER_UP, 0, 0, x, y, &clock);
    scene_step(a, &clock, NULL);
    CHECK(app.selected == 1 && app.player.state == was && !showing_tiles());
    CHECK(kui_act(kui_app_ui(a), row1, KUI_ACT_MENU, KUI_SOURCE_AGENT, 7) == 0);
    scene_step(a, &clock, NULL);
    CHECK(app.menu_open && !app.menu_tile);
    win_app = a;
    win_clock = clock;
    win_key(KUI_KEY_ESCAPE, 0);
    CHECK(!app.menu_open);
    win_focus_list();
    win_key(KUI_KEY_BACKSPACE, 0);
    CHECK(showing_tiles() && app.view == VIEW_PLAYLISTS && app.tile_count == 60);
    scene_close(a);
    win_app = NULL;
    return true;
}

/* ------------------------------------------------------------ drops -- */

/* A drag over the window as kui_run hands it to update (KUI_WHAT_DROP, the
 * desktop's struct wm_drag_info in .raw), then a step. */
static void drop_send(kui_app *a, uint64_t *clock, uint32_t phase, const char *const *paths,
                      size_t count, uint32_t actions)
{
    struct wm_drag_info d = { .id = 9, .x = 300, .y = 300, .actions = actions,
                              .action = phase == KUI_DROP_DROP ? WM_DRAG_COPY : 0,
                              .count = count, .paths = paths };
    struct kui_msg m = { .size = sizeof m, .msg = MSG_DROP, .what = KUI_WHAT_DROP,
                         .source = KUI_SOURCE_PERSON, .value = 9, .last = phase,
                         .raw = &d, .raw_size = sizeof d };
    music_update(a, NULL, &m, NULL);
    scene_step(a, clock, NULL);
}

static void drop_files_now(kui_app *a, uint64_t *clock, const char *const *paths, size_t count)
{
    drop_send(a, clock, KUI_DROP_ENTER, paths, count, WM_DRAG_COPY | WM_DRAG_MOVE);
    drop_send(a, clock, KUI_DROP_DROP, paths, count, WM_DRAG_COPY | WM_DRAG_MOVE);
}

static bool queue_paths(const char *const *want, size_t count)
{
    if (app.queue.count != count)
        return false;
    for (size_t i = 0; i < count; i++) {
        const struct song *s = song_by_id(app.queue.items[i]);
        if (s == NULL || strcmp(s->path, want[i]) != 0)
            return false;
    }
    return true;
}

/* K542 (owner, 25 December 2026, option A): files dropped on the window
 * play now; on the Queue page they go to the queue's end, in an open
 * playlist to its end; other kinds are refused by name, a folder is
 * refused, more than MUSIC_DROP_MAX files or a drag that allows no copy
 * is refused whole, and the hint in the strip goes when the drag leaves. */
static bool test_drops(void)
{
    remove_tree(TEST_DIR, 0);
    CHECK(dir_create(TEST_DIR) == 0);
    CHECK(dir_create(TEST_DIR "/folder") == 0);
    static const char *const a_wav = TEST_DIR "/a.wav", *const b_wav = TEST_DIR "/b.wav",
                             *const c_wav = TEST_DIR "/c.WAV", *const notes = TEST_DIR "/notes.txt",
                             *const folder = TEST_DIR "/folder", *const fake = TEST_DIR "/fake.mp3";
    CHECK(write_tagged_wav(a_wav, "Drop A", "Dropped", 4410, 11) == 0);
    CHECK(write_tagged_wav(b_wav, "Drop B", "Dropped", 4410, 12) == 0);
    CHECK(write_tagged_wav(c_wav, "Drop C", "Dropped", 4410, 13) == 0);
    CHECK(write_file(notes, "hello", 5) == 0);
    CHECK(write_file(fake, "not a sound at all, only words", 30) == 0);
    kui_app *a = NULL;
    uint64_t clock = 1000;
    CHECK(scene_open(&a) == 0);

    /* play: two files on Songs become the queue, in order, the Queue shown */
    app_set_view(VIEW_SONGS);
    scene_step(a, &clock, NULL);
    const char *const two[] = { a_wav, b_wav };
    drop_send(a, &clock, KUI_DROP_ENTER, two, 2, WM_DRAG_COPY);
    CHECK(strcmp(app.message, "Drop to play 2 files.") == 0 && app.drop_hint);
    drop_send(a, &clock, KUI_DROP_DROP, two, 2, WM_DRAG_COPY);
    CHECK(queue_paths(two, 2) && app.queue.current == 0 && app.view == VIEW_QUEUE);
    /* the hint is gone (playing may say something of its own: no device) */
    CHECK(!app.drop_hint && strncmp(app.message, "Drop to", 7) != 0);

    /* queue: on the Queue page, one more at the end (the name's case aside) */
    const char *const one_c[] = { c_wav };
    drop_send(a, &clock, KUI_DROP_ENTER, one_c, 1, WM_DRAG_COPY);
    CHECK(strcmp(app.message, "Drop to add 1 file to the queue.") == 0);
    drop_send(a, &clock, KUI_DROP_LEAVE, one_c, 1, WM_DRAG_COPY);
    CHECK(app.message[0] == '\0' && !app.drop_hint && app.queue.count == 2);
    drop_files_now(a, &clock, one_c, 1);
    const char *const three[] = { a_wav, b_wav, c_wav };
    CHECK(queue_paths(three, 3) && app.queue.current == 0);
    CHECK(strcmp(app.message, "Added 1 song to the queue.") == 0 && !app.message_error);

    /* a playlist: in an open one, to its end */
    CHECK(playlist_create(&app.playlists, "Drops") >= 0);
    CHECK(playlist_add_path(&app.playlists.lists[app.playlists.count - 1], c_wav) == 0);
    app_set_view(VIEW_PLAYLISTS);
    scene_changed(a);
    scene_step(a, &clock, NULL);
    long tile = -1;
    for (size_t t = 0; t < app.tile_count; t++)
        if (app.tiles[t] == app.playlists.count - 1)
            tile = (long)t;
    CHECK(tile >= 0);
    cmd_open_group(tile);
    scene_step(a, &clock, NULL);
    CHECK(open_playlist() != NULL && strcmp(open_playlist()->name, "Drops") == 0);
    drop_send(a, &clock, KUI_DROP_ENTER, two, 2, WM_DRAG_COPY);
    CHECK(strcmp(app.message, "Drop to add 2 files to Drops.") == 0);
    drop_send(a, &clock, KUI_DROP_DROP, two, 2, WM_DRAG_COPY);
    const struct playlist *pl = open_playlist();
    CHECK(pl != NULL && pl->count == 3 && strcmp(pl->paths[0], c_wav) == 0 &&
          strcmp(pl->paths[1], a_wav) == 0 && strcmp(pl->paths[2], b_wav) == 0);
    CHECK(strstr(app.message, "Drops") != NULL && app.queue.count == 3);

    /* a kind Music doesn't play is refused by name; the rest still plays */
    app_set_view(VIEW_SONGS);
    scene_step(a, &clock, NULL);
    const char *const mixed[] = { notes, b_wav };
    drop_files_now(a, &clock, mixed, 2);
    const char *const just_b[] = { b_wav };
    CHECK(queue_paths(just_b, 1));
    CHECK(app.message_error &&
          strcmp(app.message, "notes.txt: Music plays MP3, FLAC and WAV files.") == 0);
    /* ... and a file named .mp3 that isn't one: what it is, not its name */
    const char *const faked[] = { fake, notes };
    drop_files_now(a, &clock, faked, 2);
    CHECK(queue_paths(just_b, 1) && app.message_error &&
          strstr(app.message, "2 files were left out in all") != NULL);

    /* a folder is refused (not opened whole) */
    const char *const dir[] = { folder };
    drop_files_now(a, &clock, dir, 1);
    CHECK(queue_paths(just_b, 1) && app.message_error &&
          strcmp(app.message, "folder is a folder: Music opens the music files in it, not "
                 "the folder.") == 0);

    /* more than MUSIC_DROP_MAX files: refused whole, said at once */
    const char **many = calloc(MUSIC_DROP_MAX + 1, sizeof *many);
    CHECK(many != NULL);
    if (many != NULL) {
        for (size_t i = 0; i <= MUSIC_DROP_MAX; i++)
            many[i] = a_wav;
        drop_send(a, &clock, KUI_DROP_ENTER, many, MUSIC_DROP_MAX + 1, WM_DRAG_COPY);
        CHECK(app.message_error &&
              strcmp(app.message, "Music takes at most 1000 files at a time; this drag has "
                     "1001.") == 0);
        drop_send(a, &clock, KUI_DROP_DROP, many, MUSIC_DROP_MAX + 1, WM_DRAG_COPY);
        CHECK(queue_paths(just_b, 1) && app.message_error &&
              strstr(app.message, "at most 1000 files") != NULL);
        /* exactly the most is taken */
        app_message_clear();
        drop_files_now(a, &clock, many, MUSIC_DROP_MAX);
        CHECK(app.queue.count == MUSIC_DROP_MAX && strstr(app.message, "left out") == NULL);
        free(many);
    }

    /* a drag that allows no copy (a move only) is refused */
    drop_send(a, &clock, KUI_DROP_ENTER, two, 2, WM_DRAG_MOVE);
    CHECK(app.message_error && strstr(app.message, "can't be opened that way") != NULL);
    drop_send(a, &clock, KUI_DROP_DROP, two, 2, WM_DRAG_MOVE);
    CHECK(app.queue.count == MUSIC_DROP_MAX);
    scene_close(a);
    remove_tree(TEST_DIR, 0);
    return true;
}

/* ------------------------------------------------------- own volume -- */

/* The owner (24 December 2026): Music's slider and mute change Music's
 * own volume only - its program volume, the number the panel's flyout
 * shows on Music's row - never the master. Through the real kernel: a
 * change before Music has a stream waits; a silent stream makes Music
 * known and the change is handed over; mute likewise; a change made in
 * the flyout (the program volume set from outside) shows in Music; and
 * the master's volume and mute never move. */
static bool own_row(struct audio_program *out)
{
    struct audio_program all[AUDIO_PROGRAMS_MAX];
    long n = audio_programs(all, AUDIO_PROGRAMS_MAX);
    for (long i = 0; i < n && i < (long)AUDIO_PROGRAMS_MAX; i++)
        if (all[i].pid == getpid()) {
            *out = all[i];
            return true;
        }
    return false;
}

static bool test_own_volume(void)
{
    struct audio_info before, after;
    if (audio_info(&before) == -ENODEV) {
        printf("music selftest: own volume: no sound device, the kernel part not run\n");
        return true;
    }
    CHECK(audio_info(&before) == 0);
    app_reset();
    app.volume = 100;
    app.no_device = false;
    /* before Music has a stream: kept, the master untouched */
    struct audio_program row;
    CHECK(!own_row(&row));
    cmd_set_volume(40);
    CHECK(app.volume == 40 && app.volume_pending && !app.muted);
    CHECK(audio_info(&after) == 0 && after.volume == before.volume &&
          (after.flags & AUDIO_FLAG_MUTED) == (before.flags & AUDIO_FLAG_MUTED));
    /* a stream: Music is listed, and the 40 is handed over */
    struct audio_stream_config silent = { AUDIO_FORMAT_S16, 2, 48000, 0, 0, 0, { 0, 0 } };
    int stream = audio_stream_open(&silent);
    CHECK(stream >= 0);
    check_audio();
    CHECK(!app.volume_pending && own_row(&row) && row.volume == 40 &&
          !(row.flags & AUDIO_PROGRAM_MUTED));
    /* the slider again, then mute: Music's row only */
    cmd_set_volume(25);
    CHECK(own_row(&row) && row.volume == 25 && app.volume == 25);
    cmd_toggle_mute();
    CHECK(app.muted && own_row(&row) && (row.flags & AUDIO_PROGRAM_MUTED) && row.volume == 25);
    CHECK(audio_info(&after) == 0 && after.volume == before.volume &&
          (after.flags & AUDIO_FLAG_MUTED) == (before.flags & AUDIO_FLAG_MUTED));
    /* moving the slider up unmutes Music (as before kui) */
    cmd_set_volume(30);
    CHECK(!app.muted && own_row(&row) && !(row.flags & AUDIO_PROGRAM_MUTED) && row.volume == 30);
    /* the flyout's row moved (the program volume set from outside): Music
     * shows it at its next look */
    CHECK(audio_program_volume(getpid(), 65, true) == 0);
    check_audio();
    CHECK(app.volume == 65 && app.muted);
    CHECK(audio_info(&after) == 0 && after.volume == before.volume &&
          (after.flags & AUDIO_FLAG_MUTED) == (before.flags & AUDIO_FLAG_MUTED));
    /* 100 and not muted: the kernel forgets the name's volume (K116) */
    CHECK(audio_program_volume(getpid(), 100, false) == 0);
    CHECK(handle_close(stream) == 0);
    app_reset();
    return true;
}

/* --------------------------------------------------------------- main -- */

int music_selftest(int argc, char **argv)
{
    fast = argc >= 3 && strcmp(argv[2], "fast") == 0;
    static const struct { const char *name; bool (*run)(void); } tests[] = {
        { "layout", test_layout },
        { "formats", test_formats }, { "wav", test_wav }, { "flac", test_flac },
        { "mp3", test_mp3 }, { "tags", test_tags }, { "resampler", test_resampler },
        { "queue", test_queue }, { "library", test_library }, { "engine", test_engine },
        { "fuzz", test_fuzz }, { "playlists", test_playlists }, { "speed", test_speed }, { "pictures", test_pictures }, { "window", test_window },
        { "scrolling", test_scrolling }, { "drops", test_drops },
        { "own volume", test_own_volume },
    };
    int failed = 0;
    uint64_t start = uptime_ms();
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        uint64_t t0 = uptime_ms();
        unsigned before = checks;
        bool ok = tests[i].run();
        printf("music selftest: %-10s %s (%u checks, %llu ms)\n", tests[i].name, ok ? "ok" : "FAILED",
               checks - before, (unsigned long long)(uptime_ms() - t0));
        if (!ok)
            failed++;
    }
    remove_tree(TEST_DIR, 0);
    printf("music selftest: %u checks, %d failed tests, %llu ms\n", checks, failed,
           (unsigned long long)(uptime_ms() - start));
    return failed == 0 ? 0 : 1;
}

/* `music --selftest save PATH N`: a library of made-up folders from N (the
 * same N, the same bytes) saved to PATH as the library cache is, with
 * library_save - the real save. The kernel's power-cut test (src/proc/
 * safe_save_test.c) runs it with the disk's writes cut at many places. */
int music_save_only(const char *path, const char *number)
{
    uint32_t n = 0;
    for (const char *c = number; *c >= '0' && *c <= '9'; c++)
        n = n * 10 + (uint32_t)(*c - '0');
    struct library lib;
    library_init(&lib);
    int err = 0;
    for (uint32_t i = 0; i < LIBRARY_MAX_FOLDERS && err == 0; i++) {
        char folder[MUSIC_PATH_MAX];
        size_t used = (size_t)snprintf(folder, sizeof folder, "/Music/save %u/folder %u", n, i);
        /* Long paths make a cache of several sectors. */
        for (uint32_t part = 0; part < 4 + n * 2 && used + 80 < sizeof folder; part++)
            used += (size_t)snprintf(folder + used, sizeof folder - used,
                                     "/a folder of albums, number %u of save %u", part, n);
        err = library_add_folder(&lib, folder);
    }
    if (err == 0)
        err = library_save(&lib, path);
    if (err < 0)
        printf("music: saving %s: %s\n", path, error_name(err));
    library_free(&lib);
    return err < 0 ? 1 : 0;
}
